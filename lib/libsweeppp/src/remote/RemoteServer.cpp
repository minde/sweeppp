// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sweeppp/remote/RemoteServer.hpp"

#include "sweeppp/core/Clock.hpp"
#include "sweeppp/core/Log.hpp"
#include "sweeppp/core/Paths.hpp"
#include "sweeppp/core/Toml.hpp"
#include "sweeppp/core/Version.hpp"
#include "sweeppp/correction/Corrections.hpp"
#include "sweeppp/fft/FftBackendManager.hpp"
#include "sweeppp/plugin/PluginHost.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>

namespace sweeppp::remote {

using namespace std::chrono_literals;

namespace {

constexpr auto kPingInterval = 5s;
/// A peer silent for this long is gone. Pings run every five seconds both
/// ways, so this is several missed in a row -- long enough for a satellite
/// handover, short enough that a dead session does not linger.
constexpr std::uint64_t kSilenceLimitNs = 30'000'000'000ULL;
/// A keyframe at least this often, even when only patches would be needed: a
/// patch chain is only as good as the origin it was quantised against, and
/// the spectrum's range drifts.
constexpr std::uint64_t kKeyframeIntervalNs = 4'000'000'000ULL;

bool sameConfig(const AcquisitionConfig& a, const AcquisitionConfig& b) {
    return !a.gridDiffers(b) && a.gains == b.gains && a.deviceId == b.deviceId &&
           a.dbfsToDbmOffset == b.dbfsToDbmOffset && a.referenceLevelDbm == b.referenceLevelDbm;
}

::toml::table noticeTable(std::string_view level, std::string_view message) {
    return ::toml::table{{"level", std::string(level)}, {"message", std::string(message)}};
}

bool tokensMatch(std::string_view expected, std::string_view given) {
    // Constant time in the length of the expected token, so a peer cannot
    // learn it a byte at a time from how long the refusal takes.
    unsigned char difference = expected.size() == given.size() ? 0 : 1;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const char g = i < given.size() ? given[i] : '\0';
        difference |= static_cast<unsigned char>(expected[i] ^ g);
    }
    return difference == 0;
}

} // namespace

// ---- the display tap ----------------------------------------------------------

/// Keeps the newest frame and the newest completed pass for the sessions'
/// senders. Never blocks: the bus calls it from the sweep thread.
class Server::Tap final : public IFrameConsumer {
public:
    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        {
            const std::lock_guard lock(m_mutex);
            m_latest = frame;
            if (frame->passComplete) {
                m_latestPass = frame;
            }
            ++m_generation;
        }
        m_changed.notify_all();
    }

    [[nodiscard]] std::string_view consumerName() const noexcept override { return "remote-tap"; }

    struct Snapshot {
        SpectrumFramePtr latest;
        SpectrumFramePtr latestPass;
        std::uint64_t generation = 0;
    };

    [[nodiscard]] Snapshot snapshot() {
        const std::lock_guard lock(m_mutex);
        return {m_latest, m_latestPass, m_generation};
    }

    /// Waits until a frame newer than `seen` arrives or `until` passes.
    void waitFor(std::uint64_t seen, std::chrono::steady_clock::time_point until) {
        std::unique_lock lock(m_mutex);
        m_changed.wait_until(lock, until, [&] { return m_generation != seen || m_poked; });
        m_poked = false;
    }

    void poke() {
        {
            const std::lock_guard lock(m_mutex);
            m_poked = true;
        }
        m_changed.notify_all();
    }

    void clear() {
        const std::lock_guard lock(m_mutex);
        m_latest.reset();
        m_latestPass.reset();
        ++m_generation;
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_changed;
    SpectrumFramePtr m_latest;
    SpectrumFramePtr m_latestPass;
    std::uint64_t m_generation = 0;
    bool m_poked = false;
};

// ---- one client ---------------------------------------------------------------

class Server::Session : public std::enable_shared_from_this<Server::Session> {
public:
    Session(Server& server, std::unique_ptr<Connection> connection)
        : m_server(server), m_connection(std::move(connection)),
          m_peer(m_connection->peerName()) {}

    ~Session() { close(); }

    void begin() {
        m_reader = std::jthread([self = shared_from_this()](std::stop_token) { self->readLoop(); });
    }

    void close() {
        m_alive.store(false);
        m_connection->shutdown();
        m_server.m_tap->poke();
    }

    /// The reader first: it is the thread that starts the sender, so only
    /// once it has finished is `m_sender` settled.
    void join() {
        if (m_reader.joinable() && m_reader.get_id() != std::this_thread::get_id()) {
            m_reader.join();
        }
        if (m_sender.joinable() && m_sender.get_id() != std::this_thread::get_id()) {
            m_sender.join();
        }
    }

    [[nodiscard]] bool alive() const noexcept { return m_alive.load(); }
    [[nodiscard]] bool authenticated() const noexcept { return m_authenticated.load(); }
    [[nodiscard]] const std::string& peer() const noexcept { return m_peer; }

    void send(const Message& message) {
        if (!m_alive.load()) {
            return;
        }
        if (auto sent = m_connection->send(message); !sent) {
            logInfo("remote", "{}: {}", m_peer, sent.error().describe());
            close();
        }
    }

    void sendState() { send(tomlMessage(MessageType::State, m_server.stateTable())); }

    void notice(std::string_view level, std::string_view message) {
        send(tomlMessage(MessageType::Notice, noticeTable(level, message)));
    }

    /// Makes the next frame a keyframe and resends the config ahead of it.
    void resync() {
        m_resync.store(true);
        m_server.m_tap->poke();
    }

private:
    struct Prefs {
        double maxFps = 5.0;
        std::size_t maxBins = 4096;
        bool compress = true;
        bool partials = true;
        double viewFromHz = 0.0;
        double viewToHz = 0.0;
    };

    void readLoop() {
        if (!handshake()) {
            close();
            return;
        }

        m_server.adopt(shared_from_this());
        m_sender = std::jthread([self = shared_from_this()](std::stop_token) { self->sendLoop(); });

        std::uint64_t lastHeardNs = monotonicNs();
        while (m_alive.load()) {
            auto received = m_connection->receive(1s);
            if (!received) {
                logInfo("remote", "{} disconnected: {}", m_peer, received.error().describe());
                break;
            }
            const std::uint64_t now = monotonicNs();
            if (!received->has_value()) {
                if (now - lastHeardNs > kSilenceLimitNs) {
                    logInfo("remote", "{} went silent; dropping it", m_peer);
                    break;
                }
                continue;
            }
            lastHeardNs = now;
            handle(**received);
        }
        close();
    }

    bool handshake() {
        auto received = m_connection->receive(10s);
        if (!received || !received->has_value() || (*received)->type != MessageType::Hello) {
            logInfo("remote", "{}: no hello; closing", m_peer);
            return false;
        }
        auto hello = parseToml(**received);
        if (!hello) {
            return false;
        }
        const auto protocol = (*hello)["protocol"].value_or(std::int64_t{0});
        const std::string token = (*hello)["token"].value_or(std::string{});
        const std::string client = (*hello)["client"].value_or(std::string{"unknown client"});

        std::string reason;
        if (protocol != kProtocolVersion) {
            reason = std::format("this server speaks protocol {}, the client {}", kProtocolVersion,
                                 protocol);
        } else if (!m_server.m_options.token.empty() &&
                   !tokensMatch(m_server.m_options.token, token)) {
            reason = "wrong token";
        }
        if (!reason.empty()) {
            logWarn("remote", "refused {} ({}): {}", m_peer, client, reason);
            (void)m_connection->send(
                tomlMessage(MessageType::Reject, ::toml::table{{"reason", reason}}));
            return false;
        }

        logInfo("remote", "{} connected ({})", m_peer, client);
        m_authenticated.store(true);

        // Bounds how far behind a slow link can fall; see limitUnsentBytes.
        m_connection->limitUnsentBytes(16 * 1024);

        send(tomlMessage(MessageType::Welcome, m_server.welcomeTable()));
        sendState();
        return true;
    }

    void handle(const Message& message) {
        switch (message.type) {
        case MessageType::Ping:
            send(Message{.type = MessageType::Pong, .payload = {}});
            return;
        case MessageType::Pong:
            return;
        case MessageType::Ack:
            if (m_inFlight.fetch_sub(1) <= 0) {
                m_inFlight.store(0);
            }
            m_server.m_tap->poke();
            return;
        case MessageType::Control:
            break;
        default:
            return;
        }

        auto parsed = parseToml(message);
        if (!parsed) {
            notice("error", parsed.error().describe());
            return;
        }
        const ::toml::table& control = *parsed;
        const std::string op = control["op"].value_or(std::string{});

        if (op == "stream") {
            {
                const std::lock_guard lock(m_prefsMutex);
                m_prefs.maxFps = std::clamp(control["max_fps"].value_or(m_prefs.maxFps), 0.2, 60.0);
                m_prefs.maxBins = static_cast<std::size_t>(std::clamp<std::int64_t>(
                    control["max_bins"].value_or(static_cast<std::int64_t>(m_prefs.maxBins)), 64,
                    1 << 20));
                m_prefs.compress = control["compress"].value_or(m_prefs.compress);
                m_prefs.partials = control["partials"].value_or(m_prefs.partials);
                m_prefs.viewFromHz = control["view_from"].value_or(0.0);
                m_prefs.viewToHz = control["view_to"].value_or(0.0);
            }
            resync();
            return;
        }

        if (op == "attach") {
            m_streaming.store(true);
            resync();
            sendState();
            return;
        }

        if (op == "detach") {
            m_streaming.store(false);
            return;
        }

        if (op == "run") {
            const auto* profileTable = control["profile"].as_table();
            if (profileTable == nullptr) {
                notice("error", "run without a profile");
                return;
            }
            auto profile = Profile::fromTable(*profileTable, "remote", m_peer);
            if (!profile) {
                notice("error", profile.error().describe());
                sendState();
                return;
            }
            m_streaming.store(true);
            if (auto applied = m_server.applyRun(*profile, true); !applied) {
                notice("error", applied.error().describe());
            }
            resync();
            sendState();
            return;
        }

        if (op == "stop") {
            {
                const std::lock_guard lock(m_server.m_engineMutex);
                m_server.stopLocked();
            }
            m_server.persistRun();
            sendState();
            return;
        }

        if (op == "set") {
            const std::string key = control["key"].value_or(std::string{});
            const ::toml::node* node = control.get("value");
            std::optional<SdrValue> value = node != nullptr ? readValue(*node) : std::nullopt;
            if (key.empty() || !value) {
                notice("error", "set needs a key and a value");
                return;
            }
            Status applied;
            {
                const std::lock_guard lock(m_server.m_engineMutex);
                applied = m_server.setParameterLocked(key, *value);
            }
            if (!applied) {
                notice("warning", applied.error().describe());
            }
            m_server.persistRun();
            sendState();
            return;
        }

        notice("error", std::format("unknown control '{}'", op));
    }

    void sendLoop() {
        SpectrumFramePtr lastSent;
        SpectrumFramePtr lastPassSent;
        std::uint64_t lastSendNs = 0;
        std::uint64_t lastPingNs = monotonicNs();
        std::uint64_t lastTelemetryNs = 0;

        // What the client holds, so a frame can be sent as the bins that
        // changed. Reset by anything that changes the grid.
        std::vector<std::uint8_t> shadow;
        double shadowStartHz = 0.0;
        double shadowBinWidthHz = 0.0;
        float shadowOrigin = 0.0F;
        std::uint64_t lastKeyframeNs = 0;

        std::optional<AcquisitionConfig> configSent;
        std::uint32_t configGeneration = 0;

        std::vector<std::uint8_t> quantised;

        while (m_alive.load()) {
            Prefs prefs;
            {
                const std::lock_guard lock(m_prefsMutex);
                prefs = m_prefs;
            }
            const auto intervalNs = static_cast<std::uint64_t>(1e9 / prefs.maxFps);

            // Housekeeping first, whatever the frames are doing.
            std::uint64_t nowNs = monotonicNs();
            if (nowNs - lastPingNs >=
                static_cast<std::uint64_t>(std::chrono::nanoseconds(kPingInterval).count())) {
                send(Message{.type = MessageType::Ping, .payload = {}});
                lastPingNs = nowNs;
            }
            if (nowNs - lastTelemetryNs >= 1'000'000'000ULL) {
                send(tomlMessage(MessageType::Telemetry, m_server.telemetryTable()));
                lastTelemetryNs = nowNs;
            }
            if (m_resync.exchange(false)) {
                configSent.reset();
                shadow.clear();
                lastSent.reset();
                lastPassSent.reset();
            }

            const Tap::Snapshot snapshot = m_server.m_tap->snapshot();

            // An unsent completed pass first: it is what advances the
            // waterfall, and dropping it for a partial would leave a gap in the
            // history the operator scrolls back through. Partials -- the sweep
            // drawing itself in -- only when the client wants them; a fixed
            // tune has no passes, so every frame of it counts as one.
            SpectrumFramePtr frame;
            if (m_streaming.load()) {
                if (snapshot.latestPass && snapshot.latestPass != lastPassSent) {
                    frame = snapshot.latestPass;
                } else if (snapshot.latest && snapshot.latest != lastSent &&
                           (prefs.partials || snapshot.latest->sweepPass == 0)) {
                    frame = snapshot.latest;
                }
            }

            const std::uint64_t dueNs = lastSendNs + intervalNs;
            // The window full means the link has not caught up with what was
            // already sent; another frame would only queue behind it. Waits for
            // an acknowledgement (which pokes the tap), and the frame chosen
            // then is whatever is newest by that time.
            const bool windowFull = m_inFlight.load() >= kFramesInFlight;
            if (windowFull && frame) {
                m_windowWaits.fetch_add(1, std::memory_order_relaxed);
                m_server.m_tap->waitFor(snapshot.generation,
                                        std::chrono::steady_clock::now() + 1s);
                continue;
            }
            if (!frame || nowNs < dueNs) {
                // Wakes on the next frame, a poke, or when the rate allows the
                // pending one out -- never later than a second, for the pings.
                const auto now = std::chrono::steady_clock::now();
                auto until = now + 1s;
                if (frame) {
                    until = std::min(until, now + std::chrono::nanoseconds(dueNs - nowNs));
                }
                m_server.m_tap->waitFor(snapshot.generation, until);
                continue;
            }

            if (!configSent || !sameConfig(*configSent, frame->config)) {
                ++configGeneration;
                ::toml::table config = toToml(frame->config);
                config.insert_or_assign("generation", static_cast<std::int64_t>(configGeneration));
                send(tomlMessage(MessageType::Config, config));
                configSent = frame->config;
                shadow.clear();
            }

            const Reduced reduced =
                reduce(*frame, prefs.maxBins, prefs.viewFromHz, prefs.viewToHz);

            QuantisedFrame out;
            out.configGeneration = configGeneration;
            out.sequence = frame->sequence;
            out.wallTimeNs = frame->wallTimeNs;
            out.sweepPass = frame->sweepPass;
            out.sweepStep = frame->sweepStep;
            out.passComplete = frame->passComplete;
            out.startHz = reduced.startHz;
            out.binWidthHz = reduced.binWidthHz;
            out.averageCount = frame->averageCount;
            out.clippedFraction = frame->clippedFraction;
            out.gridBins = static_cast<std::uint32_t>(reduced.levels.size());

            const bool sameGrid = shadow.size() == reduced.levels.size() &&
                                  shadowStartHz == reduced.startHz &&
                                  shadowBinWidthHz == reduced.binWidthHz;
            const bool keyframe = !sameGrid || nowNs - lastKeyframeNs >= kKeyframeIntervalNs;

            out.originDb = keyframe ? chooseOrigin(reduced.levels) : shadowOrigin;
            quantise(reduced.levels, out.originDb, quantised);

            lastSent = frame;
            if (frame->passComplete) {
                lastPassSent = frame;
            }

            if (keyframe) {
                out.keyframe = true;
                out.patchOffset = 0;
                out.levels = quantised;
                shadow = quantised;
                shadowStartHz = reduced.startHz;
                shadowBinWidthHz = reduced.binWidthHz;
                shadowOrigin = out.originDb;
                lastKeyframeNs = nowNs;
            } else {
                std::size_t first = 0;
                while (first < quantised.size() && quantised[first] == shadow[first]) {
                    ++first;
                }
                std::size_t last = quantised.size();
                while (last > first && quantised[last - 1] == shadow[last - 1]) {
                    --last;
                }
                if (first == last && !out.passComplete) {
                    // Nothing the client would see changed; not worth a byte.
                    continue;
                }
                out.keyframe = false;
                out.patchOffset = static_cast<std::uint32_t>(first);
                out.levels.assign(quantised.begin() + static_cast<std::ptrdiff_t>(first),
                                  quantised.begin() + static_cast<std::ptrdiff_t>(last));
                std::copy(out.levels.begin(), out.levels.end(),
                          shadow.begin() + static_cast<std::ptrdiff_t>(first));
            }

            m_inFlight.fetch_add(1);
            send(encodeFrame(out, prefs.compress));
            m_framesSent.fetch_add(1, std::memory_order_relaxed);
            lastSendNs = monotonicNs();
        }
    }

    Server& m_server;
    std::unique_ptr<Connection> m_connection;
    std::string m_peer;
    std::atomic<bool> m_alive{true};
    std::atomic<bool> m_authenticated{false};
    std::atomic<bool> m_streaming{false};
    std::atomic<bool> m_resync{true};
    /// Frames sent and not yet acknowledged; see kFramesInFlight.
    std::atomic<int> m_inFlight{0};
    std::atomic<std::uint64_t> m_windowWaits{0};
    std::atomic<std::uint64_t> m_framesSent{0};

    std::mutex m_prefsMutex;
    Prefs m_prefs;

    std::jthread m_reader;
    std::jthread m_sender;

public:
    [[nodiscard]] std::uint64_t framesSent() const noexcept { return m_framesSent.load(); }
    [[nodiscard]] std::uint64_t bytesSent() const noexcept { return m_connection->bytesSent(); }
};

// ---- the server ---------------------------------------------------------------

Server::Server(ServerOptions options) : m_options(std::move(options)) {
    m_tap = std::make_unique<Tap>();
}

Server::~Server() {
    {
        const std::lock_guard lock(m_sessionsMutex);
        for (const auto& session : m_sessions) {
            session->close();
        }
    }
    {
        std::vector<std::shared_ptr<Session>> sessions;
        {
            const std::lock_guard lock(m_sessionsMutex);
            sessions.swap(m_sessions);
        }
        for (const auto& session : sessions) {
            session->join();
        }
    }

    {
        const std::lock_guard lock(m_engineMutex);
        stopLocked();
    }
    if (m_tapSubscription != 0) {
        m_displayBus.unsubscribe(m_tapSubscription);
    }

    // The radio before the plugin that handed it out; see AppState's
    // destructor for why the order matters.
    m_engine.reset();
    m_pipeline.reset();
    m_device.reset();
    if (m_pluginsAttached) {
        PluginManager::instance().shutdown();
    }
}

Status Server::open() {
    PluginManager::instance().setFrameBus(&m_displayBus);
    PluginManager::instance().attachEvents(m_events);
    m_pluginsAttached = true;

    auto backend = FftBackendManager::instance().acquireOrDefault(m_options.fftBackend);
    if (!backend) {
        return std::unexpected(backend.error());
    }
    m_backend = *backend;

    auto device = SdrDeviceManager::instance().openSpecifier(m_options.deviceSpecifier);
    if (!device) {
        return std::unexpected(device.error());
    }
    m_device = std::move(*device);
    logInfo("remote", "radio: {} ({})", m_device->info().label, m_device->info().id);

    m_pipeline = std::make_unique<Pipeline>(m_pipelineBus, m_telemetry, m_events);
    m_engine = std::make_unique<SweepEngine>(m_displayBus, m_telemetry, m_events);
    m_tapSubscription = m_displayBus.subscribe(m_tap.get());

    // The run: the command line's, else the one the node was last running,
    // else the radio's whole range.
    Profile run;
    bool haveRun = false;
    if (m_options.initialRun) {
        run = *m_options.initialRun;
        haveRun = true;
    } else if (!m_options.stateFile.empty() && std::filesystem::exists(m_options.stateFile)) {
        if (auto loaded = Profile::load(m_options.stateFile)) {
            run = std::move(*loaded);
            haveRun = true;
            logInfo("remote", "resuming the run kept in {}", m_options.stateFile.string());
        } else {
            logWarn("remote", "{}", loaded.error().describe());
        }
    }
    if (!haveRun) {
        const SdrDeviceInfo& info = m_device->info();
        run.name = "remote";
        run.sweeping = true;
        run.sweepPlan.segments = {
            SweepSegment{.startHz = info.minFrequencyHz, .stopHz = info.maxFrequencyHz}};
        const std::vector<double> rates = m_device->supportedSampleRates();
        if (const auto fastest = std::ranges::max_element(rates); fastest != rates.end()) {
            run.sweepPlan.sampleRate = *fastest;
        }
    }

    if (auto applied = applyRun(run, m_options.autostart); !applied) {
        logWarn("remote", "the starting run did not apply: {}", applied.error().describe());
    }

    if (auto listening = m_listener.listen(m_options.listenAddress, m_options.port); !listening) {
        return listening;
    }
    logInfo("remote", "listening on {}:{}{}", m_options.listenAddress, m_options.port,
            m_options.token.empty() ? " (no token)" : "");
    return ok();
}

Status Server::applyRun(const Profile& run, bool start) {
    {
        const std::lock_guard lock(m_engineMutex);
        stopLocked();
        m_run = run;
        // A client's profile names its own device -- "remote" at some address.
        // The node runs its own radio whatever the profile says.
        m_run.deviceDriver = m_device->info().driver;
        m_run.deviceId = m_device->info().id;
        m_run.deviceLabel = m_device->info().label;
        // Antenna routing reads the node's own assignment files, which the
        // desktop cannot see or edit; a plan asking for it would route by
        // whatever happens to be on the node's disk.
        m_run.sweepPlan.antennaRouting = false;

        for (const auto& [key, value] : m_run.deviceParameters) {
            if (auto applied = m_device->setParameter(key, value); !applied) {
                logWarn("remote", "{}: {}", key, applied.error().describe());
            }
        }

        if (start) {
            if (auto started = startLocked(); !started) {
                m_lastError = started.error().describe();
                return started;
            }
        }
    }
    persistRun();
    return ok();
}

bool Server::running() const {
    const std::lock_guard lock(m_engineMutex);
    return m_running;
}

Status Server::startLocked() {
    if (m_running) {
        return ok();
    }
    m_lastError.clear();
    m_telemetry.reset();
    m_tap->clear();

    if (m_pipelineSubscription != 0) {
        m_pipelineBus.unsubscribe(m_pipelineSubscription);
        m_pipelineSubscription = 0;
    }

    PipelineConfig config = m_run.pipeline;
    if (m_run.sweeping) {
        if (auto valid = m_run.sweepPlan.validate(); !valid) {
            return valid;
        }
        if (auto configured = m_engine->configure(m_run.sweepPlan, *m_backend, *m_device);
            !configured) {
            return configured;
        }
        config.fftSize = m_engine->schedule().fftSize;
        // Every step's frame must reach the engine; it throttles its own
        // stitched output. Same reasoning as AppState::start.
        config.targetFrameRate = 0.0;
        m_pipelineSubscription = m_pipelineBus.subscribe(m_engine.get());
    } else {
        config.targetFrameRate = 30.0;
        m_pipelineSubscription = m_pipelineBus.subscribe(&m_forwarder);
    }

    if (auto configured = m_pipeline->configure(*m_backend, config); !configured) {
        stopLocked();
        return configured;
    }

    CorrectionSettings corrections = m_run.corrections;
    // Learning spurs as it goes is the desktop's job, with an operator to
    // confirm what it found.
    corrections.autoSpurs = false;
    m_pipeline->setCorrectionSettings(corrections);
    if (corrections.flatten || corrections.spurMask) {
        if (auto loaded = CorrectionSet::load(CorrectionSet::pathFor(m_device->info()))) {
            auto set = std::make_shared<CorrectionSet>(std::move(*loaded));
            if (corrections.flatten && !set->floor.empty()) {
                const std::string stale = set->context.firstDifference(
                    calibrationContextFor(*m_device, corrections.dcRemoval));
                if (!stale.empty()) {
                    logWarn("remote", "learned floor not applied: '{}' differs", stale);
                    set->floor = {};
                }
            }
            m_pipeline->setCorrections(std::move(set));
        } else {
            logInfo("remote", "no calibration for this radio; run `sweeppp-cli calibrate` here");
            m_pipeline->setCorrections(nullptr);
        }
    } else {
        m_pipeline->setCorrections(nullptr);
    }

    const double sampleRate =
        asDouble(m_device->getParameter("sample_rate").value_or(SdrValue{20e6}));
    const double centerHz = asDouble(m_device->getParameter("center_hz").value_or(SdrValue{100e6}));
    m_pipeline->setTuning(centerHz, sampleRate, sampleRate);

    std::size_t framesPerBlock = 262'144;
    if (m_run.sweeping) {
        const std::uint32_t fftSize = m_engine->schedule().fftSize;
        const std::uint32_t averages = std::max(config.averageCount, 1U);
        framesPerBlock =
            std::clamp<std::size_t>(static_cast<std::size_t>(fftSize) * averages, 2048, 262'144);
    }
    const StreamConfig stream{
        .framesPerBlock = framesPerBlock, .blockCount = 64, .format = m_device->nativeFormat()};

    if (auto started = m_pipeline->start(*m_device, stream); !started) {
        stopLocked();
        return started;
    }
    if (m_run.sweeping) {
        if (auto started = m_engine->start(*m_device, *m_pipeline); !started) {
            stopLocked();
            return started;
        }
        // What the radio agreed to, so the state a client is shown is the
        // plan the node is actually running.
        m_run.sweepPlan = m_engine->plan();
        m_run.sweepPlan.antennaRouting = false;
    }

    m_running = true;
    beginRecordingLocked();
    logInfo("remote", "running: {}", m_run.sweeping ? "sweep" : "fixed tune");
    return ok();
}

void Server::stopLocked() {
    if (m_engine) {
        m_engine->stop();
    }
    if (m_pipeline) {
        m_pipeline->stop();
    }
    if (m_pipelineSubscription != 0) {
        m_pipelineBus.unsubscribe(m_pipelineSubscription);
        m_pipelineSubscription = 0;
    }
    if (m_running) {
        logInfo("remote", "stopped");
    }
    m_running = false;
    endRecordingLocked();
}

Status Server::setParameterLocked(const std::string& key, const SdrValue& value) {
    // Sample rate on a sweep belongs to the plan, as on the desktop: the
    // engine sets the radio from it on every start.
    if (key == "sample_rate" && m_run.sweeping) {
        m_run.sweepPlan.sampleRate = asDouble(value);
        if (m_running) {
            stopLocked();
            return startLocked();
        }
        return ok();
    }

    const auto parameters = m_device->parameters();
    const auto match = std::ranges::find_if(
        parameters, [&key](const SdrParameter& parameter) { return parameter.key == key; });
    if (match == parameters.end()) {
        return fail(ErrorCode::NotFound, "the radio has no parameter '{}'", key);
    }

    const bool cycle = match->requiresStop && m_running;
    if (cycle) {
        stopLocked();
    }
    Status applied = m_device->setParameter(key, value);
    if (applied) {
        auto existing = std::ranges::find_if(m_run.deviceParameters,
                                             [&key](const auto& entry) { return entry.first == key; });
        const SdrValue stored = m_device->getParameter(key).value_or(value);
        if (existing != m_run.deviceParameters.end()) {
            existing->second = stored;
        } else {
            m_run.deviceParameters.emplace_back(key, stored);
        }
    }
    if (cycle) {
        if (auto started = startLocked(); !started) {
            return started;
        }
    }
    return applied;
}

void Server::beginRecordingLocked() {
    if (m_options.recordDirectory.empty() || m_recorder) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(m_options.recordDirectory, ec);
    const std::filesystem::path path =
        m_options.recordDirectory /
        std::format("sweeppp-{}.sweeps", formatWallClockCompact(wallClockNs()));
    auto recorder =
        session::SessionRecorder::create(path, session::RecorderConfig{
                                                   {.binsPerLine = m_options.recordBinsPerLine,
                                                    .sessionName = "remote"}});
    if (!recorder) {
        logWarn("remote", "not recording: {}", recorder.error().describe());
        return;
    }
    m_recorder = std::move(*recorder);
    m_recorder->attachEvents(m_events);
    m_recorderSubscription = m_displayBus.subscribe(m_recorder.get());
    m_recordingStartedNs = monotonicNs();
    logInfo("remote", "recording to {}", path.string());
}

void Server::endRecordingLocked() {
    if (!m_recorder) {
        return;
    }
    m_displayBus.unsubscribe(m_recorderSubscription);
    m_recorderSubscription = 0;
    const std::filesystem::path path = m_recorder->path();
    if (auto closed = m_recorder->close(); !closed) {
        logWarn("remote", "{}", closed.error().describe());
    }
    m_recorder.reset();
    logInfo("remote", "recording closed: {}", path.string());
}

void Server::rotateRecordingIfDue() {
    const std::lock_guard lock(m_engineMutex);
    if (!m_recorder || m_options.recordRotateSeconds <= 0.0) {
        return;
    }
    const double age = static_cast<double>(monotonicNs() - m_recordingStartedNs) / 1e9;
    if (age < m_options.recordRotateSeconds) {
        return;
    }
    endRecordingLocked();
    beginRecordingLocked();
}

void Server::pruneRecordings() {
    if (m_options.recordDirectory.empty() ||
        (m_options.recordKeepBytes == 0 && m_options.recordKeepSeconds <= 0.0)) {
        return;
    }
    std::filesystem::path current;
    {
        const std::lock_guard lock(m_engineMutex);
        if (m_recorder) {
            current = m_recorder->path();
        }
    }

    // Only the node's own files: "sweeppp-<timestamp>.sweeps", which also sort
    // oldest first by name. Anything else someone keeps in the folder stays.
    struct Entry {
        std::filesystem::path path;
        std::uint64_t bytes = 0;
        std::filesystem::file_time_type modified;
    };
    std::vector<Entry> files;
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto& item : std::filesystem::directory_iterator(m_options.recordDirectory, ec)) {
        const std::string name = item.path().filename().string();
        if (!item.is_regular_file(ec) || !name.starts_with("sweeppp-") ||
            item.path().extension() != ".sweeps") {
            continue;
        }
        const auto bytes = item.file_size(ec);
        if (ec) {
            continue;
        }
        total += bytes;
        if (item.path() == current) {
            continue;
        }
        files.push_back({item.path(), bytes, item.last_write_time(ec)});
    }
    std::ranges::sort(files, {}, [](const Entry& e) { return e.path.filename().string(); });

    const auto now = std::filesystem::file_time_type::clock::now();
    for (const Entry& entry : files) {
        const double ageSeconds =
            std::chrono::duration<double>(now - entry.modified).count();
        const bool overSize =
            m_options.recordKeepBytes != 0 && total > m_options.recordKeepBytes;
        const bool tooOld =
            m_options.recordKeepSeconds > 0.0 && ageSeconds > m_options.recordKeepSeconds;
        if (!overSize && !tooOld) {
            break;
        }
        if (std::filesystem::remove(entry.path, ec)) {
            total -= entry.bytes;
            logInfo("remote", "deleted old recording {} ({})", entry.path.filename().string(),
                    overSize ? "over the --record-keep size" : "older than --record-keep-age");
        } else if (ec) {
            logWarn("remote", "could not delete {}: {}", entry.path.string(), ec.message());
        }
    }
}

void Server::persistRun() {
    if (m_options.stateFile.empty()) {
        return;
    }
    Profile run;
    {
        const std::lock_guard lock(m_engineMutex);
        run = m_run;
        run.name = "remote";
    }
    std::error_code ec;
    std::filesystem::create_directories(m_options.stateFile.parent_path(), ec);
    if (auto saved = run.save(m_options.stateFile); !saved) {
        logWarn("remote", "{}", saved.error().describe());
    }
}

::toml::table Server::welcomeTable() const {
    ::toml::table out;
    out.insert_or_assign("protocol", static_cast<std::int64_t>(kProtocolVersion));
    out.insert_or_assign("server", std::string(versionString()));
    out.insert_or_assign("compression", compressionAvailable());
    out.insert_or_assign("fft_backend",
                         std::string(m_backend != nullptr ? m_backend->name() : std::string_view{}));

    const std::lock_guard lock(m_engineMutex);
    out.insert_or_assign("device", toToml(m_device->info()));

    ::toml::array parameters;
    for (const SdrParameter& parameter : m_device->parameters()) {
        parameters.push_back(toToml(parameter));
    }
    out.insert_or_assign("parameters", std::move(parameters));

    ::toml::array rates;
    for (const double rate : m_device->supportedSampleRates()) {
        rates.push_back(rate);
    }
    out.insert_or_assign("sample_rates", std::move(rates));

    ::toml::array ports;
    for (const SdrRxPort& port : m_device->rxPorts()) {
        ports.push_back(toToml(port));
    }
    out.insert_or_assign("rx_ports", std::move(ports));

    out.insert_or_assign("retune_settle", m_device->retuneSettleSeconds());
    // Samples per delivery, from which the client reproduces the granularity
    // at any rate. Measured at the fastest rate, where it is most precise.
    const double maxRate = std::max(m_device->info().maxSampleRate, 1.0);
    out.insert_or_assign("delivery_samples",
                         m_device->deliveryGranularitySeconds(maxRate) * maxRate);
    out.insert_or_assign("native_format", static_cast<std::int64_t>(m_device->nativeFormat()));
    return out;
}

::toml::table Server::stateTable() const {
    const std::lock_guard lock(m_engineMutex);
    ::toml::table out;
    out.insert_or_assign("running", m_running);
    out.insert_or_assign("sweeping", m_run.sweeping);
    out.insert_or_assign("error", m_lastError);
    out.insert_or_assign("profile", m_run.toTable());

    ::toml::table values;
    for (const SdrParameter& parameter : m_device->parameters()) {
        if (auto value = m_device->getParameter(parameter.key)) {
            writeValue(values, parameter.key, *value);
        }
    }
    out.insert_or_assign("values", std::move(values));
    out.insert_or_assign("selected_rx_port", std::string(m_device->selectedRxPort()));
    out.insert_or_assign("recording",
                         m_recorder ? m_recorder->path().string() : std::string{});
    return out;
}

::toml::table Server::telemetryTable() {
    ::toml::table out;
    const std::lock_guard lock(m_engineMutex);
    const TelemetrySnapshot& stats = m_telemetry.snapshot();
    out.insert_or_assign("running", m_running);
    out.insert_or_assign("measured_sps", stats.stream.measuredSps);
    out.insert_or_assign("drop_fraction", stats.stream.dropFraction);
    out.insert_or_assign("processed_fraction", stats.process.processedFraction);
    out.insert_or_assign("passes", static_cast<std::int64_t>(m_engine->passCount()));
    out.insert_or_assign("sweep_rate", m_engine->measuredSweepRateHzPerSec());
    out.insert_or_assign("coverage", m_engine->lastPassCoverage());
    out.insert_or_assign("predicted_pass_seconds", m_engine->schedule().estimatedPassSeconds);
    if (m_recorder) {
        out.insert_or_assign("recording", m_recorder->path().string());
        out.insert_or_assign("recorded_bytes",
                             static_cast<std::int64_t>(m_recorder->bytesWritten()));
    }
    ::toml::table health;
    for (const auto& reading : m_device->healthReadings()) {
        health.insert_or_assign(reading.label, reading.value);
    }
    out.insert_or_assign("health", std::move(health));
    return out;
}

void Server::adopt(std::shared_ptr<Session> session) {
    // Closed without a goodbye: the old link is most likely the dead one,
    // and a send on it could sit out the whole send timeout.
    const std::lock_guard lock(m_sessionsMutex);
    for (const auto& existing : m_sessions) {
        if (existing != session && existing->authenticated() && existing->alive()) {
            logInfo("remote", "{} replaces {}", session->peer(), existing->peer());
            existing->close();
        }
    }
}

void Server::reapSessions() {
    std::vector<std::shared_ptr<Session>> finished;
    {
        const std::lock_guard lock(m_sessionsMutex);
        std::erase_if(m_sessions, [&finished](const std::shared_ptr<Session>& session) {
            if (!session->alive()) {
                finished.push_back(session);
                return true;
            }
            return false;
        });
    }
    for (const auto& session : finished) {
        session->join();
    }
}

void Server::run(const std::atomic<bool>& interrupted) {
    std::uint64_t lastSampleNs = 0;
    while (!interrupted.load()) {
        auto accepted = m_listener.accept(250ms);
        if (!accepted) {
            logWarn("remote", "{}", accepted.error().describe());
        } else if (*accepted) {
            auto session = std::make_shared<Session>(*this, std::move(*accepted));
            {
                const std::lock_guard lock(m_sessionsMutex);
                m_sessions.push_back(session);
            }
            session->begin();
        }

        const std::uint64_t now = monotonicNs();
        if (now - lastSampleNs >= 250'000'000ULL) {
            {
                const std::lock_guard lock(m_engineMutex);
                m_telemetry.sample();
            }
            rotateRecordingIfDue();
            // A directory listing a minute is nothing; checking only at
            // rotation would let a fast sweep overshoot the cap by an hour.
            if (now - m_lastPruneNs >= 60'000'000'000ULL) {
                pruneRecordings();
                m_lastPruneNs = now;
            }
            reapSessions();
            lastSampleNs = now;
        }
    }
}

} // namespace sweeppp::remote

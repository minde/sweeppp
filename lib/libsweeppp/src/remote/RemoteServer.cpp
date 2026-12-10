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
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <format>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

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
/// The soonest after a keyframe that levels leaving its scale bring another.
constexpr std::uint64_t kRescaleIntervalNs = 500'000'000ULL;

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
namespace {

/// sd_notify without libsystemd: a datagram to $NOTIFY_SOCKET, which systemd
/// sets for Type=notify services. A no-op anywhere else -- and compiled only
/// for Linux, the one place there is a systemd: SOCK_CLOEXEC and MSG_NOSIGNAL
/// are not macOS's.
void notifySystemd(std::string_view state) {
#if defined(__linux__)
    const char* path = std::getenv("NOTIFY_SOCKET");
    if (path == nullptr || path[0] == '\0') {
        return;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const std::size_t length = std::strlen(path);
    if (length >= sizeof(address.sun_path)) {
        return;
    }
    std::memcpy(address.sun_path, path, length);
    if (address.sun_path[0] == '@') {
        address.sun_path[0] = '\0'; // abstract namespace
    }
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }
    (void)::sendto(fd, state.data(), state.size(), MSG_NOSIGNAL,
                   reinterpret_cast<const sockaddr*>(&address),
                   static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + length));
    ::close(fd);
#else
    (void)state;
#endif
}

} // namespace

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
        : m_server(server), m_connection(std::move(connection)), m_peer(m_connection->peerName()) {}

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
    /// Read-only: receives the stream, drives nothing. Settled by the handshake.
    [[nodiscard]] bool viewer() const noexcept { return m_viewer.load(); }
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

    /// Another client took control. This one keeps its stream and becomes a
    /// viewer, or -- on a node that takes no viewers -- is told so and closed.
    ///
    /// Only marks it: the sender thread does the telling. The link may be a
    /// dead one nobody has noticed yet, and a send on it from the newcomer's
    /// thread could hold the newcomer up for the whole send timeout.
    void displace(std::string_view by, bool mayWatch) {
        {
            const std::lock_guard lock(m_prefsMutex);
            m_displacedBy = by;
        }
        if (mayWatch) {
            // At once, so nothing it sends from here on drives the node.
            m_viewer.store(true);
        }
        m_displaced.store(mayWatch ? kDisplacedToWatch : kDisplacedAndRefused);
        m_server.m_tap->poke();
    }

    /// Makes the next frame a keyframe and resends the config ahead of it.
    void resync() {
        m_resync.store(true);
        m_server.m_tap->poke();
    }

private:
    static constexpr int kDisplacedToWatch = 1;
    static constexpr int kDisplacedAndRefused = 2;

    /// Tells a displaced client what became of it; false if it was closed.
    bool announceDisplaced(int how) {
        std::string by;
        {
            const std::lock_guard lock(m_prefsMutex);
            by = m_displacedBy;
        }
        if (how == kDisplacedAndRefused) {
            send(tomlMessage(
                MessageType::Reject,
                ::toml::table{{"reason", std::format("{} took control of this node, and it "
                                                     "takes no viewers (--max-viewers 0)",
                                                     by)}}));
            close();
            return false;
        }
        // A Welcome mid-stream is how a client learns its role: the same
        // message that told it the first time, so clients from before this
        // understand it too.
        ::toml::table welcome = m_server.welcomeTable();
        welcome.insert_or_assign("role", std::string(kRoleWatch));
        send(tomlMessage(MessageType::Welcome, welcome));
        notice("warning", std::format("{} took control of this node; this connection is now "
                                      "read-only. Connect again to take control back.",
                                      by));
        sendState();
        return m_alive.load();
    }

    struct Prefs {
        double maxFps = 5.0;
        std::size_t maxBins = 4096;
        bool compress = true;
        bool partials = true;
        /// The parts of the span the client is looking at; none for all of it.
        std::vector<ViewWindow> views;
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
        const std::string asked = (*hello)["role"].value_or(std::string{kRoleControl});
        const ServerOptions& options = m_server.m_options;

        // The watch token makes a viewer of whoever presents it, whatever it
        // asked to be: that is what lets it be handed out. The node's own
        // token lets its holder choose.
        const bool watchToken =
            !options.watchToken.empty() && tokensMatch(options.watchToken, token);
        const bool viewer = watchToken || asked == kRoleWatch;

        std::string reason;
        if (protocol < kOldestProtocolVersion || protocol > kProtocolVersion) {
            reason = std::format("this server speaks protocol {}, the client {}", kProtocolVersion,
                                 protocol);
        } else if (!watchToken && !options.token.empty() && !tokensMatch(options.token, token)) {
            reason = "wrong token";
        } else if (asked != kRoleControl && asked != kRoleWatch) {
            reason = std::format("unknown role '{}'", asked);
        } else if (viewer && options.maxViewers == 0) {
            reason = "this node takes no viewers";
        } else if (viewer && m_server.viewerCount() >= options.maxViewers) {
            reason = std::format("the node already has {} viewers, its limit (--max-viewers)",
                                 options.maxViewers);
        }
        if (!reason.empty()) {
            logWarn("remote", "refused {} ({}): {}", m_peer, client, reason);
            (void)m_connection->send(
                tomlMessage(MessageType::Reject, ::toml::table{{"reason", reason}}));
            return false;
        }

        logInfo("remote", "{} connected as {} ({})", m_peer, viewer ? "a viewer" : "the controller",
                client);
        m_viewer.store(viewer);
        m_authenticated.store(true);

        // Bounds how far behind a slow link can fall; see limitUnsentBytes.
        m_connection->limitUnsentBytes(16 * 1024);

        ::toml::table welcome = m_server.welcomeTable();
        welcome.insert_or_assign("role", std::string(viewer ? kRoleWatch : kRoleControl));
        send(tomlMessage(MessageType::Welcome, welcome));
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
                // Not a NaN: std::clamp passes one through, and the sender
                // divides by this.
                if (const double fps = control["max_fps"].value_or(m_prefs.maxFps);
                    std::isfinite(fps)) {
                    m_prefs.maxFps = std::clamp(fps, 0.2, 60.0);
                }
                m_prefs.maxBins = static_cast<std::size_t>(std::clamp<std::int64_t>(
                    control["max_bins"].value_or(static_cast<std::int64_t>(m_prefs.maxBins)), 64,
                    1 << 20));
                m_prefs.compress = control["compress"].value_or(m_prefs.compress);
                m_prefs.partials = control["partials"].value_or(m_prefs.partials);
                // `views` from a client that can show several windows, each a
                // [from, to] pair; `view_from`/`view_to` from one that sends
                // one. mergeViews drops what is not a window and keeps the
                // count within what a frame can number.
                std::vector<ViewWindow> views;
                if (const ::toml::array* list = control["views"].as_array()) {
                    for (const ::toml::node& entry : *list) {
                        const ::toml::array* pair = entry.as_array();
                        if (pair == nullptr || pair->size() != 2 ||
                            views.size() >= kMaxDetailWindows * 4) {
                            continue;
                        }
                        views.push_back(
                            {.fromHz = (*pair)[0].value_or(0.0), .toHz = (*pair)[1].value_or(0.0)});
                    }
                } else {
                    views.push_back({.fromHz = control["view_from"].value_or(0.0),
                                     .toHz = control["view_to"].value_or(0.0)});
                }
                m_prefs.views = mergeViews(std::move(views));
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

        // Everything below drives the node, which a viewer does not. A warning
        // rather than an error -- the client takes an error to mean its stream
        // is not running -- and the state again, so a client that showed the
        // change it asked for goes back to what the node is really doing.
        if (m_viewer.load() && (op == "run" || op == "stop" || op == "set")) {
            notice("warning",
                   std::format("this connection is read-only; the node ignored '{}'", op));
            sendState();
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
            // To everyone: the viewers follow what the controller did.
            m_server.broadcastState();
            return;
        }

        if (op == "stop") {
            {
                const std::lock_guard lock(m_server.m_engineMutex);
                m_server.stopLocked();
            }
            m_server.persistRun();
            m_server.broadcastState();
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
            m_server.broadcastState();
            return;
        }

        notice("error", std::format("unknown control '{}'", op));
    }

    /// One grid as the client holds it -- the overview, or the zoom detail --
    /// and the keyframe/patch encoding against it.
    struct Stream {
        std::vector<std::uint8_t> shadow;
        double startHz = 0.0;
        double binWidthHz = 0.0;
        float origin = 0.0F;
        std::uint64_t lastKeyframeNs = 0;
        std::vector<std::uint8_t> quantised;

        void reset() { shadow.clear(); }

        /// The frame that brings the client from what it holds to `reduced`,
        /// or nothing if no byte would change. Grid, origin and offset only;
        /// the caller stamps the rest.
        std::optional<QuantisedFrame> encode(const Reduced& reduced, std::uint64_t nowNs) {
            QuantisedFrame out;
            out.startHz = reduced.startHz;
            out.binWidthHz = reduced.binWidthHz;
            out.gridBins = static_cast<std::uint32_t>(reduced.levels.size());

            const bool sameGrid = shadow.size() == reduced.levels.size() &&
                                  startHz == reduced.startHz && binWidthHz == reduced.binWidthHz;
            // Also when a level has moved off the scale the last keyframe
            // chose: sent as a patch it would arrive pinned to the end of
            // that scale, and stay there until the next keyframe came round.
            // Not at every frame, though: levels no scale holds (wider apart
            // than the encoding spans) must not turn every patch into a
            // keyframe on a link that is slow to begin with.
            const std::uint64_t sinceKeyframeNs = nowNs - lastKeyframeNs;
            const bool offScale =
                sinceKeyframeNs >= kRescaleIntervalNs && !fitsOrigin(reduced.levels, origin);
            const bool keyframe = !sameGrid || sinceKeyframeNs >= kKeyframeIntervalNs || offScale;
            out.originDb = keyframe ? chooseOrigin(reduced.levels) : origin;
            quantise(reduced.levels, out.originDb, quantised);

            if (keyframe) {
                out.keyframe = true;
                out.levels = quantised;
                shadow = quantised;
                startHz = reduced.startHz;
                binWidthHz = reduced.binWidthHz;
                origin = out.originDb;
                lastKeyframeNs = nowNs;
                return out;
            }
            std::size_t first = 0;
            while (first < quantised.size() && quantised[first] == shadow[first]) {
                ++first;
            }
            std::size_t last = quantised.size();
            while (last > first && quantised[last - 1] == shadow[last - 1]) {
                --last;
            }
            if (first == last) {
                return std::nullopt;
            }
            out.keyframe = false;
            out.patchOffset = static_cast<std::uint32_t>(first);
            out.levels.assign(quantised.begin() + static_cast<std::ptrdiff_t>(first),
                              quantised.begin() + static_cast<std::ptrdiff_t>(last));
            std::copy(out.levels.begin(), out.levels.end(),
                      shadow.begin() + static_cast<std::ptrdiff_t>(first));
            return out;
        }

        /// A patch that changes nothing, for when the frame itself must reach
        /// the client (a pass boundary) though none of its bytes moved.
        [[nodiscard]] QuantisedFrame emptyPatch(const Reduced& reduced) const {
            QuantisedFrame out;
            out.startHz = reduced.startHz;
            out.binWidthHz = reduced.binWidthHz;
            out.gridBins = static_cast<std::uint32_t>(reduced.levels.size());
            out.originDb = origin;
            out.keyframe = false;
            out.patchOffset = 0;
            return out;
        }
    };

    void sendLoop() {
        SpectrumFramePtr lastSent;
        SpectrumFramePtr lastPassSent;
        std::uint64_t lastSendNs = 0;
        std::uint64_t lastPingNs = monotonicNs();
        std::uint64_t lastTelemetryNs = 0;

        // What the client holds of each grid, so a frame can be sent as the
        // bins that changed.
        Stream overviewStream;
        std::array<Stream, kMaxDetailWindows> detailStreams;
        const auto resetDetails = [&] {
            for (Stream& stream : detailStreams) {
                stream.reset();
            }
        };

        std::optional<AcquisitionConfig> configSent;
        std::uint32_t configGeneration = 0;

        while (m_alive.load()) {
            Prefs prefs;
            {
                const std::lock_guard lock(m_prefsMutex);
                prefs = m_prefs;
            }
            const auto intervalNs = static_cast<std::uint64_t>(1e9 / prefs.maxFps);

            if (const int displaced = m_displaced.exchange(0);
                displaced != 0 && !announceDisplaced(displaced)) {
                break;
            }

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
                overviewStream.reset();
                resetDetails();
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
                m_server.m_tap->waitFor(snapshot.generation, std::chrono::steady_clock::now() + 1s);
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
                overviewStream.reset();
                resetDetails();
            }

            lastSent = frame;
            if (frame->passComplete) {
                lastPassSent = frame;
            }

            // Each zoom window, at up to the node's resolution, when the
            // client is looking at a part of the span and the overview is
            // coarser than the spectrum there. Cut from the same frame as the
            // overview and sent just before it, so the client lays them
            // together. A client with several panels has a window for each.
            const double frameSpanHz =
                frame->binWidthHz * static_cast<double>(frame->binsDbfs.size());
            const Reduced overview = reduce(*frame, prefs.maxBins);
            std::array<std::optional<Reduced>, kMaxDetailWindows> details;
            std::uint8_t detailMask = 0;
            for (std::size_t i = 0; i < kMaxDetailWindows; ++i) {
                if (i < prefs.views.size() &&
                    prefs.views[i].toHz - prefs.views[i].fromHz < frameSpanHz * 0.9) {
                    Reduced cropped =
                        reduce(*frame, prefs.maxBins, prefs.views[i].fromHz, prefs.views[i].toHz);
                    if (!cropped.levels.empty() &&
                        cropped.binWidthHz < overview.binWidthHz * 0.75) {
                        details[i] = std::move(cropped);
                        detailMask |= static_cast<std::uint8_t>(1U << i);
                    }
                }
                if (!details[i]) {
                    detailStreams[i].reset();
                }
            }

            const auto stamp = [&](QuantisedFrame& out) {
                out.configGeneration = configGeneration;
                out.sequence = frame->sequence;
                out.wallTimeNs = frame->wallTimeNs;
                out.sweepPass = frame->sweepPass;
                out.sweepStep = frame->sweepStep;
                out.passComplete = frame->passComplete;
                out.averageCount = frame->averageCount;
                out.clippedFraction = frame->clippedFraction;
                out.sourceBinWidthHz = frame->binWidthHz;
            };

            bool detailSent = false;
            for (std::size_t i = 0; i < kMaxDetailWindows; ++i) {
                if (!details[i]) {
                    continue;
                }
                std::optional<QuantisedFrame> out = detailStreams[i].encode(*details[i], nowNs);
                if (out) {
                    stamp(*out);
                    out->detail = true;
                    out->detailIndex = static_cast<std::uint8_t>(i);
                    send(encodeFrame(*out, prefs.compress));
                    detailSent = true;
                }
            }

            std::optional<QuantisedFrame> out = overviewStream.encode(overview, nowNs);
            if (!out) {
                if (!detailSent && !frame->passComplete) {
                    // Nothing the client would see changed; not worth a byte.
                    continue;
                }
                // Something must still go out -- a pass boundary, or a detail
                // that only means anything once an overview carries it.
                out = overviewStream.emptyPatch(overview);
            }
            stamp(*out);
            out->hasDetail = detailMask != 0;
            out->detailMask = detailMask;

            m_inFlight.fetch_add(1);
            send(encodeFrame(*out, prefs.compress));
            m_framesSent.fetch_add(1, std::memory_order_relaxed);
            lastSendNs = monotonicNs();
        }
    }

    Server& m_server;
    std::unique_ptr<Connection> m_connection;
    std::string m_peer;
    std::atomic<bool> m_alive{true};
    std::atomic<bool> m_authenticated{false};
    std::atomic<bool> m_viewer{false};
    std::atomic<bool> m_streaming{false};
    std::atomic<bool> m_resync{true};
    /// Set by `displace`, taken by the sender; `m_displacedBy` (guarded by
    /// `m_prefsMutex`) names who took control.
    std::atomic<int> m_displaced{0};
    std::string m_displacedBy;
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

std::string resolveListenAddress(std::string_view given, std::string_view token) {
    if (!given.empty()) {
        return std::string(given);
    }
    return token.empty() ? "127.0.0.1" : "0.0.0.0";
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
    // The radio's whole range, at its fastest rate: what a node sweeps when
    // nobody has told it anything, or when what it was told cannot be used.
    const auto wholeRange = [this] {
        Profile whole;
        const SdrDeviceInfo& info = m_device->info();
        whole.name = "remote";
        whole.sweeping = true;
        whole.sweepPlan.segments = {
            SweepSegment{.startHz = info.minFrequencyHz, .stopHz = info.maxFrequencyHz}};
        const std::vector<double> rates = m_device->supportedSampleRates();
        if (const auto fastest = std::ranges::max_element(rates); fastest != rates.end()) {
            whole.sweepPlan.sampleRate = *fastest;
        }
        return whole;
    };

    Profile run;
    bool haveRun = false;
    bool fromStateFile = false;
    if (m_options.initialRun) {
        run = *m_options.initialRun;
        haveRun = true;
    } else if (!m_options.stateFile.empty() && std::filesystem::exists(m_options.stateFile)) {
        if (auto loaded = Profile::load(m_options.stateFile)) {
            run = std::move(*loaded);
            haveRun = true;
            fromStateFile = true;
            logInfo("remote", "resuming the run kept in {}", m_options.stateFile.string());
        } else {
            logWarn("remote", "{}", loaded.error().describe());
        }
    }
    if (!haveRun) {
        run = wholeRange();
    }

    auto applied = applyRun(run, m_options.autostart);
    if (!applied && fromStateFile) {
        // A state file can be read and still be useless: cut short by the
        // power failing as it was written, it parses as a run with no ranges.
        // An unattended node left idle by that sweeps and records nothing
        // until somebody notices, so it falls back as it does for a file that
        // does not parse at all.
        logWarn("remote", "the run kept in {} cannot be used ({}); sweeping the whole range",
                m_options.stateFile.string(), applied.error().describe());
        applied = applyRun(wholeRange(), m_options.autostart);
    }
    if (!applied) {
        logWarn("remote", "the starting run did not apply: {}", applied.error().describe());
    }

    if (auto listening = m_listener.listen(m_options.listenAddress, m_options.port); !listening) {
        return listening;
    }
    logInfo("remote", "listening on {}:{}{}", m_options.listenAddress, m_options.port,
            m_options.token.empty() ? " (no token)" : "");
    notifySystemd("READY=1");
    return ok();
}

Status Server::applyRun(const Profile& run, bool start) {
    {
        const std::lock_guard lock(m_engineMutex);
        if (!m_device) {
            return fail(ErrorCode::Unavailable, "the radio is not open");
        }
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

        applyDeviceParameters(*m_device, m_run.deviceParameters, "remote");
        // And forgotten: the kept run (and what clients are shown) holds only
        // settings this radio has, so a run saved on another radio cleans
        // itself up rather than being carried, and skipped, forever.
        const auto declaredSpan = m_device->parameters();
        const std::vector<SdrParameter> declared(declaredSpan.begin(), declaredSpan.end());
        std::erase_if(m_run.deviceParameters, [&declared](const auto& entry) {
            return std::ranges::none_of(declared, [&entry](const SdrParameter& parameter) {
                return parameter.key == entry.first;
            });
        });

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

NodeHealth Server::health() const {
    NodeHealth out;
    const Tap::Snapshot snapshot = m_tap->snapshot();
    const std::lock_guard lock(m_engineMutex);
    out.running = m_running;
    out.sweeping = m_run.sweeping;
    out.error = m_lastError;
    if (m_device) {
        out.radio = m_device->info().label;
        out.usbLink = m_device->info().linkDescription;
        out.sampleRate =
            m_run.sweeping
                ? m_run.sweepPlan.sampleRate
                : asDouble(m_device->getParameter("sample_rate").value_or(SdrValue{0.0}));
    }
    out.fftBackend = m_backend != nullptr ? std::string(m_backend->name()) : std::string{};
    const TelemetrySnapshot& stats = m_telemetry.snapshot();
    out.measuredSps = stats.stream.measuredSps;
    out.dropFraction = stats.stream.dropFraction;
    out.processedFraction = stats.process.processedFraction;
    out.samplesDelivered = m_telemetry.stream().samplesDelivered.load(std::memory_order_relaxed);
    const auto lost = m_telemetry.stream().samplesLostAtSource.load(std::memory_order_relaxed);
    if (out.samplesDelivered + lost > 0) {
        out.lostFraction =
            static_cast<double>(lost) / static_cast<double>(out.samplesDelivered + lost);
    }
    out.overruns = m_telemetry.stream().deviceOverruns.load(std::memory_order_relaxed);
    if (m_engine) {
        out.passes = m_engine->passCount();
        out.coverage = m_engine->lastPassCoverage();
        out.sweepRateHzPerSec = m_engine->measuredSweepRateHzPerSec();
        out.predictedPassSeconds = m_engine->schedule().estimatedPassSeconds;
    }
    const SpectrumFramePtr frame = snapshot.latestPass ? snapshot.latestPass : snapshot.latest;
    if (frame) {
        out.clippedFraction = frame->clippedFraction;
        for (std::size_t i = 0; i < frame->binsDbfs.size(); ++i) {
            if (frame->binsDbfs[i] > out.peakDbfs) {
                out.peakDbfs = frame->binsDbfs[i];
                out.peakHz = frame->startHz + frame->binWidthHz * (static_cast<double>(i) + 0.5);
            }
        }
    }
    return out;
}

bool Server::running() const {
    const std::lock_guard lock(m_engineMutex);
    return m_running;
}

Status Server::startLocked() {
    if (m_running) {
        return ok();
    }
    if (!m_device) {
        return fail(ErrorCode::Unavailable, "the radio is not open");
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
    if (!m_device) {
        return fail(ErrorCode::Unavailable, "the radio is not open");
    }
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
        auto existing = std::ranges::find_if(
            m_run.deviceParameters, [&key](const auto& entry) { return entry.first == key; });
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
    auto recorder = session::SessionRecorder::create(
        path, session::RecorderConfig{
                  {.binsPerLine = m_options.recordBinsPerLine, .sessionName = "remote"}});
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
        const double ageSeconds = std::chrono::duration<double>(now - entry.modified).count();
        const bool overSize = m_options.recordKeepBytes != 0 && total > m_options.recordKeepBytes;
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
    out.insert_or_assign(
        "fft_backend", std::string(m_backend != nullptr ? m_backend->name() : std::string_view{}));

    const std::lock_guard lock(m_engineMutex);
    if (!m_device) {
        return out;
    }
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
    if (!m_device) {
        return out;
    }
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
    out.insert_or_assign("recording", m_recorder ? m_recorder->path().string() : std::string{});
    return out;
}

::toml::table Server::telemetryTable() {
    ::toml::table out;
    // Before the engine's lock, never inside it: sessions take theirs first.
    out.insert_or_assign("viewers", static_cast<std::int64_t>(viewerCount()));
    out.insert_or_assign("controller", controllerConnected());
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
    for (const auto& reading :
         m_device ? m_device->healthReadings() : decltype(m_device->healthReadings()){}) {
        health.insert_or_assign(reading.label, reading.value);
    }
    out.insert_or_assign("health", std::move(health));
    return out;
}

void Server::adopt(std::shared_ptr<Session> session) {
    // A viewer joins and displaces nobody. A controller takes the place of
    // the one before it, and leaves the viewers alone.
    if (session->viewer()) {
        return;
    }
    // The one before it becomes a viewer rather than being dropped. Dropped,
    // a desktop that is still there reconnects by itself and takes the node
    // straight back, and two of them hand it to and fro for as long as both
    // are open. As a viewer it stays connected and stays a viewer, so control
    // rests with whoever asked for it last. If the old link was a dead one
    // instead -- the same operator, reconnecting -- the viewer it leaves is
    // dropped when its silence runs out, like any other. It is not held to
    // `maxViewers`: it was being served already.
    const bool mayWatch = m_options.maxViewers > 0;
    const std::lock_guard lock(m_sessionsMutex);
    for (const auto& existing : m_sessions) {
        if (existing != session && existing->authenticated() && existing->alive() &&
            !existing->viewer()) {
            logInfo("remote", "{} takes control from {}, which {}", session->peer(),
                    existing->peer(), mayWatch ? "now watches" : "is dropped");
            existing->displace(session->peer(), mayWatch);
        }
    }
}

std::size_t Server::viewerCount() const {
    const std::lock_guard lock(m_sessionsMutex);
    return static_cast<std::size_t>(
        std::ranges::count_if(m_sessions, [](const std::shared_ptr<Session>& session) {
            return session->authenticated() && session->alive() && session->viewer();
        }));
}

bool Server::controllerConnected() const {
    const std::lock_guard lock(m_sessionsMutex);
    return std::ranges::any_of(m_sessions, [](const std::shared_ptr<Session>& session) {
        return session->authenticated() && session->alive() && !session->viewer();
    });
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
            watchdogTick(now);
            if (watchdogTripped()) {
                return;
            }
            // systemd's own watchdog (WatchdogSec= in the unit): this loop
            // reaching here is the proof of life, so a node hung inside a
            // driver call -- which no in-process check can undo -- is killed
            // and restarted.
            notifySystemd("WATCHDOG=1");
            lastSampleNs = now;
        }
    }
}

void Server::broadcastNotice(std::string_view level, std::string_view message) {
    std::vector<std::shared_ptr<Session>> sessions;
    {
        const std::lock_guard lock(m_sessionsMutex);
        sessions = m_sessions;
    }
    for (const auto& session : sessions) {
        session->notice(level, message);
    }
}

void Server::broadcastState() {
    std::vector<std::shared_ptr<Session>> sessions;
    {
        const std::lock_guard lock(m_sessionsMutex);
        sessions = m_sessions;
    }
    for (const auto& session : sessions) {
        // Not one still in its handshake: Welcome comes first.
        if (session->authenticated()) {
            session->sendState();
        }
    }
}

void Server::watchdogTick(std::uint64_t nowNs) {
    if (m_options.watchdogSeconds <= 0.0) {
        return;
    }
    const auto limitNs = static_cast<std::uint64_t>(m_options.watchdogSeconds * 1e9);
    constexpr std::uint64_t kHealthyResetNs = 600'000'000'000ULL; // 10 min
    constexpr int kMaxStrikes = 3;

    // Samples from the radio, not frames: with the radio silent the sweep
    // engine still publishes passes -- every step marked unmeasured -- so a
    // frame count would look healthy through a dead stream. The raw counter,
    // not the smoothed rate, which only ever decays towards zero.
    bool running = false;
    bool delivering = false;
    {
        const std::lock_guard lock(m_engineMutex);
        running = m_running;
        const std::uint64_t samples =
            m_telemetry.stream().samplesDelivered.load(std::memory_order_relaxed);
        delivering = samples != m_watchdogSamples;
        m_watchdogSamples = samples;
    }

    if (!running) {
        // Stopped on purpose; nothing to watch. Starting again starts the clock.
        m_watchdogLastFrameNs = nowNs;
        return;
    }
    if (delivering) {
        m_watchdogLastFrameNs = nowNs;
        if (m_watchdogStrikes > 0 && nowNs - m_watchdogLastRecoveryNs > kHealthyResetNs) {
            m_watchdogStrikes = 0;
        }
        return;
    }
    if (m_watchdogLastFrameNs == 0 || nowNs - m_watchdogLastFrameNs < limitNs) {
        if (m_watchdogLastFrameNs == 0) {
            m_watchdogLastFrameNs = nowNs;
        }
        return;
    }

    // Stalled.
    const std::string what = std::format("no samples from the radio for {:.0f} s",
                                         static_cast<double>(nowNs - m_watchdogLastFrameNs) / 1e9);
    if (m_watchdogFatal.empty() && ++m_watchdogStrikes > kMaxStrikes) {
        m_watchdogFatal = what + ", and restarting it has not helped";
    }
    if (!m_watchdogFatal.empty()) {
        logError("remote", "watchdog: {}; exiting so the service restarts", m_watchdogFatal);
        broadcastNotice("error", std::format("node: {}; restarting the node", m_watchdogFatal));
        return;
    }
    logWarn("remote", "watchdog: {}; reopening the radio (attempt {})", what, m_watchdogStrikes);
    broadcastNotice("warning", std::format("node: {}; restarting the radio", what));
    m_watchdogLastRecoveryNs = nowNs;
    if (auto recovered = recoverRadio(); !recovered) {
        // The radio is gone from the bus, or will not open. Waiting for it is
        // the service manager's job: exit, and each restart (every few seconds
        // under the systemd unit) tries to open it afresh until it is back.
        m_watchdogFatal = std::format("{}, and reopening the radio failed: {}", what,
                                      recovered.error().describe());
        logError("remote", "watchdog: {}; exiting so the service restarts", m_watchdogFatal);
        broadcastNotice("error", std::format("node: {}; restarting the node", m_watchdogFatal));
        return;
    }
    m_watchdogLastFrameNs = monotonicNs();
}

Status Server::recoverRadio() {
    {
        const std::lock_guard lock(m_engineMutex);
        stopLocked();
        // Closed before reopening: one process cannot hold the same radio
        // twice, and a fresh open is what clears a wedged USB stream.
        m_device.reset();
        auto device = SdrDeviceManager::instance().openSpecifier(m_options.deviceSpecifier);
        if (!device) {
            m_lastError = device.error().describe();
            return std::unexpected(device.error());
        }
        m_device = std::move(*device);
        applyDeviceParameters(*m_device, m_run.deviceParameters, "remote");
        if (auto started = startLocked(); !started) {
            m_lastError = started.error().describe();
            return started;
        }
    }
    logInfo("remote", "watchdog: radio reopened and the run restarted");
    broadcastNotice("info", "node: radio restarted; sweeping again");
    broadcastState();
    return ok();
}

} // namespace sweeppp::remote

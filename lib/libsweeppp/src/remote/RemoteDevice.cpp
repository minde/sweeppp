// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sweeppp/remote/RemoteDevice.hpp"

#include "sweeppp/core/Clock.hpp"
#include "sweeppp/core/Log.hpp"
#include "sweeppp/core/Toml.hpp"
#include "sweeppp/core/Version.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <sweeps/FileFormat.hpp>

namespace sweeppp::remote {

using namespace std::chrono_literals;

namespace {

constexpr std::string_view kLinkGroup = "Remote link";
constexpr std::string_view kMaxFpsKey = "link_max_fps";
constexpr std::string_view kMaxBinsKey = "link_max_bins";
constexpr std::string_view kCompressKey = "link_compress";
constexpr std::string_view kPartialsKey = "link_partials";

constexpr std::uint64_t kSilenceLimitNs = 30'000'000'000ULL;

[[nodiscard]] bool isLinkKey(std::string_view key) {
    return key.starts_with("link_");
}

std::vector<SdrParameter> linkParameters(bool compressionPossible) {
    std::vector<SdrParameter> out;

    out.push_back(SdrParameter{
        .key = std::string(kMaxFpsKey),
        .label = "Update rate",
        .group = std::string(kLinkGroup),
        .type = SdrParameterType::Double,
        .unit = "Hz",
        .min = 0.5,
        .max = 30.0,
        .step = 0.5,
        .description = "Most frames per second the node sends. The node always "
                       "sends completed passes first, so the waterfall keeps every "
                       "line it can; lower this on a slow link.",
        .defaultValue = 5.0,
    });

    SdrParameter bins{
        .key = std::string(kMaxBinsKey),
        .label = "Resolution",
        .group = std::string(kLinkGroup),
        .type = SdrParameterType::Int,
        .unit = "bins",
        .min = 256,
        .max = 65536,
        .description = "Most bins per frame. A wider grid is reduced to this by keeping "
                       "the peak of each group, so narrow signals survive. What the "
                       "node records is set on the node (--record-bins).",
        .defaultValue = std::int64_t{4096},
    };
    for (const int value : {512, 1024, 2048, 4096, 8192, 16384, 32768, 65536}) {
        bins.enumValues.push_back(
            SdrEnumValue{.value = std::to_string(value), .label = std::to_string(value)});
    }
    out.push_back(std::move(bins));

    out.push_back(SdrParameter{
        .key = std::string(kCompressKey),
        .label = "Compress",
        .group = std::string(kLinkGroup),
        .type = SdrParameterType::Bool,
        .readOnly = !compressionPossible,
        .description = compressionPossible
                           ? "Deflate each frame; roughly halves the bytes on the link."
                           : "Needs zlib on both ends.",
        .defaultValue = compressionPossible,
    });

    out.push_back(SdrParameter{
        .key = std::string(kPartialsKey),
        .label = "Show sweep progress",
        .group = std::string(kLinkGroup),
        .type = SdrParameterType::Bool,
        .description = "Send the sweep as it draws in, not only completed passes. Off "
                       "saves the most bandwidth on a wide, slow sweep.",
        .defaultValue = true,
    });
    return out;
}

std::string formatRate(double bytesPerSec) {
    return toml_util::formatByteRate(bytesPerSec);
}

} // namespace

// ---- connecting ---------------------------------------------------------------

Result<std::unique_ptr<RemoteDevice>> RemoteDevice::connect(std::string_view id) {
    auto endpoint = parseEndpoint(id);
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }

    std::unique_ptr<RemoteDevice> device(new RemoteDevice());
    device->m_endpoint = *endpoint;
    device->m_id = std::string(id);
    device->m_compress = compressionAvailable();

    auto connection = Connection::connect(endpoint->host, endpoint->port, 5s);
    if (!connection) {
        return std::unexpected(connection.error());
    }
    std::shared_ptr<Connection> shared = std::move(*connection);
    if (auto greeted = device->handshake(*shared); !greeted) {
        return std::unexpected(greeted.error());
    }
    {
        const std::lock_guard lock(device->m_mutex);
        device->m_connection = shared;
        device->m_linkState = "connected";
    }
    device->m_connected.store(true);
    device->sendStreamPrefs();
    if (device->readOnly()) {
        device->pushNotice("info", "connected read-only: this node is driven from elsewhere, "
                                   "and its range and settings cannot be changed here");
    }

    device->m_link =
        std::jthread([raw = device.get()](std::stop_token stop) { raw->linkLoop(stop); });
    return device;
}

RemoteDevice::~RemoteDevice() {
    m_link.request_stop();
    {
        const std::lock_guard lock(m_mutex);
        if (m_connection) {
            m_connection->shutdown();
        }
    }
    m_wake.notify_all();
    if (m_link.joinable()) {
        m_link.join();
    }
}

Status RemoteDevice::handshake(Connection& connection) {
    // A controller says the oldest protocol, which is all it uses, so that it
    // still works against a node not yet updated; see kOldestProtocolVersion.
    // A client another one took control from comes back as the viewer the
    // node made of it, or reconnecting would take the node back by itself.
    const bool watch = m_endpoint.watch || m_displaced.load();
    const std::uint32_t protocol = watch ? kProtocolVersion : kOldestProtocolVersion;
    ::toml::table hello{{"protocol", static_cast<std::int64_t>(protocol)},
                        {"token", m_endpoint.token},
                        {"client", std::format("Sweep++ {}", versionString())},
                        {"role", std::string(watch ? kRoleWatch : kRoleControl)}};
    if (auto sent = connection.send(tomlMessage(MessageType::Hello, hello)); !sent) {
        return sent;
    }

    // Welcome, then State; anything else first is a server that is not this
    // protocol.
    bool welcomed = false;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto received = connection.receive(2s);
        if (!received) {
            return std::unexpected(received.error());
        }
        if (!received->has_value()) {
            continue;
        }
        const Message& message = **received;
        if (message.type == MessageType::Reject) {
            auto reason = parseToml(message);
            return fail(ErrorCode::PermissionDenied, "the node refused the connection: {}",
                        reason ? (*reason)["reason"].value_or(std::string{"no reason"})
                               : std::string{"no reason"});
        }
        auto table = parseToml(message);
        if (!table) {
            return std::unexpected(table.error());
        }
        if (message.type == MessageType::Welcome) {
            adoptWelcome(*table);
            welcomed = true;
        } else if (message.type == MessageType::State && welcomed) {
            adoptState(*table);
            return ok();
        }
    }
    return fail(ErrorCode::TimedOut, "the node did not finish the handshake");
}

void RemoteDevice::adoptWelcome(const ::toml::table& welcome) {
    const std::lock_guard lock(m_mutex);

    // Only from the first welcome: `info()` is read without a lock, and a
    // reconnect reaches the same radio.
    SdrDeviceInfo info;
    const bool firstWelcome = m_info.driver.empty();
    if (const auto* device = welcome["device"].as_table()) {
        info = deviceInfoFromToml(*device);
    }
    // Named as what it is to this application -- a remote node at an address
    // -- so a profile reopens it there, while the label says what radio it is.
    const std::string radio = info.label.empty() ? info.driver : info.label;
    info.label = std::format("{} @ {}", radio, m_endpoint.host);
    info.driver = std::string(kRemoteDriver);
    info.id = m_id;
    info.linkDescription = "Sweep++ remote link";
    if (firstWelcome) {
        m_info = std::move(info);
    }

    std::vector<SdrParameter> parameters;
    if (const auto* list = welcome["parameters"].as_array()) {
        for (const ::toml::node& node : *list) {
            if (const auto* entry = node.as_table()) {
                parameters.push_back(parameterFromToml(*entry));
            }
        }
    }
    // On a reconnect the list is almost always the same radio's, and the UI
    // may hold a span into the old one: only replace it when it changed.
    const bool changed = parameters.size() != m_serverParameters.size() ||
                         !std::ranges::equal(parameters, m_serverParameters,
                                             [](const SdrParameter& a, const SdrParameter& b) {
                                                 return a.key == b.key && a.type == b.type;
                                             });

    m_sampleRates.clear();
    if (const auto* rates = welcome["sample_rates"].as_array()) {
        for (const ::toml::node& node : *rates) {
            m_sampleRates.push_back(node.value_or(0.0));
        }
    }
    if (m_rxPorts.empty()) {
        if (const auto* ports = welcome["rx_ports"].as_array()) {
            for (const ::toml::node& node : *ports) {
                if (const auto* entry = node.as_table()) {
                    m_rxPorts.push_back(rxPortFromToml(*entry));
                }
            }
        }
    }
    m_retuneSettle = welcome["retune_settle"].value_or(0.0);
    m_deliverySamples = welcome["delivery_samples"].value_or(0.0);
    m_nativeFormat = static_cast<SampleFormat>(welcome["native_format"].value_or(std::int64_t{0}));
    m_serverCompresses = welcome["compression"].value_or(false);
    if (!(m_serverCompresses && compressionAvailable())) {
        m_compress = false;
    }
    // What the node made of this client, which is not always what was asked:
    // a watch token makes a viewer of anyone. A node from before roles says
    // nothing, and there every client is the controller.
    const bool readOnly = welcome["role"].value_or(std::string{kRoleControl}) == kRoleWatch;
    const bool roleChanged = m_readOnly.exchange(readOnly) != readOnly;

    if (changed || m_parameters.empty()) {
        m_serverParameters = std::move(parameters);
        rebuildParameters();
    } else if (roleChanged) {
        // In place, for the same reason: the list is the same, only whether
        // this client may set what is on it has changed.
        for (std::size_t i = 0; i < m_serverParameters.size() && i < m_parameters.size(); ++i) {
            m_parameters[i].readOnly = readOnly || m_serverParameters[i].readOnly;
        }
    }
    if (roleChanged) {
        m_stateSerial.fetch_add(1);
    }
}

void RemoteDevice::rebuildParameters() {
    m_parameters = m_serverParameters;
    if (m_readOnly.load()) {
        // Shown, greyed: a viewer sees the radio's settings and sets none.
        for (SdrParameter& parameter : m_parameters) {
            parameter.readOnly = true;
        }
    }
    for (SdrParameter& link : linkParameters(m_serverCompresses && compressionAvailable())) {
        m_parameters.push_back(std::move(link));
    }
}

void RemoteDevice::adoptState(const ::toml::table& state) {
    const std::lock_guard lock(m_mutex);
    m_nodeRunning = state["running"].value_or(false);
    m_nodeSweeping = state["sweeping"].value_or(true);
    m_recording = state["recording"].value_or(std::string{});
    if (const auto* values = state["values"].as_table()) {
        for (const auto& [key, node] : *values) {
            if (auto value = readValue(node)) {
                m_values.insert_or_assign(std::string(key.str()), *value);
            }
        }
    }
    if (const auto* profile = state["profile"].as_table()) {
        if (auto parsed = Profile::fromTable(*profile, "remote", "remote node")) {
            m_nodeProfile = std::move(*parsed);
        }
    }
    // An error the node has not reported before means the run this client was
    // watching is over. The same one again is only the node repeating itself --
    // in a State sent before it heard this client's latest `run`, and arriving
    // after -- and must not switch off a stream that was just asked for.
    const std::string error = state["error"].value_or(std::string{});
    if (!error.empty() && !m_nodeRunning && error != m_nodeError) {
        m_active.store(false);
    }
    m_nodeError = error;
    m_stateSerial.fetch_add(1);
}

// ---- ISdrDevice -----------------------------------------------------------------

std::span<const SdrParameter> RemoteDevice::parameters() const noexcept {
    return m_parameters;
}

Result<SdrValue> RemoteDevice::getParameter(std::string_view key) const {
    const std::lock_guard lock(m_mutex);
    if (key == kMaxFpsKey) {
        return SdrValue{m_maxFps};
    }
    if (key == kMaxBinsKey) {
        return SdrValue{m_maxBins};
    }
    if (key == kCompressKey) {
        return SdrValue{m_compress};
    }
    if (key == kPartialsKey) {
        return SdrValue{m_partials};
    }
    if (const auto found = m_values.find(key); found != m_values.end()) {
        return found->second;
    }
    for (const SdrParameter& parameter : m_serverParameters) {
        if (parameter.key == key) {
            return parameter.defaultValue;
        }
    }
    return fail(ErrorCode::NotFound, "the node's radio has no parameter '{}'", key);
}

Status RemoteDevice::setParameter(std::string_view key, const SdrValue& value) {
    const auto spec = std::ranges::find_if(
        m_parameters, [key](const SdrParameter& parameter) { return parameter.key == key; });
    if (spec == m_parameters.end()) {
        return fail(ErrorCode::NotFound, "the node's radio has no parameter '{}'", key);
    }
    auto coerced = spec->coerce(value);
    if (!coerced) {
        return std::unexpected(coerced.error());
    }

    if (isLinkKey(key)) {
        {
            const std::lock_guard lock(m_mutex);
            if (key == kMaxFpsKey) {
                m_maxFps = asDouble(*coerced, m_maxFps);
            } else if (key == kMaxBinsKey) {
                m_maxBins = asInt(*coerced, m_maxBins);
            } else if (key == kCompressKey) {
                m_compress =
                    asBool(*coerced, m_compress) && m_serverCompresses && compressionAvailable();
            } else if (key == kPartialsKey) {
                m_partials = asBool(*coerced, m_partials);
            }
        }
        sendStreamPrefs();
        return ok();
    }

    if (m_readOnly.load()) {
        // The planner's sample rate (below) is still taken: it is this side's
        // working value and was never sent. Nothing else is.
        const std::lock_guard lock(m_mutex);
        if (key == "sample_rate" && m_nodeSweeping) {
            m_values.insert_or_assign(std::string(key), *coerced);
            return ok();
        }
        return fail(ErrorCode::PermissionDenied,
                    "this connection to {} is read-only; '{}' was not changed", m_endpoint.host,
                    key);
    }

    bool sendIt = true;
    {
        const std::lock_guard lock(m_mutex);
        m_values.insert_or_assign(std::string(key), *coerced);
        // On a sweep the sample rate belongs to the plan, which `run` carries.
        // The desktop's planner writes it here while planning a schedule it
        // only displays; forwarding that would restart the node's sweep.
        if (key == "sample_rate" && m_nodeSweeping) {
            sendIt = false;
        }
    }
    if (!sendIt) {
        return ok();
    }

    ::toml::table control{{"op", "set"}, {"key", std::string(key)}};
    writeValue(control, "value", *coerced);
    return sendControl(control);
}

std::vector<double> RemoteDevice::supportedSampleRates() const {
    const std::lock_guard lock(m_mutex);
    return m_sampleRates;
}

Status RemoteDevice::start(BlockPool&, const StreamConfig&, IqCallback) {
    return fail(ErrorCode::Unsupported,
                "a remote node streams finished spectrum, not samples; it is driven through "
                "its run controls");
}

Status RemoteDevice::retune(double) {
    return fail(ErrorCode::Unsupported, "a remote node tunes itself");
}

double RemoteDevice::deliveryGranularitySeconds(double sampleRate) const noexcept {
    return sampleRate > 0.0 ? m_deliverySamples / sampleRate : 0.0;
}

std::vector<ISdrDevice::HealthReading> RemoteDevice::healthReadings() const {
    std::vector<HealthReading> out;

    const bool up = m_connected.load();
    std::string state;
    std::string recording;
    ::toml::table telemetry;
    bool running = false;
    bool sweeping = true;
    {
        const std::lock_guard lock(m_mutex);
        state = m_linkState;
        recording = m_recording;
        telemetry = m_telemetry;
        running = m_nodeRunning;
        sweeping = m_nodeSweeping;
    }

    out.push_back(HealthReading{.label = "Link", .value = state, .alarm = !up});

    // Who else is on the node. Absent from a node that predates roles.
    const auto viewers = telemetry["viewers"].value<std::int64_t>();
    if (m_readOnly.load()) {
        const bool driven = telemetry["controller"].value_or(false);
        out.push_back(
            HealthReading{.label = "Role",
                          .value = std::format("viewer, read-only{}",
                                               driven ? "" : " (no controller connected)")});
    } else {
        out.push_back(HealthReading{.label = "Role",
                                    .value = viewers && *viewers > 0
                                                 ? std::format("controller, {} viewer{}", *viewers,
                                                               *viewers == 1 ? "" : "s")
                                                 : std::string{"controller"}});
    }

    const double down = m_downBytesPerSec.load();
    out.push_back(HealthReading{.label = "Downlink",
                                .value = formatRate(down),
                                .numeric = static_cast<float>(down / 1024.0),
                                .minimum = 0.0F,
                                .maximum = 256.0F});

    const double rtt = m_roundTripMs.load();
    out.push_back(HealthReading{.label = "Round trip",
                                .value = rtt > 0.0 ? std::format("{:.0f} ms", rtt) : "-",
                                .numeric = static_cast<float>(rtt),
                                .minimum = 0.0F,
                                .maximum = 2000.0F,
                                .alarm = rtt > 3000.0});

    out.push_back(HealthReading{.label = "Node",
                                .value = !running   ? "stopped"
                                         : sweeping ? "sweeping"
                                                    : "fixed tune"});

    if (running) {
        const double coverage = telemetry["coverage"].value_or(0.0);
        const double drops = telemetry["drop_fraction"].value_or(0.0);
        const double rate = telemetry["sweep_rate"].value_or(0.0);
        if (sweeping) {
            out.push_back(
                HealthReading{.label = "Node sweep rate",
                              .value = std::format("{}/s", toml_util::formatFrequencyShort(rate))});
            out.push_back(HealthReading{.label = "Node pass coverage",
                                        .value = std::format("{:.0f} %", coverage * 100.0),
                                        .numeric = static_cast<float>(coverage * 100.0),
                                        .minimum = 0.0F,
                                        .maximum = 100.0F,
                                        .alarm = coverage < 0.5});
        }
        out.push_back(HealthReading{.label = "Node drops",
                                    .value = std::format("{:.1f} %", drops * 100.0),
                                    .numeric = static_cast<float>(drops * 100.0),
                                    .minimum = 0.0F,
                                    .maximum = 100.0F,
                                    .alarm = drops > 0.05});
    }

    out.push_back(HealthReading{
        .label = "Node recording",
        .value = recording.empty() ? "off" : std::filesystem::path(recording).filename().string()});

    if (const auto* health = telemetry["health"].as_table()) {
        for (const auto& [label, node] : *health) {
            out.push_back(HealthReading{.label = std::format("Radio {}", label.str()),
                                        .value = node.value_or(std::string{})});
        }
    }
    return out;
}

// ---- driving the node -------------------------------------------------------------

void RemoteDevice::setFrameSink(FrameBus* bus) {
    const std::lock_guard lock(m_sinkMutex);
    m_sink = bus;
}

Status RemoteDevice::run(const Profile& profile) {
    if (m_readOnly.load()) {
        // A viewer watches whatever the node is doing, or will do once its
        // controller starts it.
        return attach();
    }
    Profile sent = profile;
    // The link's own settings stay here; the node's radio has no such keys.
    std::erase_if(sent.deviceParameters, [](const auto& entry) { return isLinkKey(entry.first); });
    {
        const std::lock_guard lock(m_mutex);
        m_lastRun = sent;
        m_nodeSweeping = sent.sweeping;
    }
    m_active.store(true);
    ::toml::table control{{"op", "run"}, {"profile", sent.toTable()}};
    return sendControl(control);
}

Status RemoteDevice::attach() {
    m_active.store(true);
    return sendControl(::toml::table{{"op", "attach"}});
}

void RemoteDevice::stopRun() {
    m_active.store(false);
    // A viewer's Stop stops its own stream; the node is not its to stop.
    (void)sendControl(::toml::table{{"op", m_readOnly.load() ? "detach" : "stop"}});
}

void RemoteDevice::detach() {
    m_active.store(false);
    (void)sendControl(::toml::table{{"op", "detach"}});
    setFrameSink(nullptr);
}

bool RemoteDevice::nodeRunning() const {
    const std::lock_guard lock(m_mutex);
    return m_nodeRunning;
}

std::optional<Profile> RemoteDevice::nodeProfile() const {
    const std::lock_guard lock(m_mutex);
    return m_nodeProfile;
}

std::vector<std::pair<std::string, std::string>> RemoteDevice::takeNotices() {
    const std::lock_guard lock(m_mutex);
    std::vector<std::pair<std::string, std::string>> out;
    out.swap(m_notices);
    return out;
}

void RemoteDevice::pushNotice(std::string level, std::string message) {
    const std::lock_guard lock(m_mutex);
    if (m_notices.size() < 64) {
        m_notices.emplace_back(std::move(level), std::move(message));
    }
}

Status RemoteDevice::sendControl(const ::toml::table& control) {
    std::shared_ptr<Connection> connection;
    {
        const std::lock_guard lock(m_mutex);
        connection = m_connection;
    }
    if (!connection || !m_connected.load()) {
        return fail(ErrorCode::Unavailable, "the link to {} is down; reconnecting",
                    m_endpoint.host);
    }
    return connection->send(tomlMessage(MessageType::Control, control));
}

void RemoteDevice::sendStreamPrefs() {
    ::toml::table control{{"op", "stream"}};
    {
        const std::lock_guard lock(m_mutex);
        control.insert_or_assign("max_fps", m_maxFps);
        control.insert_or_assign("max_bins", m_maxBins);
        control.insert_or_assign("compress", m_compress);
        control.insert_or_assign("partials", m_partials);
        // Every window for a node that serves several, and the one range
        // covering them all for a node that knows of one: it reads these two
        // keys and passes over `views`.
        ::toml::array views;
        for (const ViewWindow& view : m_views) {
            views.push_back(::toml::array{view.fromHz, view.toHz});
        }
        control.insert_or_assign("views", std::move(views));
        control.insert_or_assign("view_from", m_views.empty() ? 0.0 : m_views.front().fromHz);
        control.insert_or_assign("view_to", m_views.empty() ? 0.0 : m_views.back().toHz);
        m_viewsSent = m_views;
    }
    (void)sendControl(control);
}

void RemoteDevice::setView(double fromHz, double toHz) {
    setViews({ViewWindow{.fromHz = fromHz, .toHz = toHz}});
}

void RemoteDevice::setViews(std::vector<ViewWindow> views) {
    views = mergeViews(std::move(views));
    const std::lock_guard lock(m_mutex);
    if (views != m_views) {
        m_views = std::move(views);
        m_viewChangedNs = monotonicNs();
    }
}

// ---- the link thread --------------------------------------------------------------

void RemoteDevice::handle(const Message& message) {
    switch (message.type) {
    case MessageType::Frame: {
        // Acknowledged on arrival, whatever becomes of it: the node only needs
        // to know the frame is off the wire, so it can send the next.
        std::shared_ptr<Connection> connection;
        {
            const std::lock_guard lock(m_mutex);
            connection = m_connection;
        }
        auto decoded = decodeFrame(message);
        if (!decoded) {
            logWarn("remote", "{}", decoded.error().describe());
            // Still acknowledged: the node counts frames, not good ones.
            if (connection) {
                (void)connection->send(Message{.type = MessageType::Ack, .payload = {}});
            }
            return;
        }
        // Detail frames ride along with the overview after them and are not
        // counted by the node's window.
        if (connection && !decoded->detail) {
            (void)connection->send(Message{.type = MessageType::Ack, .payload = {}});
        }
        handleFrame(*decoded);
        return;
    }
    case MessageType::Ping: {
        std::shared_ptr<Connection> connection;
        {
            const std::lock_guard lock(m_mutex);
            connection = m_connection;
        }
        if (connection) {
            (void)connection->send(Message{.type = MessageType::Pong, .payload = {}});
        }
        return;
    }
    case MessageType::Pong: {
        const std::uint64_t sent = m_pingSentNs.exchange(0);
        if (sent != 0) {
            m_roundTripMs.store(static_cast<double>(monotonicNs() - sent) / 1e6);
        }
        return;
    }
    default:
        break;
    }

    auto table = parseToml(message);
    if (!table) {
        logWarn("remote", "{}", table.error().describe());
        return;
    }
    switch (message.type) {
    case MessageType::Welcome: {
        // Mid-stream, a Welcome is the node saying this client's role has
        // changed: another one took control, and this one now watches.
        const bool controlled = !m_readOnly.load();
        adoptWelcome(*table);
        if (controlled && m_readOnly.load()) {
            logInfo("remote", "another client took control of {}; now read-only", m_endpoint.host);
            m_displaced.store(true);
        }
        return;
    }
    case MessageType::State:
        adoptState(*table);
        return;
    case MessageType::Config: {
        const auto generation =
            static_cast<std::uint32_t>((*table)["generation"].value_or(std::int64_t{0}));
        AcquisitionConfig config = acquisitionConfigFromToml(*table);
        // The node's id inside every frame's config would name a radio this
        // desktop cannot open; the session should name the link it came over.
        config.deviceLabel = m_info.label;
        m_configs.insert_or_assign(generation, std::move(config));
        while (m_configs.size() > 8) {
            m_configs.erase(m_configs.begin());
        }
        return;
    }
    case MessageType::Telemetry: {
        const std::lock_guard lock(m_mutex);
        m_telemetry = std::move(*table);
        if (const auto* recording = m_telemetry["recording"].as_string()) {
            m_recording = recording->get();
        }
        m_nodeRunning = m_telemetry["running"].value_or(m_nodeRunning);
        return;
    }
    case MessageType::Notice: {
        std::string level = (*table)["level"].value_or(std::string{"info"});
        std::string text = (*table)["message"].value_or(std::string{});
        logInfo("remote", "node {}: {}", level, text);
        if (level == "error") {
            // A run the node refused is not running, whatever was asked.
            m_active.store(false);
        }
        pushNotice(std::move(level), std::move(text));
        return;
    }
    case MessageType::Reject: {
        // Mid-stream, the node is showing this client out -- another one took
        // control and it serves no viewers. Coming back would only take the
        // node from that one, so the link stays down until the operator
        // connects again.
        std::string reason = (*table)["reason"].value_or(std::string{});
        pushNotice("error", std::format("the node refused this client: {}", reason));
        const std::lock_guard lock(m_mutex);
        m_refused = std::move(reason);
        return;
    }
    default:
        return;
    }
}

bool RemoteDevice::Grid::apply(const QuantisedFrame& frame) {
    if (frame.keyframe) {
        levels = frame.levels;
        startHz = frame.startHz;
        binWidthHz = frame.binWidthHz;
        origin = frame.originDb;
        generation = frame.configGeneration;
        valid = levels.size() == frame.gridBins;
        return valid;
    }
    // A patch only means something against the grid it was cut from; one that
    // does not fit waits for the next keyframe, which the node sends every few
    // seconds anyway.
    if (!valid || levels.size() != frame.gridBins || generation != frame.configGeneration ||
        startHz != frame.startHz || binWidthHz != frame.binWidthHz) {
        return false;
    }
    std::copy(frame.levels.begin(), frame.levels.end(),
              levels.begin() + static_cast<std::ptrdiff_t>(frame.patchOffset));
    return true;
}

std::vector<float> RemoteDevice::Grid::dequantised() const {
    std::vector<float> out(levels.size());
    for (std::size_t i = 0; i < levels.size(); ++i) {
        out[i] = static_cast<float>(sweeps::dequantiseDb(levels[i], static_cast<double>(origin)));
    }
    return out;
}

namespace {

/// The most bins a published frame gets. The grid published is the node's own
/// resolution up to this, whether or not a zoom detail is being received, so
/// it stays the same size while the operator zooms in and out -- the waterfall
/// and the traces never see the grid change under them. A local HackRF sweep
/// of 70 MHz-6 GHz at 200 kHz is about 45k bins; this leaves room for finer.
constexpr double kPublishedBinsCap = 131072.0;

} // namespace

void RemoteDevice::handleFrame(const QuantisedFrame& frame) {
    if (frame.detail) {
        // Kept until the overview cut from the same spectrum arrives -- it is
        // sent right after -- which is what gets drawn.
        Grid& detail = m_details[frame.detailIndex % m_details.size()];
        if (!detail.apply(frame)) {
            detail.valid = false;
        }
        return;
    }
    if (!m_overview.apply(frame) || !m_active.load()) {
        return;
    }

    auto spectrum = std::make_shared<SpectrumFrame>();
    spectrum->sequence = ++m_sequence;
    // Restamped with this machine's clock: everything downstream measures
    // intervals against its own monotonic time, and the node's is unrelated.
    spectrum->hostTimeNs = monotonicNs();
    spectrum->wallTimeNs = frame.wallTimeNs;
    spectrum->sweepPass = frame.sweepPass;
    spectrum->sweepStep = frame.sweepStep;
    spectrum->passComplete = frame.passComplete;
    spectrum->averageCount = frame.averageCount;
    spectrum->clippedFraction = frame.clippedFraction;

    const std::vector<float> overview = m_overview.dequantised();
    const double spanHz = m_overview.binWidthHz * static_cast<double>(overview.size());
    const double publishedBinWidthHz =
        frame.sourceBinWidthHz > 0.0 ? std::max(frame.sourceBinWidthHz, spanHz / kPublishedBinsCap)
                                     : m_overview.binWidthHz;

    if (publishedBinWidthHz >= m_overview.binWidthHz * 0.999) {
        // The overview already carries all the node has: nothing to lay over.
        spectrum->startHz = m_overview.startHz;
        spectrum->binWidthHz = m_overview.binWidthHz;
        spectrum->binsDbfs = overview;
    } else {
        const auto bins = static_cast<std::size_t>(std::llround(spanHz / publishedBinWidthHz));
        const double binWidthHz = spanHz / static_cast<double>(bins);
        spectrum->startHz = m_overview.startHz;
        spectrum->binWidthHz = binWidthHz;
        spectrum->binsDbfs.assign(bins, kUnmeasuredDbfs);
        resamplePeak(m_overview.startHz, m_overview.binWidthHz, overview.data(), overview.size(),
                     spectrum->startHz, binWidthHz, spectrum->binsDbfs.data(), bins, false);
        // Each window the node says belongs with this overview; one it has
        // stopped sending is left out, however recent this client's copy.
        for (std::size_t i = 0; frame.hasDetail && i < m_details.size(); ++i) {
            const Grid& window = m_details[i];
            if ((frame.detailMask & (1U << i)) == 0 || !window.valid ||
                window.generation != m_overview.generation) {
                continue;
            }
            const std::vector<float> detail = window.dequantised();
            resamplePeak(window.startHz, window.binWidthHz, detail.data(), detail.size(),
                         spectrum->startHz, binWidthHz, spectrum->binsDbfs.data(), bins, true);
        }
    }

    if (const auto config = m_configs.find(m_overview.generation); config != m_configs.end()) {
        spectrum->config = config->second;
    }
    // The grid the client publishes, not the node's: a recording made here
    // must describe what it holds.
    spectrum->config.spanHz = spanHz;

    m_framesReceived.fetch_add(1, std::memory_order_relaxed);

    const std::lock_guard lock(m_sinkMutex);
    if (m_sink != nullptr) {
        m_sink->publish(spectrum);
    }
}

void RemoteDevice::linkLoop(std::stop_token stop) {
    auto backoff = 1s;
    std::uint64_t lastHeardNs = monotonicNs();
    std::uint64_t lastPingNs = monotonicNs();
    std::uint64_t rateWindowNs = monotonicNs();
    std::uint64_t rateWindowBytes = 0;

    while (!stop.stop_requested()) {
        std::shared_ptr<Connection> connection;
        {
            const std::lock_guard lock(m_mutex);
            connection = m_connection;
        }

        if (!connection) {
            {
                std::unique_lock lock(m_mutex);
                if (!m_refused.empty()) {
                    m_linkState = std::format("refused: {}", m_refused);
                    lock.unlock();
                    std::unique_lock wake(m_wakeMutex);
                    m_wake.wait_for(wake, stop, 1s, [] { return false; });
                    continue;
                }
            }
            // Reconnect, with backoff: a modem coming back after a reboot is
            // reached within seconds, a link that is gone for an hour costs a
            // connection attempt every fifteen.
            auto opened = Connection::connect(m_endpoint.host, m_endpoint.port, 5s);
            Status greeted = opened ? handshake(**opened) : Status{std::unexpected(opened.error())};
            if (!greeted) {
                {
                    const std::lock_guard lock(m_mutex);
                    m_linkState = std::format("reconnecting: {}", greeted.error().message());
                }
                std::unique_lock lock(m_wakeMutex);
                m_wake.wait_for(lock, stop, backoff, [] { return false; });
                backoff = std::min(backoff * 2, std::chrono::seconds(15));
                continue;
            }
            backoff = 1s;
            {
                const std::lock_guard lock(m_mutex);
                m_connection = std::shared_ptr<Connection>(std::move(*opened));
                m_linkState = "connected";
            }
            m_connected.store(true);
            m_overview.valid = false;
            for (Grid& detail : m_details) {
                detail.valid = false;
            }
            lastHeardNs = monotonicNs();
            rateWindowNs = lastHeardNs;
            rateWindowBytes = 0;
            logInfo("remote", "reconnected to {}", m_endpoint.host);
            pushNotice("info", std::format("reconnected to {}", m_endpoint.host));

            sendStreamPrefs();
            if (m_active.load()) {
                // Resume what was being watched. The node keeps its run across
                // a dropped link, so normally this only re-attaches; a node
                // that lost it -- rebooted with nothing kept -- gets it back.
                std::optional<Profile> lastRun;
                bool nodeRunning = false;
                {
                    const std::lock_guard lock(m_mutex);
                    lastRun = m_lastRun;
                    nodeRunning = m_nodeRunning;
                }
                if (!nodeRunning && lastRun) {
                    (void)run(*lastRun);
                } else {
                    (void)attach();
                }
            }
            continue;
        }

        auto received = connection->receive(500ms);
        const std::uint64_t now = monotonicNs();

        const std::uint64_t bytes = connection->bytesReceived();
        if (now - rateWindowNs >= 1'000'000'000ULL) {
            const double seconds = static_cast<double>(now - rateWindowNs) / 1e9;
            m_downBytesPerSec.store(static_cast<double>(bytes - rateWindowBytes) / seconds);
            rateWindowBytes = bytes;
            rateWindowNs = now;
        }

        if (now - lastPingNs >= 5'000'000'000ULL) {
            if (m_pingSentNs.load() == 0) {
                m_pingSentNs.store(now);
            }
            (void)connection->send(Message{.type = MessageType::Ping, .payload = {}});
            lastPingNs = now;
        }

        // A zoom or pan is a stream of small moves; the node hears about the
        // window once it has held still for a moment, not at every step.
        bool viewDue = false;
        {
            const std::lock_guard lock(m_mutex);
            viewDue = m_views != m_viewsSent && now - m_viewChangedNs >= 300'000'000ULL;
        }
        if (viewDue) {
            sendStreamPrefs();
        }

        bool lost = false;
        std::string why;
        if (!received) {
            lost = true;
            why = received.error().message();
        } else if (received->has_value()) {
            lastHeardNs = now;
            handle(**received);
        } else if (now - lastHeardNs > kSilenceLimitNs) {
            lost = true;
            why = "the node went silent";
        }

        if (lost && !stop.stop_requested()) {
            bool refused = false;
            {
                const std::lock_guard lock(m_mutex);
                refused = !m_refused.empty();
            }
            logInfo("remote", "link to {} lost: {}", m_endpoint.host, why);
            if (!refused) {
                pushNotice("warning",
                           std::format("link to {} lost: {}; reconnecting", m_endpoint.host, why));
            }
            m_connected.store(false);
            m_downBytesPerSec.store(0.0);
            m_pingSentNs.store(0);
            const std::lock_guard lock(m_mutex);
            m_connection.reset();
            m_linkState = std::format("reconnecting: {}", why);
        }
    }
    m_connected.store(false);
}

// ---- the driver ---------------------------------------------------------------------

namespace {

class RemoteFactory final : public ISdrDeviceFactory {
public:
    [[nodiscard]] std::string_view driver() const noexcept override { return kRemoteDriver; }
    [[nodiscard]] std::string displayName() const override { return "Sweep++ node"; }

    /// Nothing to scan for: a node is reached by its address, which the
    /// device chooser keeps under Network.
    [[nodiscard]] std::vector<SdrDeviceInfo> enumerate() const override { return {}; }

    [[nodiscard]] Result<std::unique_ptr<ISdrDevice>> open(std::string_view id) override {
        auto device = RemoteDevice::connect(id);
        if (!device) {
            return std::unexpected(device.error());
        }
        return std::unique_ptr<ISdrDevice>(std::move(*device));
    }
};

} // namespace

void registerRemoteDriver() {
    if (!SdrDeviceManager::instance().hasDriver(kRemoteDriver)) {
        SdrDeviceManager::instance().registerFactory(std::make_unique<RemoteFactory>());
    }
}

} // namespace sweeppp::remote

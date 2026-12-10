// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sweeppp/core/EventBus.hpp"
#include "sweeppp/core/Result.hpp"
#include "sweeppp/core/Telemetry.hpp"
#include "sweeppp/fft/IFftBackend.hpp"
#include "sweeppp/history/SessionRecorder.hpp"
#include "sweeppp/pipeline/FrameBus.hpp"
#include "sweeppp/pipeline/Pipeline.hpp"
#include "sweeppp/profile/Profile.hpp"
#include "sweeppp/remote/RemoteProtocol.hpp"
#include "sweeppp/sdr/ISdrDevice.hpp"
#include "sweeppp/sweep/SweepEngine.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace sweeppp::remote {

/// Where a node listens when it was not told where.
///
/// With a token, every interface: a token is given so that another machine
/// can connect, and a node that then answers only itself looks broken from
/// the desktop. Without one, loopback: a node anyone can reach and nobody has
/// to prove anything to is not something to start by leaving an option out.
/// An address that was given is used as it is.
[[nodiscard]] std::string resolveListenAddress(std::string_view given, std::string_view token);

struct ServerOptions {
    /// Loopback by default: exposing a radio is a decision, and the usual
    /// deployment puts the node on a VPN (Tailscale, WireGuard) and listens on
    /// that interface or on "0.0.0.0" behind it.
    std::string listenAddress = "127.0.0.1";
    std::uint16_t port = kDefaultPort;

    /// Required of every client when non-empty. Its holder may drive the node.
    std::string token;

    /// A second token that only ever makes a viewer: whoever presents it gets
    /// the stream and can change nothing, whatever role it asks for. Empty
    /// means there is none, and viewers use `token` like everyone else.
    std::string watchToken;

    /// Viewers served at once; each costs a sender thread and its share of the
    /// uplink. A further one is refused. 0 takes none.
    std::size_t maxViewers = 8;

    /// "hackrf", "hackrf:<serial>", "synthetic"...
    std::string deviceSpecifier = "synthetic";
    std::string fftBackend;

    /// Every run is recorded here when set, one `.sweeps` file per run and a
    /// new one every `recordRotateSeconds`, so the node keeps everything it saw
    /// whether or not anyone was watching and however bad the link was.
    std::filesystem::path recordDirectory;
    double recordRotateSeconds = 3600.0;
    /// Bins per recorded line. Wider frames are reduced onto it by peak, like
    /// everything else in a `.sweeps` file. The desktop records 2048; a node is
    /// the one copy kept at the radio, so it defaults to more.
    std::uint32_t recordBinsPerLine = 8192;
    /// Retention for an unattended node: the oldest finished recordings in
    /// `recordDirectory` are deleted while the node's files there add up to
    /// more than this (0 = no limit). The file being written is never touched.
    std::uint64_t recordKeepBytes = 0;
    /// ... and while they are older than this, in seconds (0 = no limit).
    double recordKeepSeconds = 0.0;
    /// Radio watchdog: a run that gets no samples from the radio for this long, in
    /// seconds, has stalled -- a USB hiccup, a radio wedged in firmware -- and
    /// the radio is closed, reopened and restarted. If that keeps failing,
    /// `run()` returns with `watchdogTripped()` set so the process can exit and
    /// a fresh one (systemd's restart) start clean. 0 disables it.
    double watchdogSeconds = 20.0;

    /// Where the last run configuration is kept, so a node that reboots in the
    /// field picks up the sweep it was running. Empty keeps nothing.
    std::filesystem::path stateFile;

    /// Start the run in `stateFile` (or `initialRun`) when the server starts,
    /// rather than waiting for a client to ask.
    bool autostart = false;

    /// A run given on the command line. Replaces whatever `stateFile` holds.
    std::optional<Profile> initialRun;
};

/// A headless node: the radio, the pipeline and the sweep engine, driven over
/// the remote protocol.
///
/// One controller drives it at a time. A second one that authenticates
/// takes control rather than being refused, because on a flaky link the
/// first is most often the same operator's connection that died without
/// either side noticing yet. The first becomes a viewer, so that if it is
/// another desktop it keeps watching and does not take the node back by
/// reconnecting. Alongside it any number of viewers (up to
/// `maxViewers`) receive the same spectrum, each at its own rate, resolution
/// and zoom window, and can change nothing on the node. The sweep belongs to
/// the node, not to a connection: clients disconnecting -- or never connecting
/// -- leave it running, and it keeps recording.
/// What the node is doing, in numbers: for `sweeppp-cli doctor`, which runs a
/// node for a few seconds and judges the radio, the USB link and the CPU by it.
struct NodeHealth {
    bool running = false;
    bool sweeping = false;
    std::string error;
    std::string radio;
    std::string usbLink;
    std::string fftBackend;
    double sampleRate = 0.0;
    double measuredSps = 0.0;
    double dropFraction = 0.0;
    double processedFraction = 0.0;
    double coverage = 0.0;
    std::uint64_t passes = 0;
    double sweepRateHzPerSec = 0.0;
    double predictedPassSeconds = 0.0;
    std::uint64_t samplesDelivered = 0;
    /// Samples the radio produced that never reached the host -- USB or CPU
    /// not keeping up. Unlike dropFraction, which also counts the samples a
    /// sweep throws away on purpose while the radio settles after a retune.
    double lostFraction = 0.0;
    std::uint64_t overruns = 0;
    /// From the newest completed pass (or frame, for a fixed tune).
    float clippedFraction = 0.0F;
    float peakDbfs = -200.0F;
    double peakHz = 0.0;
};

class Server {
public:
    explicit Server(ServerOptions options);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    /// Claims the radio and the port.
    [[nodiscard]] Status open();

    /// Accepts and serves clients until `interrupted` is set.
    void run(const std::atomic<bool>& interrupted);

    /// Applies a run configuration and, with `start`, starts it.
    [[nodiscard]] Status applyRun(const Profile& run, bool start);

    [[nodiscard]] bool running() const;

    [[nodiscard]] NodeHealth health() const;

    /// The watchdog gave up on recovering the radio in this process; why.
    [[nodiscard]] bool watchdogTripped() const noexcept { return !m_watchdogFatal.empty(); }
    [[nodiscard]] const std::string& watchdogReason() const noexcept { return m_watchdogFatal; }

private:
    class Session;
    class Tap;
    friend class Session;

    [[nodiscard]] Status startLocked();
    void stopLocked();
    [[nodiscard]] Status setParameterLocked(const std::string& key, const SdrValue& value);

    void beginRecordingLocked();
    void endRecordingLocked();
    void rotateRecordingIfDue();
    void pruneRecordings();

    /// One watchdog look; called from run() a few times a second.
    void watchdogTick(std::uint64_t nowNs);
    /// Closes and reopens the radio and restarts the run on it.
    [[nodiscard]] Status recoverRadio();
    void broadcastNotice(std::string_view level, std::string_view message);
    void broadcastState();

    void persistRun();

    [[nodiscard]] ::toml::table welcomeTable() const;
    [[nodiscard]] ::toml::table stateTable() const;
    [[nodiscard]] ::toml::table telemetryTable();

    void adopt(std::shared_ptr<Session> session);
    void reapSessions();
    [[nodiscard]] std::size_t viewerCount() const;
    [[nodiscard]] bool controllerConnected() const;

    ServerOptions m_options;

    FrameBus m_pipelineBus;
    FrameBus m_displayBus;
    Telemetry m_telemetry;
    EventBus m_events;

    class Forwarder final : public IFrameConsumer {
    public:
        explicit Forwarder(FrameBus& target) : m_target(target) {}
        void onFrame(const SpectrumFramePtr& frame) noexcept override { m_target.publish(frame); }
        [[nodiscard]] std::string_view consumerName() const noexcept override {
            return "remote-forwarder";
        }

    private:
        FrameBus& m_target;
    };
    Forwarder m_forwarder{m_displayBus};

    std::unique_ptr<Tap> m_tap;
    FrameBus::SubscriptionId m_tapSubscription = 0;

    IFftBackend* m_backend = nullptr;
    std::unique_ptr<ISdrDevice> m_device;
    std::unique_ptr<Pipeline> m_pipeline;
    std::unique_ptr<SweepEngine> m_engine;
    FrameBus::SubscriptionId m_pipelineSubscription = 0;

    /// Guards everything that drives the radio: the run, start and stop, and
    /// parameter writes. Control messages arrive on a session's reader thread.
    mutable std::mutex m_engineMutex;
    Profile m_run;
    bool m_running = false;
    std::string m_lastError;

    std::unique_ptr<session::SessionRecorder> m_recorder;
    FrameBus::SubscriptionId m_recorderSubscription = 0;
    std::uint64_t m_recordingStartedNs = 0;
    std::uint64_t m_lastPruneNs = 0;

    // Watchdog state; run() thread only.
    std::uint64_t m_watchdogSamples = 0;
    std::uint64_t m_watchdogLastFrameNs = 0;
    std::uint64_t m_watchdogLastRecoveryNs = 0;
    int m_watchdogStrikes = 0;
    std::string m_watchdogFatal;

    Listener m_listener;
    mutable std::mutex m_sessionsMutex;
    std::vector<std::shared_ptr<Session>> m_sessions;

    bool m_pluginsAttached = false;
};

} // namespace sweeppp::remote

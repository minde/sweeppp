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
#include <thread>
#include <vector>

namespace sweeppp::remote {

struct ServerOptions {
    /// Loopback by default: exposing a radio is a decision, and the usual
    /// deployment puts the node on a VPN (Tailscale, WireGuard) and listens on
    /// that interface or on "0.0.0.0" behind it.
    std::string listenAddress = "127.0.0.1";
    std::uint16_t port = kDefaultPort;

    /// Required of every client when non-empty.
    std::string token;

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
/// One client is served at a time. A second one that authenticates replaces
/// the first rather than being refused, because on a flaky link the first is
/// most often the same operator's connection that died without either side
/// noticing yet. The sweep belongs to the node, not to the connection:
/// a client disconnecting -- or never connecting -- leaves it running, and it
/// keeps recording.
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

    void persistRun();

    [[nodiscard]] ::toml::table welcomeTable() const;
    [[nodiscard]] ::toml::table stateTable() const;
    [[nodiscard]] ::toml::table telemetryTable();

    void adopt(std::shared_ptr<Session> session);
    void reapSessions();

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

    Listener m_listener;
    std::mutex m_sessionsMutex;
    std::vector<std::shared_ptr<Session>> m_sessions;

    bool m_pluginsAttached = false;
};

} // namespace sweeppp::remote

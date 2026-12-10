// SPDX-FileCopyrightText: 2026 Sweep++ contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sweeppp/pipeline/FrameBus.hpp"
#include "sweeppp/profile/Profile.hpp"
#include "sweeppp/remote/RemoteProtocol.hpp"
#include "sweeppp/sdr/ISdrDevice.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace sweeppp::remote {

/// The driver name a Sweep++ node is opened by: `remote`, with an id of
/// "host[:port]" or "token@host[:port]"; a `watch:` in front connects as a
/// viewer.
inline constexpr std::string_view kRemoteDriver = "remote";

/// A radio on a Sweep++ node somewhere else.
///
/// It describes the node's radio -- its range, its rates and every parameter
/// its panel would show -- so the desktop's device panel, sweep planner and
/// profiles work against it unchanged. What it does not do is produce IQ:
/// the sweep runs on the node, and finished frames arrive on the bus given to
/// `setFrameSink`. `start()` therefore refuses, and the application drives it
/// through `run`, `attach` and `stopRun` instead.
///
/// The link is kept up by a thread of its own. When it drops, the device keeps
/// reconnecting with backoff, and once back it resumes the stream -- re-running
/// the sweep only if the node lost it (a reboot without a kept run).
class RemoteDevice final : public ISdrDevice {
public:
    /// Connects and completes the handshake, so a node that is unreachable or
    /// refuses the token fails here, the way a radio that is not plugged in
    /// fails to open.
    [[nodiscard]] static Result<std::unique_ptr<RemoteDevice>> connect(std::string_view id);

    ~RemoteDevice() override;

    // ---- ISdrDevice ---------------------------------------------------------
    [[nodiscard]] const SdrDeviceInfo& info() const noexcept override { return m_info; }
    [[nodiscard]] std::span<const SdrParameter> parameters() const noexcept override;
    [[nodiscard]] Result<SdrValue> getParameter(std::string_view key) const override;
    [[nodiscard]] Status setParameter(std::string_view key, const SdrValue& value) override;
    [[nodiscard]] SampleFormat nativeFormat() const noexcept override { return m_nativeFormat; }
    [[nodiscard]] std::vector<double> supportedSampleRates() const override;
    [[nodiscard]] Status start(BlockPool& pool, const StreamConfig& config,
                               IqCallback callback) override;
    void stop() override {}
    [[nodiscard]] bool streaming() const noexcept override { return false; }
    [[nodiscard]] Status retune(double centerHz) override;
    [[nodiscard]] double retuneSettleSeconds() const noexcept override { return m_retuneSettle; }
    [[nodiscard]] std::span<const SdrRxPort> rxPorts() const noexcept override { return m_rxPorts; }
    [[nodiscard]] double deliveryGranularitySeconds(double sampleRate) const noexcept override;
    [[nodiscard]] std::vector<HealthReading> healthReadings() const override;

    // ---- the node -----------------------------------------------------------

    /// Where decoded frames are published. Null stops publishing.
    void setFrameSink(FrameBus* bus);

    /// Runs `profile` on the node and streams it here. The node keeps the
    /// plan, the analysis settings and the radio's parameters from it.
    [[nodiscard]] Status run(const Profile& profile);

    /// Streams whatever the node is already running, without changing it.
    [[nodiscard]] Status attach();

    /// Stops the node's sweep.
    void stopRun();

    /// Stops streaming here and leaves the node running -- what closing the
    /// application or switching radios does, so a field node keeps sweeping
    /// and recording when nobody is watching.
    void detach();

    /// The frequency window the operator is looking at; zero width for the
    /// whole span. The node then sends that window at up to its own
    /// resolution alongside the overview, so zooming in shows real detail
    /// rather than the overview's widened bins. Cheap to call every UI frame:
    /// the link sends it only once it has been steady for a moment.
    void setView(double fromHz, double toHz);

    /// The same for several windows at once: one per panel, when the panels
    /// show different parts of the span. Overlapping ones are joined, and so
    /// are the nearest when there are more than a node serves
    /// (kMaxDetailWindows). A node from before several windows gets the one
    /// range that covers them all.
    void setViews(std::vector<ViewWindow> views);

    /// Whether this client wants frames: set by `run` and `attach`, cleared by
    /// `stopRun`, `detach`, and a run the node could not start.
    [[nodiscard]] bool active() const noexcept { return m_active.load(); }

    /// Whether the node made this client a viewer: it receives the stream and
    /// can change nothing on the node. `run` then only attaches, `stopRun`
    /// only stops the stream here, and the radio's parameters refuse writes.
    /// Asked for with `watch:` in the id, or imposed by the node's watch token.
    [[nodiscard]] bool readOnly() const noexcept { return m_readOnly.load(); }

    /// Moves every time the node describes its state -- for a viewer, the cue
    /// that its controller may have changed the run.
    [[nodiscard]] std::uint64_t stateSerial() const noexcept { return m_stateSerial.load(); }

    /// What the node last said about itself.
    [[nodiscard]] bool nodeRunning() const;
    [[nodiscard]] std::optional<Profile> nodeProfile() const;
    [[nodiscard]] bool connected() const noexcept { return m_connected.load(); }

    /// Messages the node sent for the operator, oldest first; each returned
    /// once. `first` is "error", "warning" or "info".
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> takeNotices();

private:
    RemoteDevice() = default;

    [[nodiscard]] Status handshake(Connection& connection);
    void adoptWelcome(const ::toml::table& welcome);
    void adoptState(const ::toml::table& state);
    void handle(const Message& message);
    void handleFrame(const QuantisedFrame& frame);
    void linkLoop(std::stop_token stop);
    [[nodiscard]] Status sendControl(const ::toml::table& control);
    void sendStreamPrefs();
    void pushNotice(std::string level, std::string message);
    void rebuildParameters();

    Endpoint m_endpoint;
    std::string m_id;

    SdrDeviceInfo m_info;
    SampleFormat m_nativeFormat = SampleFormat::Cs8;
    std::vector<SdrParameter> m_serverParameters;
    std::vector<SdrParameter> m_parameters; ///< the node's, then the link's own
    std::vector<double> m_sampleRates;
    std::vector<SdrRxPort> m_rxPorts;
    double m_retuneSettle = 0.0;
    double m_deliverySamples = 0.0;
    bool m_serverCompresses = false;

    /// Guards the connection pointer, the parameter values and the node's
    /// state. Never held across a blocking socket call on the link thread.
    mutable std::mutex m_mutex;
    std::shared_ptr<Connection> m_connection;
    std::map<std::string, SdrValue, std::less<>> m_values;
    bool m_nodeRunning = false;
    bool m_nodeSweeping = true;
    std::string m_nodeError; ///< the error in the last State, to tell a new one
    std::optional<Profile> m_nodeProfile;
    std::optional<Profile> m_lastRun;
    std::string m_linkState = "connecting";
    std::string m_recording;
    ::toml::table m_telemetry;
    std::vector<std::pair<std::string, std::string>> m_notices;

    std::atomic<bool> m_connected{false};
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_readOnly{false};
    /// Another client took control and the node made this one a viewer: it
    /// reconnects as one. Only a new connection by the operator asks for
    /// control again.
    std::atomic<bool> m_displaced{false};
    /// Why the node showed this client out mid-stream (guarded by m_mutex).
    /// Non-empty stops the reconnecting.
    std::string m_refused;
    std::atomic<std::uint64_t> m_stateSerial{0};

    // Link preferences, sent to the node as a `stream` control.
    double m_maxFps = 5.0;
    std::int64_t m_maxBins = 4096;
    bool m_compress = true;
    bool m_partials = true;

    // The zoom window (guarded by m_mutex); sent once it stops moving.
    std::vector<ViewWindow> m_views;
    std::vector<ViewWindow> m_viewsSent;
    std::uint64_t m_viewChangedNs = 0;

    /// One grid as the node last described it: the overview, or the detail.
    struct Grid {
        std::vector<std::uint8_t> levels;
        double startHz = 0.0;
        double binWidthHz = 0.0;
        float origin = 0.0F;
        std::uint32_t generation = 0;
        bool valid = false;

        /// Applies a keyframe or a patch; false if a patch does not fit.
        bool apply(const QuantisedFrame& frame);
        [[nodiscard]] std::vector<float> dequantised() const;
    };

    // Decoding state; touched only by the link thread.
    std::map<std::uint32_t, AcquisitionConfig> m_configs;
    Grid m_overview;
    std::array<Grid, kMaxDetailWindows> m_details;
    std::uint64_t m_sequence = 0;

    std::mutex m_sinkMutex;
    FrameBus* m_sink = nullptr;

    // Link statistics.
    std::atomic<double> m_downBytesPerSec{0.0};
    std::atomic<double> m_roundTripMs{0.0};
    std::atomic<std::uint64_t> m_pingSentNs{0};
    std::atomic<std::uint64_t> m_framesReceived{0};

    std::mutex m_wakeMutex;
    std::condition_variable_any m_wake;
    std::jthread m_link;
};

/// Registers the `remote` driver with the device manager.
void registerRemoteDriver();

} // namespace sweeppp::remote

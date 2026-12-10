// SPDX-FileCopyrightText: 2026 Aurimas Niekis <aurimas@niekis.lt>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Options.hpp"

#include <Commands.hpp>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <print>
#include <sweeppp/backends/sdr/SyntheticDevice.hpp>
#include <sweeppp/core/Clock.hpp>
#include <sweeppp/core/CrashHandler.hpp>
#include <sweeppp/core/EventBus.hpp>
#include <sweeppp/core/Log.hpp>
#include <sweeppp/core/Paths.hpp>
#include <sweeppp/core/Telemetry.hpp>
#include <sweeppp/core/Toml.hpp>
#include <sweeppp/core/Version.hpp>
#include <sweeppp/correction/CorrectionLearner.hpp>
#include <sweeppp/correction/Corrections.hpp>
#include <sweeppp/fft/FftBackendManager.hpp>
#include <sweeppp/history/IFrameSource.hpp>
#include <sweeppp/history/SessionReader.hpp>
#include <sweeppp/history/SessionRecorder.hpp>
#include <sweeppp/history/SweepsLog.hpp>
#include <sweeppp/pipeline/AsyncFrameConsumer.hpp>
#include <sweeppp/pipeline/FrameBus.hpp>
#include <sweeppp/pipeline/Pipeline.hpp>
#include <sweeppp/plugin/PluginHost.hpp>
#include <sweeppp/profile/Profile.hpp>
#include <sweeppp/remote/RemoteDevice.hpp>
#include <sweeppp/remote/RemoteServer.hpp>
#include <sweeppp/rf/Antenna.hpp>
#include <sweeppp/rf/AntennaAssignments.hpp>
#include <sweeppp/rf/IRfPath.hpp>
#include <sweeppp/sdr/ISdrDevice.hpp>
#include <sweeppp/sweep/SweepEngine.hpp>
#include <thread>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace {

using namespace sweeppp;
using namespace sweeppp::cli;

/// The ranges the command line asked for, as a plan's segments. Through
/// addSegment, so ranges that overlap or touch become one rather than a plan
/// the engine refuses.
void addRanges(SweepPlan& plan, const Options& options) {
    plan.segments.clear();
    for (const Options::Range& range : options.ranges) {
        plan.addSegment(SweepSegment{.startHz = range.startHz, .stopHz = range.stopHz});
    }
}

/// "850 MHz to 940 MHz, 2 GHz to 2.5 GHz"
[[nodiscard]] std::string describeRanges(const SweepPlan& plan) {
    std::string out;
    for (const SweepSegment& segment : plan.segments) {
        if (!out.empty()) {
            out += ", ";
        }
        out += std::format("{} to {}", toml_util::formatFrequencyShort(segment.startHz),
                           toml_util::formatFrequencyShort(segment.stopHz));
    }
    return out;
}

std::atomic<bool> g_interrupted{false};

void handleInterrupt(int) {
    g_interrupted.store(true);
}

/// Both registrations, in the order that makes a name clash a refusal rather
/// than a silent replacement: a plugin claiming a driver name a built-in
/// already holds is listed with that as its reason.
///
/// The driver names a built-in protects are only `synthetic` and `iqfile`.
/// Every radio and every FFT backend arrives through a plugin, so this
/// ordering is also what makes `--device hackrf` and `--fft-backend fftw`
/// resolvable at all.
void registerBuiltinsAndPlugins() {
    registerBuiltinSdrDevices();
    PluginManager::instance().discover();
}

/// The log file and the crash handler, for a command that is about to run.
///
/// Both want the config directory to exist, and both are pointless without it,
/// so a tree that cannot be created is reported and the command carries on
/// with stderr alone -- refusing to sweep because the log could not be opened
/// would be the wrong trade.
void installDiagnostics() {
    const Paths& paths = Paths::instance();
    if (auto ready = paths.ensureConfigTree(); !ready) {
        std::println(stderr, "sweeppp-cli: {}", ready.error().describe());
        return;
    }
    Log::setLogFile(paths.logFile().string());
    CrashHandler::install(paths.configDir(), "sweeppp-cli");
}

/// Attaches the plugin host to a command's buses, and detaches before they go.
///
/// Both buses here are locals and the plugin host is a process-wide singleton,
/// so this is not tidiness: a frame processor still subscribed when the bus is
/// destroyed is a dangling pointer waiting for the next shutdown, and every
/// error path in these commands is an early return.
class PluginScope {
public:
    PluginScope(FrameBus& frames, EventBus& events) {
        PluginManager::instance().setFrameBus(&frames);
        PluginManager::instance().attachEvents(events);
    }

    ~PluginScope() { PluginManager::instance().shutdown(); }

    PluginScope(const PluginScope&) = delete;
    PluginScope& operator=(const PluginScope&) = delete;
};

/// Writes each published frame as a CSV row.
///
/// Attaches to the FrameBus like any other consumer, which is the point: the
/// CLI's output path is not a special case, it is the same mechanism the
/// recorder and the remote server use.
class CsvWriter final : public IFrameConsumer {
public:
    CsvWriter(std::ostream& out, bool quiet, bool completePassesOnly = false)
        : m_out(out), m_quiet(quiet), m_completePassesOnly(completePassesOnly) {}

    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        // A sweep publishes a partial grid every time a step lands, tens of
        // times a second, and each one is the entire span -- hundreds of
        // thousands of bins, mostly unchanged from the row before. Writing
        // them all is not just wasteful output: formatting happens on the
        // publishing thread, so it stalls the sweep itself. One row per
        // completed pass is both what a CSV consumer wants and what keeps the
        // writer from becoming the thing that limits the sweep rate.
        if (m_completePassesOnly && !frame->passComplete) {
            return;
        }

        try {
            if (!m_wroteHeader) {
                writeHeader(*frame);
                m_wroteHeader = true;
            }

            m_out << frame->sequence << ',' << frame->hostTimeNs << ',' << frame->sweepPass << ','
                  << frame->sweepStep << ',' << frame->startHz << ',' << frame->binWidthHz << ','
                  << frame->binCount();

            for (const float bin : frame->binsDbfs) {
                m_out << ',' << bin;
            }
            m_out << '\n';

            ++m_rows;
            if (!m_quiet && (m_rows % 100) == 0) {
                std::print(stderr, "\r{} frames", m_rows);
            }
        } catch (...) {
            // Never let an output failure stop acquisition; count and move on.
            ++m_failures;
        }
    }

    [[nodiscard]] std::string_view consumerName() const noexcept override { return "csv-writer"; }

    [[nodiscard]] std::uint64_t rows() const noexcept { return m_rows; }
    [[nodiscard]] std::uint64_t failures() const noexcept { return m_failures; }

private:
    void writeHeader(const SpectrumFrame& frame) {
        // A self-describing header, for the same reason frames are
        // self-describing: a CSV with bare numbers is uninterpretable a week
        // later.
        m_out << "# sweeppp " << versionString() << '\n'
              << "# device: " << frame.config.deviceLabel << '\n'
              << "# center_hz: " << frame.config.centerHz << '\n'
              << "# sample_rate: " << frame.config.sampleRate << '\n'
              << "# fft_size: " << frame.config.fftSize << '\n'
              << "# window: " << toString(frame.config.window) << '\n'
              << "# rbw_hz: " << frame.config.rbwHz << '\n'
              << "# enbw_bins: " << frame.config.windowEnbw << '\n'
              << "sequence,host_time_ns,sweep_pass,sweep_step,start_hz,bin_width_hz,bin_count,"
                 "bins_dbfs...\n";
    }

    std::ostream& m_out;
    bool m_quiet;
    bool m_completePassesOnly = false;
    bool m_wroteHeader = false;
    std::uint64_t m_rows = 0;
    std::uint64_t m_failures = 0;
};

/// Deliberately slow consumer used by the forward-compatibility proof (§3.7,
/// verification item 8): it must drop its own frames while the CSV writer
/// stays at full rate and acquisition is untouched.
///
/// Built on AsyncFrameConsumer rather than by sleeping inside onFrame, because
/// sleeping inline would prove the wrong thing. A consumer that blocks the
/// publishing worker is not a slow consumer, it is a broken one -- it would
/// back up the block queue and turn into dropped samples, which is precisely
/// the coupling the design forbids. A realistic slow recorder buffers a little
/// and drops when it cannot keep up, and that is what this models.
class SlowConsumer final : public AsyncFrameConsumer {
public:
    explicit SlowConsumer(std::chrono::milliseconds delay)
        : AsyncFrameConsumer("slow-test", 8), m_delay(delay) {
        startWorker();
    }

    ~SlowConsumer() override { shutdown(); }

protected:
    void processFrame(const SpectrumFramePtr&) override { std::this_thread::sleep_for(m_delay); }

private:
    std::chrono::milliseconds m_delay;
};

/// Tracks how much of the swept span a stitched frame actually measured.
///
/// The number that matters for a sweep, and the one a bin count cannot give
/// you: a grid with holes has the same total as a solid one covering less
/// ground, so runs of unmeasured bins are counted separately. Evenly spaced
/// runs mean steps are being missed on a fixed stride rather than at random.
class CoverageProbe final : public IFrameConsumer {
public:
    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        if (!frame || frame->binCount() == 0) {
            return;
        }

        std::size_t measuredBins = 0;
        std::size_t gapRuns = 0;
        bool inGap = false;
        for (const float value : frame->binsDbfs) {
            // The engine writes an unmistakably impossible level into bins no
            // step has reached, precisely so "never looked" stays
            // distinguishable from "looked, and it was quiet".
            const bool seen = measured(value);
            measuredBins += seen ? 1U : 0U;
            if (!seen && !inGap) {
                ++gapRuns;
            }
            inGap = !seen;
        }

        const std::lock_guard lock(m_mutex);
        m_bins = frame->binCount();
        m_measured = measuredBins;
        m_gapRuns = gapRuns;
        ++m_frames;
    }

    [[nodiscard]] std::string_view consumerName() const noexcept override { return "coverage"; }

    struct Snapshot {
        std::size_t bins = 0;
        std::size_t measured = 0;
        std::size_t gapRuns = 0;
        std::uint64_t frames = 0;
    };

    [[nodiscard]] Snapshot snapshot() const {
        const std::lock_guard lock(m_mutex);
        return {m_bins, m_measured, m_gapRuns, m_frames};
    }

private:
    mutable std::mutex m_mutex;
    std::size_t m_bins = 0;
    std::size_t m_measured = 0;
    std::size_t m_gapRuns = 0;
    std::uint64_t m_frames = 0;
};

/// The named radio's RF inputs, and what the antenna store says is on each.
void printRxPorts(const std::string& specifier) {
    auto device = SdrDeviceManager::instance().openSpecifier(specifier);
    if (!device) {
        std::println("\nRF inputs\n  ({})", device.error().describe());
        return;
    }

    const std::span<const SdrRxPort> ports = (*device)->rxPorts();
    std::println("\nRF inputs");
    if (ports.empty()) {
        std::println("  (one, unnamed -- this radio has a single connector)");
    }

    std::vector<std::string> problems;
    const AntennaLibrary antennas =
        AntennaLibrary::discover(Paths::instance().searchPath("antennas"), &problems);
    const AntennaAssignments assignments =
        AntennaAssignments::load(Paths::instance().antennasDir() / "assignments.toml");
    const std::string key = AntennaAssignments::deviceKey((*device)->info());

    const std::string_view selected = (*device)->selectedRxPort();
    for (const SdrRxPort& port : ports) {
        std::println("  [{}] {:<6} {:<14} {}{}", port.id == selected ? 'x' : ' ', port.id,
                     port.label, port.connector, port.biasTee ? " | bias-T available" : "");

        const std::string_view antennaId = assignments.antennaFor(key, port.id);
        const Antenna* antenna = antennaId.empty() ? nullptr : antennas.find(antennaId);
        if (antenna != nullptr) {
            std::println("      {} -- {}, {:+.1f} dBi{}", antenna->name, antenna->describeRange(),
                         antenna->gainDbi,
                         antenna->needsBiasT ? (port.biasTee ? " | needs bias-T"
                                                             : " | NEEDS BIAS-T, THIS PORT "
                                                               "CANNOT SUPPLY IT")
                                             : "");
        } else if (!antennaId.empty()) {
            std::println("      antenna '{}' is missing from the library", antennaId);
        } else {
            std::println("      nothing assigned");
        }
    }
}

int runInfo(const Options& options) {
    registerBuiltinsAndPlugins();

    std::println("sweeppp-cli {}\n", buildString());

    std::println("FFT backends");
    for (const FftBackendInfo& backend : FftBackendManager::instance().enumerate()) {
        if (backend.available) {
            std::println("  [x] {:<22} {}", backend.name, backend.displayName);
            std::println("      {} | sizes {}..{} | batch {} | thread-safe execute {}",
                         toString(backend.capabilities.type), backend.capabilities.minSize,
                         backend.capabilities.maxSize,
                         backend.capabilities.supportsBatch ? "yes" : "no",
                         backend.capabilities.threadSafeExecute ? "yes" : "no");
        } else {
            // Unavailable backends are listed *with the reason*. A backend
            // that silently vanishes teaches the operator nothing.
            std::println("  [ ] {:<22} {} -- {}", backend.name, backend.displayName,
                         backend.unavailableReason);
        }
    }

    std::println("\nSDR devices");
    const std::vector<SdrDeviceInfo> devices = SdrDeviceManager::instance().enumerateAll();
    if (devices.empty()) {
        std::println("  (none detected)");
    }
    for (const SdrDeviceInfo& device : devices) {
        std::println("  {}:{}  {}", device.driver, device.id, device.label);
        std::println("      {} .. {} | {} .. {} S/s{}",
                     toml_util::formatFrequencyShort(device.minFrequencyHz),
                     toml_util::formatFrequencyShort(device.maxFrequencyHz),
                     toml_util::formatFrequencyShort(device.minSampleRate),
                     toml_util::formatFrequencyShort(device.maxSampleRate),
                     device.linkDescription.empty() ? std::string{}
                                                    : std::format(" | {}", device.linkDescription));
    }

    // The RF path in front of the tuner, but only for a radio the operator
    // named. A headless node is exactly where "which antenna is on RX2" is
    // hardest to check by looking, and it needs an open handle -- so opening
    // one nobody asked about would claim hardware to answer a question that
    // was never posed.
    if (options.deviceGiven) {
        printRxPorts(options.device);
    }

    std::println("\nDrivers: {}", [] {
        std::string joined;
        for (const std::string& driver : SdrDeviceManager::instance().drivers()) {
            joined += (joined.empty() ? "" : ", ") + driver;
        }
        return joined;
    }());

    // Plugins, in the same available/unavailable-with-reason shape as the FFT
    // backends above. This is also what makes discovery testable without the
    // GUI: the loader has no ImGui in it, so `info` exercises the whole path.
    std::println("\nPlugins");
    const std::vector<PluginInfo> plugins = PluginManager::instance().enumerate();
    if (plugins.empty()) {
        std::println("  (none found)");
    }
    for (const PluginInfo& plugin : plugins) {
        if (!plugin.loaded) {
            std::println("  [!] {:<28} {} -- {}", plugin.path.filename().string(),
                         plugin.id.empty() ? std::string("<unreadable>") : plugin.id,
                         plugin.failureReason);
            continue;
        }

        std::println("  [{}] {:<28} {} {}", plugin.active ? 'x' : ' ', plugin.id, plugin.name,
                     displayVersion(plugin.version));
        if (!plugin.failureReason.empty()) {
            std::println("      {}", plugin.failureReason);
        }
        if (!plugin.description.empty()) {
            std::println("      {}", plugin.description);
        }
        for (const PluginFacetInfo& facet : plugin.facets) {
            std::println("      {} {:<20} {}{}", facet.active ? '+' : '-', toString(facet.kind),
                         facet.id,
                         facet.failureReason.empty() ? std::string{}
                                                     : std::format(" -- {}", facet.failureReason));
        }
        std::println("      {}", plugin.path.string());
    }

    if (const std::vector<std::string> datasets = PluginManager::instance().providedDatasets();
        !datasets.empty()) {
        std::println("\nProvided datasets");
        for (const std::string& dataset : datasets) {
            std::println("  {}", dataset);
        }
    }

    std::println("\nPlugin search path");
    for (const PluginSearchEntry& entry : pluginSearchPath()) {
        std::error_code ec;
        const bool present = std::filesystem::is_directory(entry.directory, ec);
        // Saying which directories are prefix-only is the difference between
        // "my plugin is not being found" and "my plugin is not called
        // sweeppp-plugin-*".
        std::println("  {}{}{}", entry.directory.string(),
                     entry.requiresPrefix ? "  (" SWEEPPP_PLUGIN_FILE_PREFIX "* only)" : "",
                     present ? "" : "  (missing)");
    }

    return 0;
}

/// `live` is the last snapshot taken while streaming -- rates, throttle state
/// and worker utilisation are only meaningful there. `final` is taken after the
/// pipeline has stopped and drained, which is the only point at which the
/// sample accounting can balance.
void printStatsSummary(const TelemetrySnapshot& live, const TelemetrySnapshot& settled,
                       const FrameBus& bus, double wallSeconds) {
    const TelemetrySnapshot& snapshot = live;

    // Averages over the whole run, not the live EWMA. The EWMA is right for a
    // moving readout but wrong for a summary: it decays toward zero the moment
    // the stream stops, so a run that sustained its rate perfectly would still
    // report a rate error.
    const double averageSps =
        wallSeconds > 0.0 ? static_cast<double>(settled.stream.samplesDelivered) / wallSeconds
                          : 0.0;

    std::println("\n--- stream ---");
    std::println("  configured            {}",
                 toml_util::formatFrequencyShort(snapshot.stream.configuredSps));
    std::println("  measured (mean)       {}", toml_util::formatFrequencyShort(averageSps));
    std::println("  input rate            {}",
                 toml_util::formatByteRate(snapshot.stream.bytesPerSecIn));
    if (snapshot.stream.linkCapacityBytesPerSec > 0.0) {
        std::println("  link utilisation      {:.1f}% of {}",
                     snapshot.stream.linkUtilisation * 100.0,
                     toml_util::formatByteRate(snapshot.stream.linkCapacityBytesPerSec));
    }
    std::println("  samples delivered     {}", snapshot.stream.samplesDelivered);
    std::println("  samples dropped       {} ({:.3f}%)",
                 snapshot.stream.samplesDropped + snapshot.stream.samplesLostAtSource,
                 snapshot.stream.dropFraction * 100.0);
    std::println("    discarded           {}", snapshot.stream.samplesDropped);
    std::println("    never taken         {}", snapshot.stream.samplesLostAtSource);
    std::println("  device overruns       {}", snapshot.stream.deviceOverruns);
    std::println("  ring-full events      {}", snapshot.stream.ringFullEvents);
    std::println("  pool-exhausted events {}", snapshot.stream.poolExhaustedEvents);
    std::println("  sequence gaps         {}", snapshot.stream.sequenceGaps);

    std::println("\n--- processing ---");
    std::println("  FFTs computed         {} ({:.0f}/s)", snapshot.process.fftsComputed,
                 snapshot.process.fftsPerSec);
    std::println("  FFTs skipped          {}", snapshot.process.fftsSkipped);
    std::println("  samples processed     {:.2f}% of delivered",
                 snapshot.process.processedFraction * 100.0);
    std::println("  FFT latency           p50 {:.1f} us | p99 {:.1f} us | max {:.1f} us",
                 snapshot.process.fftLatencyP50Us, snapshot.process.fftLatencyP99Us,
                 snapshot.process.fftLatencyMaxUs);
    std::println("  workers               {} ({:.0f}% busy)", snapshot.process.workerCount,
                 snapshot.process.workerUtilisation * 100.0);
    std::println("  throttle              {}", toString(snapshot.process.throttleReason));
    std::println("  frames published      {} ({:.1f}/s)", bus.framesPublished(),
                 snapshot.process.framesPerSec);

    std::println("\n--- consumers ---");
    for (const ConsumerSnapshot& consumer : bus.consumerStats()) {
        std::println("  {:<14} delivered {:<8} dropped {:<8} ({:.2f}%)  max callback {} us",
                     consumer.name, consumer.framesDelivered, consumer.framesDropped,
                     consumer.dropFraction * 100.0, consumer.maxCallbackUs);
    }

    std::println("\n--- process ---");
    std::println("  wall time             {}", formatDuration(wallSeconds));
    std::println("  cpu                   {:.0f}% of one core", snapshot.render.cpuPercent);

    // The acceptance criterion for the high-throughput requirement: everything
    // the device produced is either processed or accounted as dropped, with no
    // third category. A mismatch here means a leak in the accounting, which
    // would make every other number untrustworthy.
    // From the settled snapshot: taken after the pipeline drained, so nothing
    // is still in flight and the tally can actually balance.
    std::println("\n--- accounting ---");
    std::println("  delivered             {}", settled.stream.samplesDelivered);
    std::println("  processed             {}", settled.process.samplesProcessedTotal);
    std::println("  dropped               {}", settled.stream.samplesDropped);
    // Excluded from the identity below on purpose: these never reached us, so
    // they were never delivered and cannot appear on both sides.
    std::println("  never taken           {}", settled.stream.samplesLostAtSource);

    const std::uint64_t accounted =
        settled.process.samplesProcessedTotal + settled.stream.samplesDropped;
    const std::int64_t discrepancy = static_cast<std::int64_t>(accounted) -
                                     static_cast<std::int64_t>(settled.stream.samplesDelivered);
    std::println("  processed + dropped   {} (delivered {:+})", accounted, discrepancy);
    std::println("  reconciles            {}", discrepancy == 0 ? "yes" : "NO -- accounting leak");

    const double rateError =
        snapshot.stream.configuredSps > 0.0
            ? std::abs(averageSps - snapshot.stream.configuredSps) / snapshot.stream.configuredSps
            : 0.0;
    std::println("  rate error            {:.2f}%", rateError * 100.0);
}

/// Opens the radio the options name, selects its port and applies every
/// parameter they carry. Null after printing why, so a caller returns 1.
///
/// Shared by `sweep` and `calibrate`: a calibration is only applied while the
/// radio is set the way it was learned, so the two must set it the same way.
std::unique_ptr<ISdrDevice> openConfiguredDevice(const Options& options) {
    auto device = SdrDeviceManager::instance().openSpecifier(options.device);
    if (!device) {
        std::println(stderr, "sweeppp-cli: {}", device.error().describe());
        return nullptr;
    }

    // The port before anything else: gain and bandwidth are per-connector on
    // hardware that has several, so a parameter applied first would be applied
    // to the one being left.
    if (!options.rxPort.empty()) {
        if (auto selected = (*device)->selectRxPort(options.rxPort); !selected) {
            std::println(stderr, "sweeppp-cli: {}", selected.error().describe());
            return nullptr;
        }
    }

    // Applied through the generic parameter model, so the CLI needs no
    // per-device knowledge -- exactly the property that lets the UI generate
    // its panel from parameters() alone.
    const auto applyParameter = [&device](const std::string& key, const std::string& text) {
        const auto parameters = (*device)->parameters();
        const auto match = std::ranges::find_if(
            parameters, [&key](const SdrParameter& p) { return p.key == key; });
        if (match == parameters.end()) {
            std::println(stderr, "sweeppp-cli: device has no parameter '{}'", key);
            return false;
        }
        auto value = parseSdrValue(text, match->type);
        if (!value) {
            std::println(stderr, "sweeppp-cli: {}", value.error().describe());
            return false;
        }
        if (auto applied = (*device)->setParameter(key, *value); !applied) {
            std::println(stderr, "sweeppp-cli: {}", applied.error().describe());
            return false;
        }
        return true;
    };

    if (!applyParameter("sample_rate", std::format("{}", options.sampleRate)) ||
        !applyParameter("center_hz", std::format("{}", options.centerHz))) {
        return nullptr;
    }
    for (const auto& [key, value] : options.deviceParameters) {
        if (!applyParameter(key, value)) {
            return nullptr;
        }
    }

    return std::move(*device);
}

/// The calibration file a run reads or writes: the one named, or the radio's.
std::filesystem::path calibrationPathFor(const Options& options, const ISdrDevice& device) {
    return options.calibrationPath.empty() ? CorrectionSet::pathFor(device.info())
                                           : std::filesystem::path(options.calibrationPath);
}

int runSweep(const Options& options) {
    registerBuiltinsAndPlugins();

    Log::setLevel(options.verbose ? LogLevel::Debug
                  : options.quiet ? LogLevel::Warn
                                  : LogLevel::Info);

    // Buses and the plugin scope before the radio, because destruction runs in
    // reverse: a device a plugin driver handed out carries a vtable in that
    // plugin's image, so the scope withdrawing it must outlive the device.
    // Plugins see the same frames and the same events the GUI does. Without
    // this a frame-processor facet would be listed as having no bus to attach
    // to, which is true of `info` and would be a lie here.
    FrameBus frameBus;
    Telemetry telemetry;
    EventBus eventBus;
    installLoggingSubscribers(eventBus);
    const PluginScope pluginScope{frameBus, eventBus};

    auto backend = FftBackendManager::instance().acquireOrDefault(options.fftBackend);
    if (!backend) {
        std::println(stderr, "sweeppp-cli: {}", backend.error().describe());
        return 1;
    }

    auto device = openConfiguredDevice(options);
    if (!device) {
        return 1;
    }

    auto window = windowTypeFromString(options.window);
    if (!window) {
        std::println(stderr, "sweeppp-cli: {}", window.error().describe());
        return 1;
    }

    // --start with --stop means sweep; anything else is a fixed tune.
    const bool sweeping = !options.ranges.empty();

    std::uint32_t fftSize = options.fftSize;
    if (!sweeping && options.rbwHz > 0.0) {
        // FFT size from the requested RBW, snapped to what the backend
        // accepts. The planner does the same thing; doing it here keeps
        // --rbw meaningful for a fixed-tune run too.
        const auto desired = static_cast<std::size_t>(options.sampleRate / options.rbwHz);
        fftSize = static_cast<std::uint32_t>((*backend)->snapSize(desired));
    }

    // Sweeping puts the engine between two buses: the pipeline publishes
    // per-step frames onto its own bus, the engine stitches them into the
    // global grid, and everything downstream sees only the stitched result --
    // the same topology the GUI uses, so this exercises the real path rather
    // than a headless imitation of it.
    FrameBus pipelineBus;
    std::unique_ptr<SweepEngine> sweepEngine;

    if (sweeping) {
        SweepPlan plan;
        plan.name = "cli";
        addRanges(plan, options);
        plan.applyMode(SweepMode::Fast);
        plan.sampleRate = options.sampleRate;
        plan.window = *window;
        plan.windowBeta = 8.6;
        if (options.rbwHz > 0.0) {
            plan.rbwHz = options.rbwHz;
        }
        if (options.averageCount > 1) {
            plan.averageCount = options.averageCount;
        }

        // Routing is off unless the plan asks for it, and a headless node
        // reads the same library and the same assignments the desktop wrote:
        // "which antenna is on RX2" must not be a different answer depending
        // on which binary is asking.
        plan.antennaRouting = options.antennaRouting;

        AntennaLibrary antennas;
        AntennaAssignments assignments;
        std::vector<OpenRfPath> switchers;
        std::vector<std::unique_ptr<IRfPath>> ownedSwitchers;
        if (plan.antennaRouting) {
            antennas = AntennaLibrary::discover(Paths::instance().searchPath("antennas"));
            assignments =
                AntennaAssignments::load(Paths::instance().antennasDir() / "assignments.toml");

            for (const AntennaAssignment& entry : assignments.entries()) {
                if (entry.switcher.empty() || entry.device.empty()) {
                    continue;
                }
                if (std::ranges::any_of(switchers, [&entry](const OpenRfPath& open) {
                        return open.key == entry.switcher;
                    })) {
                    continue;
                }
                auto opened = RfPathManager::instance().openSpecifier(entry.switcher);
                if (!opened) {
                    std::println(stderr,
                                 "sweeppp-cli: switcher '{}' is assigned but not "
                                 "connected: {}",
                                 entry.switcher, opened.error().describe());
                    continue;
                }
                switchers.push_back(OpenRfPath{.key = entry.switcher, .path = opened->get()});
                ownedSwitchers.push_back(std::move(*opened));
            }
        }

        sweepEngine = std::make_unique<SweepEngine>(frameBus, telemetry, eventBus);
        if (auto configured =
                sweepEngine->configure(plan, **backend, *device, antennas, assignments, switchers);
            !configured) {
            std::println(stderr, "sweeppp-cli: {}", configured.error().describe());
            return 1;
        }
        fftSize = sweepEngine->schedule().fftSize;
        pipelineBus.subscribe(sweepEngine.get());
    }

    PipelineConfig pipelineConfig{
        .fftSize = fftSize,
        .window = *window,
        .windowBeta = 8.6,
        .overlap = options.overlap,
        .workerCount = options.workerCount,
        .throttleMode = options.throttle == "every-nth"     ? ThrottleMode::EveryNth
                        : options.throttle == "all-samples" ? ThrottleMode::AllSamples
                                                            : ThrottleMode::Auto,
        .everyNth = options.everyNth,
        .averageCount = options.averageCount,
        .planQuality = FftPlanQuality::Balanced,
        // Headless: no display to keep up with, so publish only what the
        // output can absorb. Frames the CSV never writes are pure cost.
        //
        // Uncapped when sweeping: here the frames are per-step measurements,
        // not display updates, and dropping them loses spectrum outright. The
        // engine caps its own stitched output instead.
        .targetFrameRate = sweeping ? 0.0 : 30.0,
        .dbfsToDbmOffset = 0.0,
    };

    Pipeline pipeline(sweeping ? pipelineBus : frameBus, telemetry, eventBus);
    if (auto configured = pipeline.configure(**backend, pipelineConfig); !configured) {
        std::println(stderr, "sweeppp-cli: {}", configured.error().describe());
        return 1;
    }

    pipeline.setTuning(options.centerHz, options.sampleRate, options.sampleRate);

    pipeline.setCorrectionSettings(CorrectionSettings{.dcRemoval = options.dcRemoval,
                                                      .flatten = options.flatten,
                                                      .spurMask = options.spurMask,
                                                      .autoSpurs = false});
    if (options.flatten || options.spurMask) {
        const std::filesystem::path path = calibrationPathFor(options, *device);
        auto loaded = CorrectionSet::load(path);
        if (!loaded) {
            std::println(stderr, "sweeppp-cli: {}", loaded.error().describe());
            return 1;
        }
        auto corrections = std::make_shared<CorrectionSet>(std::move(*loaded));

        // The floor is only what it was measured at; a differing setting
        // leaves it out and says so once. The spurs stay: a reference
        // harmonic does not move with the gain.
        if (options.flatten && !corrections->floor.empty()) {
            const std::string stale = corrections->context.firstDifference(
                calibrationContextFor(*device, options.dcRemoval));
            if (!stale.empty()) {
                std::println(stderr,
                             "sweeppp-cli: the learned floor is not applied: '{}' differs from "
                             "when it was learned",
                             stale);
                corrections->floor = {};
            }
        }
        pipeline.setCorrections(std::move(corrections));
    }

    std::ofstream fileStream;
    std::ostream* out = &std::cout;
    if (!options.outputPath.empty() && options.outputPath != "-") {
        fileStream.open(options.outputPath, std::ios::trunc);
        if (!fileStream) {
            std::println(stderr, "sweeppp-cli: could not open {}", options.outputPath);
            return 1;
        }
        out = &fileStream;
    }

    CsvWriter csv(*out, options.quiet || options.outputPath == "-", sweeping);
    const FrameBus::SubscriptionId csvId = frameBus.subscribe(&csv);

    // The forward-compatibility proof: a deliberately slow second consumer.
    // It must fall behind while the CSV writer keeps up and acquisition is
    // untouched. Only attached when --stats asked for the full picture.
    CoverageProbe coverage;
    if (sweeping) {
        frameBus.subscribe(&coverage);
    }

    std::unique_ptr<SlowConsumer> slow;
    if (options.stats) {
        // Slower than the frame interval on purpose, so it is guaranteed to
        // fall behind and the isolation is actually demonstrated rather than
        // merely asserted.
        slow = std::make_unique<SlowConsumer>(std::chrono::milliseconds(100));
        frameBus.subscribe(slow.get());
    }

    // A block carries one centre frequency, so when sweeping it must fit
    // inside a single step -- a 262144-frame block spans several milliseconds,
    // far longer than a step dwells, and every sample in it would be
    // attributed to whichever frequency happened to be set as it filled.
    // Fixed tune has no such constraint and prefers large blocks.
    const StreamConfig streamConfig{
        .framesPerBlock =
            sweeping ? std::clamp<std::size_t>(static_cast<std::size_t>(fftSize) *
                                                   std::max(sweepEngine->plan().averageCount, 1U),
                                               2048, 262'144)
                     : 262'144,
        .blockCount = 64,
        .format = device->nativeFormat(),
    };

    std::signal(SIGINT, handleInterrupt);

    const std::uint64_t startedNs = monotonicNs();
    if (auto started = pipeline.start(*device, streamConfig); !started) {
        std::println(stderr, "sweeppp-cli: {}", started.error().describe());
        return 1;
    }

    if (sweeping) {
        if (auto started = sweepEngine->start(*device, pipeline); !started) {
            pipeline.stop();
            std::println(stderr, "sweeppp-cli: {}", started.error().describe());
            return 1;
        }
        if (!options.quiet) {
            const SweepSchedule& schedule = sweepEngine->schedule();
            std::println(
                stderr,
                "sweeping {} in {} steps of {} S/s, {} point {} window "
                "({} RBW), ~{} per pass ({} MHz/s, {:.0f}% retune), for {}",
                describeRanges(sweepEngine->plan()), schedule.steps.size(),
                toml_util::formatFrequencyShort(sweepEngine->plan().sampleRate), schedule.fftSize,
                toString(*window), toml_util::formatFrequencyShort(schedule.actualRbwHz),
                formatDuration(schedule.estimatedPassSeconds),
                schedule.estimatedSweepRateHzPerSec / 1e6, schedule.retuneOverheadFraction * 100.0,
                formatDuration(options.durationSeconds));
        }
    } else if (!options.quiet) {
        std::println(stderr, "sweeping {} at {} S/s, {} point {} window ({} RBW) for {}",
                     device->info().label, toml_util::formatFrequencyShort(options.sampleRate),
                     fftSize, toString(*window),
                     toml_util::formatFrequencyShort(options.sampleRate * 1.5 /
                                                     static_cast<double>(fftSize)),
                     formatDuration(options.durationSeconds));
    }

    // The snapshot taken inside the loop is the one that describes the run.
    // Sampling again here would divide by a near-zero interval and report
    // every rate as zero, and sampling after stop() would report a stopped
    // throttle state for a run that was fully busy a moment earlier.
    TelemetrySnapshot live;
    while (!g_interrupted.load() &&
           nsToSeconds(monotonicNs() - startedNs) < options.durationSeconds) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        live = telemetry.sample();
    }

    const double wallSeconds = nsToSeconds(monotonicNs() - startedNs);

    // The engine first: it drives the device's tuning, so leaving it running
    // while the pipeline shuts down would retune a stopped stream.
    if (sweepEngine) {
        sweepEngine->stop();
    }
    pipeline.stop();

    // Only now can the accounting balance: every block has been either
    // processed or counted as dropped by stop().
    const TelemetrySnapshot settled = telemetry.sample();

    frameBus.unsubscribe(csvId);
    out->flush();

    if (!options.quiet) {
        std::println(stderr, "\n{} frames written", csv.rows());
    }

    if (sweeping && !options.quiet) {
        const CoverageProbe::Snapshot covered = coverage.snapshot();
        const double percent = covered.bins > 0 ? 100.0 * static_cast<double>(covered.measured) /
                                                      static_cast<double>(covered.bins)
                                                : 0.0;
        std::println(stderr, "\n--- sweep coverage ---");
        std::println(stderr, "  passes                {}", sweepEngine->passCount() - 1);
        std::println(stderr, "  measured sweep rate   {:.1f} MHz/s",
                     sweepEngine->measuredSweepRateHzPerSec() / 1e6);
        std::println(stderr, "  grid bins             {}", covered.bins);
        std::println(stderr, "  measured              {} ({:.1f}%)", covered.measured, percent);
        std::println(stderr, "  unmeasured runs       {}", covered.gapRuns);
        std::println(stderr, "  last pass measured    {:.1f}% of the span",
                     sweepEngine->lastPassCoverage() * 100.0);

        const SweepEngine::FrameAccounting frames = sweepEngine->frameAccounting();
        const std::uint64_t total =
            frames.stitched + frames.unsettled + frames.unattributed + frames.tooShort;
        const auto share = [total](std::uint64_t part) {
            return total > 0 ? 100.0 * static_cast<double>(part) / static_cast<double>(total) : 0.0;
        };
        std::println(stderr, "  step frames stitched  {} ({:.1f}%)", frames.stitched,
                     share(frames.stitched));
        std::println(stderr, "    discarded unsettled {} ({:.1f}%)", frames.unsettled,
                     share(frames.unsettled));
        std::println(stderr, "    unattributable      {} ({:.1f}%)", frames.unattributed,
                     share(frames.unattributed));
        std::println(stderr, "    too few bins        {} ({:.1f}%)", frames.tooShort,
                     share(frames.tooShort));
    }

    if (options.stats) {
        printStatsSummary(live, settled, frameBus, wallSeconds);
        if (slow) {
            // The forward-compatibility proof: a consumer far too slow to keep
            // up drops its own frames and nothing else suffers.
            std::println("\n--- isolation proof (§3.7) ---");
            std::println("  a consumer 100 ms/frame slower than the stream:");
            std::println("    processed           {}", slow->processedFrames());
            std::println("    dropped (its own)   {}", slow->droppedFrames());
            std::println("    CSV writer rows     {}", csv.rows());
            std::println("    samples dropped     {}", settled.stream.samplesDropped);
            std::println("  -> the slow consumer degrades alone; acquisition and the fast "
                         "consumer are unaffected.");
        }
    }

    return csv.failures() == 0 ? 0 : 1;
}

/// Feeds the learner at a fixed tune, and while sweeping feeds a learner of
/// the stitched grid with each pass completed wholly through the LO-offset
/// set.
class CalibrationConsumer final : public IFrameConsumer {
public:
    CalibrationConsumer(CorrectionLearner& learner, std::mutex& mutex, bool sweeping)
        : m_learner(learner), m_mutex(mutex), m_sweeping(sweeping) {}

    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        const std::lock_guard lock(m_mutex);
        if (!m_sweeping) {
            m_learner.addFrame(frame->binsDbfs, frame->config.centerHz);
        } else if (frame->passComplete && frame->sweepPass > m_acceptAfterPass) {
            if (m_grid.binCount() != frame->binCount()) {
                m_grid.begin(frame->binCount(),
                             frame->binWidthHz * static_cast<double>(frame->binCount()), false);
            }
            m_grid.addFrame(frame->binsDbfs, frame->centerHz());
        }
    }

    [[nodiscard]] std::string_view consumerName() const noexcept override { return "calibration"; }

    /// Only a pass begun after this one counts.
    void acceptAfterPass(std::uint64_t pass) {
        const std::lock_guard lock(m_mutex);
        m_acceptAfterPass = pass;
        m_grid = {};
    }

    [[nodiscard]] std::size_t passesSeen() const {
        const std::lock_guard lock(m_mutex);
        return m_grid.frameCount();
    }

    [[nodiscard]] CorrectionLearner grid() const {
        const std::lock_guard lock(m_mutex);
        return m_grid;
    }

private:
    CorrectionLearner& m_learner;
    std::mutex& m_mutex;
    bool m_sweeping;
    std::uint64_t m_acceptAfterPass = 0;
    CorrectionLearner m_grid;
};

/// Sleeps in short steps until `done` or the operator interrupts.
[[nodiscard]] bool waitUntil(const std::function<bool()>& done) {
    while (!g_interrupted.load()) {
        if (done()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

/// The learn the GUI's button runs, headless: the same source and analysis
/// setup as `sweep`, the engine's step observer while sweeping and the bus
/// at a fixed tune, and the result written where `sweep --flatten` reads it.
int runCalibrate(const Options& options) {
    registerBuiltinsAndPlugins();

    Log::setLevel(options.verbose ? LogLevel::Debug
                  : options.quiet ? LogLevel::Warn
                                  : LogLevel::Info);

    FrameBus frameBus;
    Telemetry telemetry;
    EventBus eventBus;
    installLoggingSubscribers(eventBus);
    const PluginScope pluginScope{frameBus, eventBus};

    auto backend = FftBackendManager::instance().acquireOrDefault(options.fftBackend);
    if (!backend) {
        std::println(stderr, "sweeppp-cli: {}", backend.error().describe());
        return 1;
    }

    auto device = openConfiguredDevice(options);
    if (!device) {
        return 1;
    }

    auto window = windowTypeFromString(options.window);
    if (!window) {
        std::println(stderr, "sweeppp-cli: {}", window.error().describe());
        return 1;
    }

    const bool sweeping = !options.ranges.empty();

    std::uint32_t fftSize = options.fftSize;
    if (!sweeping && options.rbwHz > 0.0) {
        const auto desired = static_cast<std::size_t>(options.sampleRate / options.rbwHz);
        fftSize = static_cast<std::uint32_t>((*backend)->snapSize(desired));
    }

    CorrectionLearner learner;
    std::mutex learnerMutex;

    FrameBus pipelineBus;
    std::unique_ptr<SweepEngine> sweepEngine;
    double sampleRate = options.sampleRate;

    if (sweeping) {
        SweepPlan plan;
        plan.name = "calibrate";
        addRanges(plan, options);
        plan.applyMode(SweepMode::Fast);
        plan.sampleRate = options.sampleRate;
        plan.window = *window;
        plan.windowBeta = 8.6;
        if (options.rbwHz > 0.0) {
            plan.rbwHz = options.rbwHz;
        }
        if (options.averageCount > 1) {
            plan.averageCount = options.averageCount;
        }

        sweepEngine = std::make_unique<SweepEngine>(frameBus, telemetry, eventBus);
        if (auto configured = sweepEngine->configure(plan, **backend, *device); !configured) {
            std::println(stderr, "sweeppp-cli: {}", configured.error().describe());
            return 1;
        }
        fftSize = sweepEngine->schedule().fftSize;
        sampleRate = sweepEngine->plan().sampleRate;
        pipelineBus.subscribe(sweepEngine.get());

        sweepEngine->setStepObserver([&](const SpectrumFrame& frame, const SweepStep&) {
            const std::lock_guard lock(learnerMutex);
            learner.addFrame(frame.binsDbfs, frame.config.centerHz);
        });
    }

    learner.begin(fftSize, sampleRate, sweeping);

    CalibrationConsumer consumer(learner, learnerMutex, sweeping);
    frameBus.subscribe(&consumer);

    const PipelineConfig pipelineConfig{
        .fftSize = fftSize,
        .window = *window,
        .windowBeta = 8.6,
        .overlap = options.overlap,
        .workerCount = options.workerCount,
        .throttleMode = options.throttle == "every-nth"     ? ThrottleMode::EveryNth
                        : options.throttle == "all-samples" ? ThrottleMode::AllSamples
                                                            : ThrottleMode::Auto,
        .everyNth = options.everyNth,
        .averageCount = options.averageCount,
        .planQuality = FftPlanQuality::Balanced,
        .targetFrameRate = sweeping ? 0.0 : 30.0,
        .dbfsToDbmOffset = 0.0,
    };

    Pipeline pipeline(sweeping ? pipelineBus : frameBus, telemetry, eventBus);
    if (auto configured = pipeline.configure(**backend, pipelineConfig); !configured) {
        std::println(stderr, "sweeppp-cli: {}", configured.error().describe());
        return 1;
    }
    pipeline.setTuning(options.centerHz, options.sampleRate, options.sampleRate);

    // Measured as the receiver is: nothing but DC removal, which is part of
    // the context the result is bound to.
    pipeline.setCorrectionSettings(CorrectionSettings{
        .dcRemoval = options.dcRemoval, .flatten = false, .spurMask = false, .autoSpurs = false});

    const StreamConfig streamConfig{
        .framesPerBlock =
            sweeping ? std::clamp<std::size_t>(static_cast<std::size_t>(fftSize) *
                                                   std::max(sweepEngine->plan().averageCount, 1U),
                                               2048, 262'144)
                     : 262'144,
        .blockCount = 64,
        .format = device->nativeFormat(),
    };

    std::signal(SIGINT, handleInterrupt);

    if (auto started = pipeline.start(*device, streamConfig); !started) {
        std::println(stderr, "sweeppp-cli: {}", started.error().describe());
        return 1;
    }
    if (sweeping) {
        if (auto started = sweepEngine->start(*device, pipeline); !started) {
            pipeline.stop();
            std::println(stderr, "sweeppp-cli: {}", started.error().describe());
            return 1;
        }
    }

    CorrectionSet set;
    set.context = calibrationContextFor(*device, options.dcRemoval);

    const auto stopAll = [&] {
        if (sweepEngine) {
            sweepEngine->stop();
        }
        pipeline.stop();
    };

    std::size_t loCount = 0;
    if (sweeping) {
        const std::size_t absolutePasses = LearnParameters{}.absolutePasses;
        if (!options.quiet) {
            std::println(stderr,
                         "calibrating {} in {} steps: pass 1 of {}, floor and "
                         "LO-offset spurs",
                         describeRanges(sweepEngine->plan()), sweepEngine->schedule().steps.size(),
                         absolutePasses + 1);
        }

        // The engine starts at step 0, so its first completed pass is a whole
        // one.
        if (!waitUntil([&] { return sweepEngine->passCount() >= 2; })) {
            stopAll();
            std::println(stderr, "sweeppp-cli: interrupted");
            return 1;
        }
        {
            const std::lock_guard lock(learnerMutex);
            set.floor = learner.floorShape();
            set.spurs = learner.loSpurs();
        }
        loCount = set.spurs.size();

        // Pass 2 is measured through what pass 1 found; whatever it still
        // shows is at a fixed frequency. Only a pass begun after the set went
        // in was measured through it throughout.
        pipeline.setCorrections(std::make_shared<CorrectionSet>(set));
        pipeline.setCorrectionSettings(CorrectionSettings{
            .dcRemoval = options.dcRemoval, .flatten = true, .spurMask = true, .autoSpurs = false});
        consumer.acceptAfterPass(sweepEngine->passCount());
        if (!options.quiet) {
            std::println(stderr,
                         "  floor over {} points, {} LO-offset spur(s); {} more passes "
                         "for fixed spurs",
                         set.floor.levelDb.size(), loCount, absolutePasses);
        }

        if (!waitUntil([&] { return consumer.passesSeen() >= absolutePasses; })) {
            stopAll();
            std::println(stderr, "sweeppp-cli: interrupted");
            return 1;
        }
        const std::vector<SpurEntry> absolute = consumer.grid().loSpurs();
        set.spurs.insert(set.spurs.end(), absolute.begin(), absolute.end());
    } else {
        constexpr std::size_t kFrames = 200;
        if (!options.quiet) {
            std::println(stderr, "calibrating {} at {}: {} frames",
                         toml_util::formatFrequencyShort(options.centerHz),
                         toml_util::formatFrequencyShort(options.sampleRate), kFrames);
        }
        if (!waitUntil([&] {
                const std::lock_guard lock(learnerMutex);
                return learner.frameCount() >= kFrames;
            })) {
            stopAll();
            std::println(stderr, "sweeppp-cli: interrupted");
            return 1;
        }
        const std::lock_guard lock(learnerMutex);
        set.floor = learner.floorShape();
        set.spurs = learner.loSpurs();
    }

    stopAll();
    if (sweepEngine) {
        sweepEngine->setStepObserver({});
    }

    set.learnedAt = formatWallClockIso8601(wallClockNs());
    const std::filesystem::path path = calibrationPathFor(options, *device);
    if (auto saved = set.save(path); !saved) {
        std::println(stderr, "sweeppp-cli: {}", saved.error().describe());
        return 1;
    }

    std::println("calibration written to {}", path.string());
    std::println("  floor              {} points over {} S/s", set.floor.levelDb.size(),
                 toml_util::formatFrequencyShort(set.floor.sampleRate));
    std::println("  LO-offset spurs    {}", sweeping ? loCount : 0);
    std::println("  fixed spurs        {}", set.spurs.size() - (sweeping ? loCount : 0));
    for (const SpurEntry& spur : set.spurs) {
        std::println("    {:<10} {:>16} width {}", toString(spur.kind),
                     spur.kind == SpurKind::LoOffset ? std::format("{:+.3f} MHz", spur.hz / 1e6)
                                                     : toml_util::formatFrequencyShort(spur.hz),
                     toml_util::formatFrequencyShort(spur.widthHz));
    }
    std::println("  context            {} parameter(s), DC removal {}",
                 set.context.parameters.size(), set.context.dcRemoval ? "on" : "off");
    return 0;
}

/// `info <file>` for a session.
///
/// Option translation and nothing else. The output text lives in
/// libsweepsfile's CLI core, so `sweeppp-cli info` and `sweeps info` cannot
/// drift apart -- there is one implementation, not two that agree today.
int runSessionInfo(const Options& options) {
    sweeps::cli::InfoOptions info;
    info.path = options.inputPath;
    return sweeps::cli::runInfo(info, std::cout, std::cerr);
}

int runRecord(const Options& options) {
    registerBuiltinsAndPlugins();

    if (options.outputPath.empty()) {
        std::println(stderr, "sweeppp-cli: record needs -o <file.sweeps>");
        return 1;
    }

    // Buses and the plugin scope before the radio, because destruction runs in
    // reverse: a device a plugin driver handed out carries a vtable in that
    // plugin's image, so the scope withdrawing it must outlive the device.
    // Plugins see the same frames and the same events the GUI does. Without
    // this a frame-processor facet would be listed as having no bus to attach
    // to, which is true of `info` and would be a lie here.
    FrameBus frameBus;
    Telemetry telemetry;
    EventBus eventBus;
    installLoggingSubscribers(eventBus);
    const PluginScope pluginScope{frameBus, eventBus};

    auto backend = FftBackendManager::instance().acquireOrDefault(options.fftBackend);
    if (!backend) {
        std::println(stderr, "sweeppp-cli: {}", backend.error().describe());
        return 1;
    }

    auto device = SdrDeviceManager::instance().openSpecifier(options.device);
    if (!device) {
        std::println(stderr, "sweeppp-cli: {}", device.error().describe());
        return 1;
    }

    if (!options.rxPort.empty()) {
        if (auto selected = (*device)->selectRxPort(options.rxPort); !selected) {
            std::println(stderr, "sweeppp-cli: {}", selected.error().describe());
            return 1;
        }
    }

    (void)(*device)->setParameter("sample_rate", SdrValue{options.sampleRate});
    (void)(*device)->setParameter("center_hz", SdrValue{options.centerHz});
    for (const auto& [key, value] : options.deviceParameters) {
        const auto parameters = (*device)->parameters();
        const auto match = std::ranges::find_if(
            parameters, [&key](const SdrParameter& p) { return p.key == key; });
        if (match != parameters.end()) {
            if (auto parsed = parseSdrValue(value, match->type)) {
                (void)(*device)->setParameter(key, *parsed);
            }
        }
    }

    auto window = windowTypeFromString(options.window);
    if (!window) {
        std::println(stderr, "sweeppp-cli: {}", window.error().describe());
        return 1;
    }

    auto writer = session::SessionRecorder::create(
        options.outputPath, session::RecorderConfig{{.sessionName = "cli-record"}});
    if (!writer) {
        std::println(stderr, "sweeppp-cli: {}", writer.error().describe());
        return 1;
    }
    (*writer)->attachEvents(eventBus);
    frameBus.subscribe(writer->get());

    Pipeline pipeline(frameBus, telemetry, eventBus);
    if (auto configured =
            pipeline.configure(**backend, PipelineConfig{.fftSize = options.fftSize,
                                                         .window = *window,
                                                         .overlap = options.overlap,
                                                         .workerCount = options.workerCount,
                                                         .averageCount = options.averageCount,
                                                         .targetFrameRate = 30.0});
        !configured) {
        std::println(stderr, "sweeppp-cli: {}", configured.error().describe());
        return 1;
    }
    pipeline.setTuning(options.centerHz, options.sampleRate, options.sampleRate);

    std::signal(SIGINT, handleInterrupt);
    const std::uint64_t startedNs = monotonicNs();

    if (auto started = pipeline.start(**device, StreamConfig{.framesPerBlock = 262'144,
                                                             .blockCount = 64,
                                                             .format = (*device)->nativeFormat()});
        !started) {
        std::println(stderr, "sweeppp-cli: {}", started.error().describe());
        return 1;
    }

    if (!options.quiet) {
        std::println(stderr, "recording to {} for {}", options.outputPath,
                     formatDuration(options.durationSeconds));
    }

    while (!g_interrupted.load() &&
           nsToSeconds(monotonicNs() - startedNs) < options.durationSeconds) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        telemetry.sample();
        if ((*writer)->retentionReached()) {
            std::println(stderr, "sweeppp-cli: {}", (*writer)->retentionReason());
            break;
        }
    }

    pipeline.stop();
    if (auto closed = (*writer)->close(); !closed) {
        std::println(stderr, "sweeppp-cli: {}", closed.error().describe());
        return 1;
    }

    std::println("wrote {} ({} lines, {} segments, {})", options.outputPath,
                 (*writer)->linesWritten(), (*writer)->segmentCount(),
                 toml_util::formatBytes((*writer)->bytesWritten()));
    return 0;
}

int runReplay(const Options& options) {
    if (options.inputPath.empty()) {
        std::println(stderr, "sweeppp-cli: replay needs a .sweeps file");
        return 1;
    }

    FrameBus frameBus;
    EventBus eventBus;
    installLoggingSubscribers(eventBus);

    auto replay = SessionReplay::open(options.inputPath, frameBus, eventBus);
    if (!replay) {
        std::println(stderr, "sweeppp-cli: {}", replay.error().describe());
        return 1;
    }

    std::ofstream fileStream;
    std::ostream* out = &std::cout;
    if (!options.outputPath.empty() && options.outputPath != "-") {
        fileStream.open(options.outputPath, std::ios::trunc);
        out = &fileStream;
    }

    CsvWriter csv(*out, true);
    frameBus.subscribe(&csv);

    (*replay)->setSpeed(options.durationSeconds > 0.0 ? 16.0 : 1.0);

    std::atomic<bool> complete{false};
    (*replay)->setCompletionCallback([&complete] { complete.store(true); });

    if (auto started = (*replay)->start(); !started) {
        std::println(stderr, "sweeppp-cli: {}", started.error().describe());
        return 1;
    }

    std::signal(SIGINT, handleInterrupt);
    while (!complete.load() && !g_interrupted.load() && (*replay)->running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!options.quiet) {
            std::print(stderr, "\rreplay {} / {}", formatDuration((*replay)->positionSeconds()),
                       formatDuration((*replay)->durationSeconds()));
        }
    }
    (*replay)->stop();
    out->flush();

    std::println(stderr, "\nreplayed {} frames", csv.rows());
    return 0;
}

int runExtract(const Options& options) {
    if (options.inputPath.empty() || options.outputPath.empty()) {
        std::println(stderr, "sweeppp-cli: extract needs an input .sweeps and -o <output>");
        return 1;
    }

    sweeps::cli::ExtractOptions extract;
    extract.input = options.inputPath;
    extract.output = options.outputPath;
    extract.fromSeconds = options.fromSeconds;
    extract.toSeconds = options.toSeconds;
    extract.startHz = options.startHz;
    extract.stopHz = options.stopHz;
    extract.applicationVersion = std::string(versionString());
    return sweeps::cli::runExtract(extract, std::cout, std::cerr);
}

[[nodiscard]] bool isLoopback(std::string_view address) {
    return address == "127.0.0.1" || address == "::1" || address == "localhost" ||
           address.starts_with("127.");
}

/// The run `--start`/`--stop` and the analysis options describe, for a node
/// that should come up on a range rather than on whatever it last ran.
Profile runFromOptions(const Options& options) {
    Profile run;
    run.name = "remote";
    run.sweeping = !options.ranges.empty();
    run.sweepPlan.name = "remote";
    if (run.sweeping) {
        addRanges(run.sweepPlan, options);
        run.sweepPlan.applyMode(SweepMode::Fast);
    }
    run.sweepPlan.sampleRate = options.sampleRate;
    if (auto window = windowTypeFromString(options.window)) {
        run.sweepPlan.window = *window;
        run.pipeline.window = *window;
    }
    if (options.rbwHz > 0.0) {
        run.sweepPlan.rbwHz = options.rbwHz;
    }
    if (options.averageCount > 1) {
        run.sweepPlan.averageCount = options.averageCount;
    }
    run.pipeline.fftSize = options.fftSize;
    run.pipeline.overlap = options.overlap;
    run.pipeline.averageCount = options.averageCount;
    run.pipeline.workerCount = options.workerCount;
    run.corrections.dcRemoval = options.dcRemoval;
    run.corrections.flatten = options.flatten;
    run.corrections.spurMask = options.spurMask;
    run.deviceParameters.emplace_back("sample_rate", SdrValue{options.sampleRate});
    run.deviceParameters.emplace_back("center_hz", SdrValue{options.centerHz});
    for (const auto& [key, text] : options.deviceParameters) {
        // Typed by the radio when applied; a number written as one stays one.
        if (auto number = toml_util::parseFrequency(text)) {
            run.deviceParameters.emplace_back(key, SdrValue{*number});
        } else if (text == "true" || text == "on" || text == "yes") {
            run.deviceParameters.emplace_back(key, SdrValue{true});
        } else if (text == "false" || text == "off" || text == "no") {
            run.deviceParameters.emplace_back(key, SdrValue{false});
        } else {
            run.deviceParameters.emplace_back(key, SdrValue{text});
        }
    }
    return run;
}

int runServe(const Options& options) {
    registerBuiltinsAndPlugins();
    Log::setLevel(options.verbose ? LogLevel::Debug
                  : options.quiet ? LogLevel::Warn
                                  : LogLevel::Info);

    const std::string listenAddress =
        remote::resolveListenAddress(options.listenAddress, options.token);

    if (!isLoopback(listenAddress) && options.token.empty() && !options.allowNoToken) {
        std::println(stderr,
                     "sweeppp-cli: listening on {} without --token would let anyone who can reach "
                     "it drive the radio. Give a --token, or --allow-no-token if the network "
                     "itself is private.",
                     listenAddress);
        return 1;
    }

    if (!options.watchToken.empty() && options.watchToken == options.token) {
        std::println(stderr, "sweeppp-cli: --watch-token must differ from --token, or nobody "
                             "could control the node.");
        return 1;
    }
    if (!options.watchToken.empty() && options.token.empty() && !isLoopback(listenAddress)) {
        std::println(stderr,
                     "sweeppp-cli: --watch-token without --token would leave control of "
                     "the node open to anyone who can reach {}. Give a --token as well.",
                     listenAddress);
        return 1;
    }

    remote::ServerOptions serverOptions;
    serverOptions.listenAddress = listenAddress;
    serverOptions.port = options.port;
    serverOptions.token = options.token;
    serverOptions.watchToken = options.watchToken;
    serverOptions.maxViewers = options.maxViewers;
    serverOptions.deviceSpecifier = options.device;
    serverOptions.fftBackend = options.fftBackend;
    serverOptions.autostart = options.autostart;
    serverOptions.recordRotateSeconds = options.recordRotateSeconds;
    serverOptions.recordBinsPerLine = options.recordBins;
    serverOptions.recordKeepBytes = options.recordKeepBytes;
    serverOptions.recordKeepSeconds = options.recordKeepSeconds;
    serverOptions.watchdogSeconds = options.watchdogSeconds;
    if (!options.recordDir.empty()) {
        serverOptions.recordDirectory = options.recordDir;
    }
    if (!options.noState) {
        serverOptions.stateFile = options.stateFile.empty()
                                      ? Paths::instance().configDir() / "remote-server.toml"
                                      : std::filesystem::path(options.stateFile);
    }
    const bool rangeGiven = !options.ranges.empty();
    if (rangeGiven) {
        serverOptions.initialRun = runFromOptions(options);
    }

    remote::Server server(std::move(serverOptions));
    if (auto opened = server.open(); !opened) {
        std::println(stderr, "sweeppp-cli: {}", opened.error().describe());
        return 1;
    }

    std::signal(SIGINT, handleInterrupt);
    std::signal(SIGTERM, handleInterrupt);
    if (!options.quiet) {
        std::println(stderr, "sweeppp-cli: serving on {}:{}; Ctrl-C to stop", listenAddress,
                     options.port);
        if (options.listenAddress.empty() && !isLoopback(listenAddress)) {
            std::println(stderr,
                         "sweeppp-cli: that is every network this machine is on, since a "
                         "--token was given and no --listen. The link is not encrypted: give "
                         "--listen a VPN address to keep it to that network.");
        } else if (options.listenAddress.empty()) {
            std::println(stderr, "sweeppp-cli: only this machine can connect. Give a --token "
                                 "to accept clients from the network.");
        }
    }
    server.run(g_interrupted);
    if (server.watchdogTripped()) {
        // A distinct status, so the journal says why; systemd's Restart=
        // brings up a fresh process, which reopens the radio from scratch.
        std::println(stderr, "sweeppp-cli: {}", server.watchdogReason());
        return 3;
    }
    return 0;
}

// ---- doctor ------------------------------------------------------------------------

/// One line of the doctor's report.
class DoctorReport {
public:
    void pass(std::string_view what, std::string_view detail) { line("ok  ", what, detail); }
    void warn(std::string_view what, std::string_view detail, std::string_view hint = {}) {
        ++m_warnings;
        line("WARN", what, detail);
        this->hint(hint);
    }
    void fail(std::string_view what, std::string_view detail, std::string_view hint = {}) {
        ++m_failures;
        line("FAIL", what, detail);
        this->hint(hint);
    }
    void info(std::string_view what, std::string_view detail) { line("    ", what, detail); }
    void hint(std::string_view text) {
        if (!text.empty()) {
            std::println("        -> {}", text);
        }
    }
    [[nodiscard]] int exitCode() const noexcept { return m_failures > 0 ? 1 : 0; }
    void summary() const {
        std::println("\n{} problem(s), {} warning(s).", m_failures, m_warnings);
    }

private:
    static void line(std::string_view mark, std::string_view what, std::string_view detail) {
        std::println("  [{}] {:<16} {}", mark, what, detail);
    }
    int m_failures = 0;
    int m_warnings = 0;
};

/// A command's first line of output, or nothing if it is not there or fails.
std::optional<std::string> commandOutput(const std::string& command) {
#if !defined(_WIN32)
    FILE* pipe = ::popen((command + " 2>/dev/null").c_str(), "r");
    if (pipe == nullptr) {
        return std::nullopt;
    }
    std::string out;
    char buffer[512];
    while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        out += buffer;
    }
    const int status = ::pclose(pipe);
    if (status != 0) {
        return std::nullopt;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) {
        out.pop_back();
    }
    return out;
#else
    (void)command;
    return std::nullopt;
#endif
}

std::string humanBytes(double bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int unit = 0;
    while (bytes >= 1024.0 && unit < 4) {
        bytes /= 1024.0;
        ++unit;
    }
    return std::format("{:.1f} {}", bytes, units[unit]);
}

/// Checks the machine as a field node, in the order things fail out there.
int runDoctor(const Options& options) {
    Log::setLevel(options.verbose ? LogLevel::Debug : LogLevel::Error);
#if !defined(_WIN32)
    // The report is the output. Plugins log through their own copy of the
    // logger, which the level above does not reach, so without -v their chatter
    // is sent away rather than interleaved with it.
    if (!options.verbose) {
        if (const int devNull = ::open("/dev/null", O_WRONLY); devNull >= 0) {
            ::dup2(devNull, STDERR_FILENO);
            ::close(devNull);
        }
    }
#endif
    registerBuiltinsAndPlugins();
    DoctorReport report;

    std::println("sweeppp-cli {} -- field node check\n", buildString());

    // -- software ------------------------------------------------------------------
    std::println("Software");
    report.pass("protocol", std::format("remote protocol {}; laptop and node must run the same "
                                        "build",
                                        remote::kProtocolVersion));
    if (remote::compressionAvailable()) {
        report.pass("compression", "zlib available");
    } else {
        report.warn("compression", "built without zlib: frames go uncompressed (about 2x data)",
                    "install zlib1g-dev and rebuild");
    }
    {
        auto backend = FftBackendManager::instance().acquireOrDefault(options.fftBackend);
        if (!backend) {
            report.fail("FFT", backend.error().describe(), "install libfftw3-dev and rebuild");
        } else if ((*backend)->name() != "fftw") {
            report.warn("FFT", std::format("using {}; FFTW is faster", (*backend)->name()),
                        "install libfftw3-dev and rebuild, for wide sweeps on a small CPU");
        } else {
            report.pass("FFT", "FFTW");
        }
    }

    // -- the node, if one is already running here ----------------------------------
    std::println("\nNode");
    const std::uint16_t port = options.port;
    bool nodeRunningHere = false;
    if (auto probe = remote::Connection::connect("127.0.0.1", port, std::chrono::milliseconds(500));
        probe) {
        nodeRunningHere = true;
        report.warn("node",
                    std::format("a node is already serving on port {}; it holds the radio", port),
                    "the radio test needs it stopped: sudo systemctl stop sweeppp-node "
                    "(start it again afterwards)");
    } else {
        report.pass("node", std::format("nothing serving on port {}; the radio is free", port));
    }
    if (auto active = commandOutput("systemctl is-active sweeppp-node")) {
        report.info("service", std::format("sweeppp-node is {}", *active));
    } else if (auto enabled = commandOutput("systemctl is-enabled sweeppp-node")) {
        report.info("service", std::format("sweeppp-node is {} but not running", *enabled));
    } else {
        report.info("service", "sweeppp-node service not installed (see docs/remote.md 5.5)");
    }

    // -- the radio, for real -------------------------------------------------------
    std::println("\nRadio");
    std::string specifier = options.device;
    if (!options.deviceGiven) {
        // The one real radio plugged in, if there is exactly one.
        std::vector<SdrDeviceInfo> found;
        for (const SdrDeviceInfo& info : SdrDeviceManager::instance().enumerateAll()) {
            if (info.driver != "synthetic" && info.driver != "iqfile" && info.driver != "remote") {
                found.push_back(info);
            }
        }
        if (found.empty()) {
            report.fail("radio", "no radio found",
                        "is it plugged in? `lsusb` should list it; for a HackRF also try "
                        "`hackrf_info`");
            specifier.clear();
        } else {
            specifier = found.front().driver + ":" + found.front().id;
            if (found.size() > 1) {
                report.info("radio", std::format("{} radios found; testing {} (pick one with "
                                                 "--device)",
                                                 found.size(), found.front().label));
            }
        }
    }

    if (!specifier.empty() && !nodeRunningHere) {
        remote::ServerOptions serverOptions;
        serverOptions.listenAddress = "127.0.0.1";
        serverOptions.port = 0; // any free port: nothing connects to it
        serverOptions.token = "doctor";
        serverOptions.deviceSpecifier = specifier;
        serverOptions.fftBackend = options.fftBackend;
        serverOptions.autostart = true;
        serverOptions.watchdogSeconds = 0.0;
        if (!options.ranges.empty()) {
            serverOptions.initialRun = runFromOptions(options);
        }

        remote::Server server(std::move(serverOptions));
        if (auto opened = server.open(); !opened) {
            const Error& error = opened.error();
            std::string hint;
            if (error.code() == ErrorCode::PermissionDenied ||
                error.message().find("ermission") != std::string::npos ||
                error.message().find("access") != std::string::npos) {
                hint = "no permission to open it: sudo usermod -aG plugdev $USER, then log out "
                       "and in (the libhackrf0 package installs the udev rule)";
            } else if (error.code() == ErrorCode::NotFound ||
                       error.message().find("not found") != std::string::npos ||
                       error.message().find("No such") != std::string::npos) {
                hint = "not found: check the cable, `lsusb`, and the --device name";
            } else {
                hint = "busy? another program (SDR++, hackrf_sweep, a node) may hold it";
            }
            report.fail("radio", error.describe(), hint);
        } else {
            std::atomic<bool> stop{false};
            std::thread runner([&] { server.run(stop); });

            // Long enough for two whole passes of a wide sweep, so coverage is
            // measured on a complete one.
            const auto started = std::chrono::steady_clock::now();
            double seconds = std::max(options.durationSeconds, 8.0);
            remote::NodeHealth health;
            std::println("  testing {} for a few seconds...", specifier);
            while (!g_interrupted.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                health = server.health();
                if (health.predictedPassSeconds > 0.0) {
                    seconds = std::min(std::max(seconds, health.predictedPassSeconds * 2.5), 90.0);
                }
                const double elapsed =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - started)
                        .count();
                if (elapsed >= seconds) {
                    break;
                }
            }
            stop.store(true);
            runner.join();

            report.pass("radio", health.radio);
            if (!health.usbLink.empty()) {
                if (health.usbLink.find("Full") != std::string::npos ||
                    health.usbLink.find("1.1") != std::string::npos) {
                    report.fail("USB", health.usbLink,
                                "the radio is on a slow USB port or a bad cable/hub; use a "
                                "direct USB 2.0+ port and a short cable");
                } else {
                    report.pass("USB", health.usbLink);
                }
            }
            if (!health.running || health.samplesDelivered == 0) {
                report.fail("samples", health.error.empty() ? "no samples arrived" : health.error,
                            "check `dmesg` for USB errors; try another port or cable");
            } else {
                report.pass("samples",
                            std::format("{:.1f} MS/s measured at {:.1f} MS/s",
                                        health.measuredSps / 1e6, health.sampleRate / 1e6));
                const std::string lost =
                    std::format("{:.2f}% of samples lost before reaching the host ({} overruns)",
                                health.lostFraction * 100.0, health.overruns);
                if (health.sweeping) {
                    // A sweep only needs enough samples per step; blocks the
                    // radio delivers while the host is busy retuning are lost
                    // harmlessly. Coverage, below, is what says whether the
                    // sweep is measured -- loss is only telling here.
                    report.info("loss", lost + "; judged by coverage while sweeping");
                } else if (health.lostFraction > 0.005) {
                    report.warn("loss", lost,
                                "USB or CPU cannot keep up: a lower sample rate, a direct USB "
                                "port (no hub), fewer other USB devices, or a faster CPU");
                } else {
                    report.pass("loss", lost);
                }
                if (health.passes >= 1) {
                    if (health.coverage < 0.95) {
                        report.warn(
                            "coverage",
                            std::format("{:.0f}% of each pass measured", health.coverage * 100.0),
                            "the CPU cannot process every step: raise --rbw, lower the "
                            "sample rate, or narrow the range");
                    } else {
                        report.pass("coverage", std::format("{:.0f}% of each pass measured; "
                                                            "{:.1f} s per pass",
                                                            health.coverage * 100.0,
                                                            health.predictedPassSeconds));
                    }
                } else {
                    report.warn("coverage", "no complete pass in the test time",
                                "run longer with --duration, or narrow the range");
                }
                if (health.clippedFraction > 0.005F) {
                    report.warn("overload",
                                std::format("{:.1f}% of samples clipped; strongest {:.1f} dBFS at "
                                            "{}",
                                            static_cast<double>(health.clippedFraction) * 100.0,
                                            static_cast<double>(health.peakDbfs),
                                            toml_util::formatFrequencyShort(health.peakHz)),
                                "a strong signal is overloading the radio -- often the 4G router "
                                "or Starlink next to it. Move the antenna away from them, turn the "
                                "amp off, lower the gains");
                } else {
                    report.pass("overload",
                                std::format("no clipping; strongest {:.1f} dBFS at {}",
                                            static_cast<double>(health.peakDbfs),
                                            toml_util::formatFrequencyShort(health.peakHz)));
                }
            }
        }
    }

    // -- the machine ---------------------------------------------------------------
    std::println("\nMachine");
    if (auto synced = commandOutput("timedatectl show -p NTPSynchronized --value")) {
        if (*synced == "yes") {
            report.pass("clock", "synchronised (NTP)");
        } else {
            report.warn("clock", "not synchronised",
                        "recording timestamps and the `watch` age column will be off: "
                        "sudo timedatectl set-ntp true");
        }
    } else {
        report.info("clock", "could not ask timedatectl");
    }

    {
        std::filesystem::path recordDir = options.recordDir;
        if (recordDir.empty() && std::filesystem::exists("/var/lib/sweeppp/recordings")) {
            recordDir = "/var/lib/sweeppp/recordings";
        }
        if (recordDir.empty()) {
            report.info("disk", "no --record-dir given; skipped");
        } else {
            std::error_code ec;
            const auto space = std::filesystem::space(recordDir, ec);
            if (ec) {
                report.fail("disk", std::format("{}: {}", recordDir.string(), ec.message()),
                            "create it and give the node's user write access");
            } else {
                const std::filesystem::path probe = recordDir / ".sweeppp-doctor";
                const bool writable = std::ofstream(probe).good();
                std::filesystem::remove(probe, ec);
                const std::string detail =
                    std::format("{} free in {}", humanBytes(static_cast<double>(space.available)),
                                recordDir.string());
                if (!writable) {
                    report.fail("disk", detail + " -- not writable",
                                "sudo chown <node user> " + recordDir.string());
                } else if (space.available < 10ULL * 1024 * 1024 * 1024) {
                    report.warn("disk", detail,
                                "little room for recordings; set --record-keep to a budget");
                } else {
                    report.pass("disk", detail);
                }
            }
        }
    }

    {
        // The hottest thermal zone: a mini PC and a radio in a box in the sun.
        double hottest = 0.0;
        std::error_code ec;
        for (const auto& zone : std::filesystem::directory_iterator("/sys/class/thermal", ec)) {
            if (!zone.path().filename().string().starts_with("thermal_zone")) {
                continue;
            }
            std::ifstream in(zone.path() / "temp");
            double milli = 0.0;
            if (in >> milli) {
                hottest = std::max(hottest, milli / 1000.0);
            }
        }
        if (hottest <= 0.0) {
            report.info("temperature", "no sensors readable");
        } else if (hottest >= 85.0) {
            report.warn("temperature", std::format("{:.0f} C", hottest),
                        "too hot: shade, ventilation; heat causes USB dropouts and drift");
        } else {
            report.pass("temperature", std::format("{:.0f} C (hottest sensor)", hottest));
        }
    }

    report.info("cpu", std::format("{} cores", std::thread::hardware_concurrency()));

    // -- network -------------------------------------------------------------------
    std::println("\nNetwork");
    if (auto address = commandOutput("tailscale ip -4")) {
        const std::string first = address->substr(0, address->find('\n'));
        report.pass("tailscale", std::format("up, this node is {}", first));
        report.hint(std::format("connect from the laptop with TOKEN@{}; on the laptop, "
                                "`tailscale ping <this node>` says whether the path is direct",
                                first));
    } else if (commandOutput("command -v tailscale")) {
        report.warn("tailscale", "installed but not connected", "sudo tailscale up");
    } else {
        report.warn("tailscale", "not installed",
                    "4G/Starlink are behind CGNAT; a VPN is how the laptop reaches the node "
                    "(docs/remote.md 5.2)");
    }

    report.summary();
    return report.exitCode();
}

/// Prints one line per completed pass a node sends, with the link's own
/// numbers. For checking a field link from a terminal, before or instead of
/// the desktop.
class PassPrinter final : public IFrameConsumer {
public:
    explicit PassPrinter(const remote::RemoteDevice& device) : m_device(device) {}

    void onFrame(const SpectrumFramePtr& frame) noexcept override {
        ++m_frames;
        if (!frame->passComplete) {
            return;
        }
        std::size_t measuredBins = 0;
        float peak = kUnmeasuredDbfs;
        std::size_t peakBin = 0;
        for (std::size_t i = 0; i < frame->binsDbfs.size(); ++i) {
            const float level = frame->binsDbfs[i];
            if (measured(level)) {
                ++measuredBins;
                if (level > peak) {
                    peak = level;
                    peakBin = i;
                }
            }
        }
        std::string link;
        for (const auto& reading : m_device.healthReadings()) {
            if (reading.label == "Downlink" || reading.label == "Round trip") {
                link += std::format("  {} {}", reading.label, reading.value);
            }
        }
        // How old the pass is on arrival: the number that says whether a slow
        // link is building up lag. Needs the two clocks roughly in step (NTP).
        const double ageMs =
            (static_cast<double>(wallClockNs()) - static_cast<double>(frame->wallTimeNs)) / 1e6;
        std::println("pass {:>6}  {} - {}  {} bins ({:.0f}% measured)  peak {:.1f} dBFS @ {}  "
                     "age {:.0f} ms  frames {}{}",
                     frame->sweepPass, toml_util::formatFrequencyShort(frame->startHz),
                     toml_util::formatFrequencyShort(frame->stopHz()), frame->binCount(),
                     100.0 * static_cast<double>(measuredBins) /
                         static_cast<double>(std::max<std::size_t>(frame->binCount(), 1)),
                     peak,
                     toml_util::formatFrequencyShort(
                         frame->startHz + frame->binWidthHz * (static_cast<double>(peakBin) + 0.5)),
                     ageMs, m_frames, link);
    }

    [[nodiscard]] std::string_view consumerName() const noexcept override { return "watch"; }

private:
    const remote::RemoteDevice& m_device;
    std::uint64_t m_frames = 0;
};

int runWatch(const Options& options) {
    Log::setLevel(options.verbose ? LogLevel::Debug : LogLevel::Warn);
    if (options.inputPath.empty()) {
        std::println(stderr, "sweeppp-cli: watch needs a node: [token@]host[:port]");
        return 1;
    }
    std::string address = options.inputPath;
    if (!options.token.empty() && address.find('@') == std::string::npos) {
        address = options.token + "@" + address;
    }

    // As a viewer: watching must not take the node from whoever is driving it.
    if (!address.starts_with("watch:")) {
        address = "watch:" + address;
    }

    auto device = remote::RemoteDevice::connect(address);
    if (!device) {
        std::println(stderr, "sweeppp-cli: {}", device.error().describe());
        return 1;
    }
    std::println("connected read-only: {}  node {}", (*device)->info().label,
                 (*device)->nodeRunning() ? "running" : "stopped");
    // The connect-time notice says the same thing as the line above; it is
    // there for the desktop, which has no such line.
    (void)(*device)->takeNotices();
    if (!(*device)->nodeRunning()) {
        std::println("nothing is sweeping on this node yet; passes will show here once "
                     "a controller starts it");
    }

    FrameBus bus;
    PassPrinter printer(**device);
    bus.subscribe(&printer);
    (*device)->setFrameSink(&bus);
    if (auto attached = (*device)->attach(); !attached) {
        std::println(stderr, "sweeppp-cli: {}", attached.error().describe());
        return 1;
    }

    std::signal(SIGINT, handleInterrupt);
    const auto until = std::chrono::steady_clock::now() +
                       std::chrono::milliseconds(static_cast<std::int64_t>(
                           (options.durationSeconds > 0 ? options.durationSeconds : 1e9) * 1000));
    while (!g_interrupted.load() && std::chrono::steady_clock::now() < until) {
        for (const auto& [level, message] : (*device)->takeNotices()) {
            std::println(stderr, "node {}: {}", level, message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    // Leaves the node as it was found: watching is not driving.
    (*device)->detach();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    auto options = parseArguments(argc, argv);
    if (!options) {
        std::println(stderr, "sweeppp-cli: {}", options.error().describe());
        std::println(stderr, "Run `sweeppp-cli help` for usage.");
        return 1;
    }

    if (!options->configDir.empty()) {
        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(options->configDir, ec);
        Paths::setConfigDirOverride(ec ? std::filesystem::path(options->configDir) : absolute);
    }

    // Everything but help and version does real work, so it gets the log file
    // and the crash handler. Those two do not: neither should create a config
    // directory as a side effect of being asked a question.
    if (options->command != Command::Help && options->command != Command::Version) {
        installDiagnostics();
    }

    switch (options->command) {
    case Command::Help:
        printUsage();
        return 0;

    case Command::Version:
        std::println("sweeppp-cli {}", buildString());
        std::println("  built {} with {} for {}", buildDate(), buildCompiler(), buildPlatform());
        return 0;

    case Command::Info:
        // A path means "describe this session"; no path means "describe this
        // build".
        return options->inputPath.empty() ? runInfo(*options) : runSessionInfo(*options);

    case Command::Sweep:
        return runSweep(*options);
    case Command::Calibrate:
        return runCalibrate(*options);
    case Command::Record:
        return runRecord(*options);
    case Command::Replay:
        return runReplay(*options);
    case Command::Extract:
        return runExtract(*options);

    case Command::Serve:
        return runServe(*options);
    case Command::Watch:
        return runWatch(*options);
    case Command::Doctor:
        return runDoctor(*options);
    }

    return 0;
}

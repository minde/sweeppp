// SPDX-FileCopyrightText: 2026 Aurimas Niekis <aurimas@niekis.lt>
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <sweeppp/core/Result.hpp>
#include <vector>

namespace sweeppp::cli {

/// Subcommands.
enum class Command {
    Sweep,     ///< Headless sweep to CSV. The perf and CI harness.
    Calibrate, ///< Learn the receiver's floor and spurs, antenna off.
    Record,    ///< Headless capture to .sweeps.
    Serve,     ///< Remote server: engine plus protocol endpoint.
    Watch,     ///< Remote client: connect to a node and print what arrives.
    Doctor,    ///< Field check of a node machine: radio, USB, CPU, clock, disk, VPN.
    Replay,    ///< Play back a .sweeps file.
    Info,      ///< Describe devices, backends, or a .sweeps file.
    Extract,   ///< Cut a time+frequency range out of a .sweeps file.
    Help,
    Version,
};

struct Options {
    Command command = Command::Help;

    std::string device = "synthetic";

    /// Whether `--device` was actually given. `info` opens the named radio to
    /// describe its RF inputs, and doing that to the default would claim a
    /// device the operator never mentioned.
    bool deviceGiven = false;

    std::map<std::string, std::string> deviceParameters;

    /// Which RF input to listen on, by `SdrRxPort::id`. Empty leaves whichever
    /// the driver came up on.
    ///
    /// Its own flag rather than `--param`, because a receive port is not a
    /// parameter: it has frequency limits and a switching cost the generic
    /// model has nowhere to put, and `info` lists the ids this accepts.
    std::string rxPort;

    /// Sweep each band through the antenna that covers it. Needs antennas
    /// assigned to the radio's connectors, which the desktop writes and this
    /// reads -- see `sweeppp-cli info --device ...`.
    bool antennaRouting = false;

    std::string fftBackend;
    std::uint32_t fftSize = 4096;
    std::string window = "hann";
    double overlap = 0.0;
    std::uint32_t averageCount = 1;
    std::uint32_t workerCount = 0;

    double sampleRate = 20e6;
    double centerHz = 100e6;
    double startHz = 0.0;
    double stopHz = 0.0;
    double rbwHz = 0.0;

    /// One range to sweep, in Hz.
    struct Range {
        double startHz = 0.0;
        double stopHz = 0.0;
    };
    /// Every range to sweep: each `--range`, or the one `--start`/`--stop`
    /// describe. Empty means a fixed tune. One sweep covers them all and
    /// skips the gaps between them.
    std::vector<Range> ranges;

    std::string throttle = "auto";
    std::uint32_t everyNth = 1;

    /// Receiver corrections. DC removal is on unless refused; the two that
    /// need a calibration are off unless asked for, since without a file
    /// they have nothing to apply.
    bool dcRemoval = true;
    bool flatten = false;
    bool spurMask = false;
    /// The calibration file to read, or to write for `calibrate`. Empty means
    /// the radio's own under the config folder.
    std::string calibrationPath;

    double durationSeconds = 5.0;
    std::string outputPath;
    std::string inputPath;

    /// Print the telemetry summary. The acceptance test for the throughput
    /// requirement reads its numbers from here.
    bool stats = false;
    bool quiet = false;
    bool verbose = false;

    /// Config root to use instead of the platform default. Empty keeps it.
    std::string configDir;

    /// serve
    /// Empty when --listen was not given: `serve` then listens on every
    /// interface if there is a token and on loopback if there is not
    /// (remote::resolveListenAddress).
    std::string listenAddress;
    std::uint16_t port = 7332;
    std::string token;
    /// Record every run here, one .sweeps file per run and per rotation.
    std::string recordDir;
    double recordRotateSeconds = 3600.0;
    std::uint32_t recordBins = 8192;
    /// Delete the oldest recordings beyond this total size / age (0 = keep all).
    std::uint64_t recordKeepBytes = 0;
    double recordKeepSeconds = 0.0;
    /// Radio watchdog: seconds without samples before the radio is reopened.
    double watchdogSeconds = 20.0;
    /// Where the node keeps its last run. Empty means the config folder's
    /// remote-server.toml; `--no-state` keeps none.
    std::string stateFile;
    bool noState = false;
    /// Start sweeping at launch instead of waiting for a client.
    bool autostart = false;
    /// Listen beyond loopback without a token. Refused unless asked for.
    bool allowNoToken = false;
    /// serve: a token that only ever makes a viewer.
    std::string watchToken;
    /// serve: viewers served at once.
    std::size_t maxViewers = 8;

    /// extract
    double fromSeconds = 0.0;
    double toSeconds = 0.0;
};

[[nodiscard]] Result<Options> parseArguments(int argc, char** argv);

void printUsage();

} // namespace sweeppp::cli

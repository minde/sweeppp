// SPDX-FileCopyrightText: 2026 Aurimas Niekis <aurimas@niekis.lt>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Options.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <optional>
#include <print>
#include <string_view>
#include <sweeppp/core/Toml.hpp>

namespace sweeppp::cli {
namespace {

/// "200G", "1.5T", "500M", "4096": binary multiples, an optional trailing "B"
/// or "iB" ("200GB", "200GiB" mean the same). For --record-keep.
Result<std::uint64_t> parseByteSize(std::string_view text) {
    std::string cleaned;
    for (const char ch : text) {
        if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
            cleaned.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
        }
    }
    if (cleaned.ends_with("IB")) {
        cleaned.resize(cleaned.size() - 2);
    } else if (cleaned.ends_with("B")) {
        cleaned.resize(cleaned.size() - 1);
    }
    double multiplier = 1.0;
    if (!cleaned.empty()) {
        switch (cleaned.back()) {
        case 'K':
            multiplier = 1024.0;
            break;
        case 'M':
            multiplier = 1024.0 * 1024.0;
            break;
        case 'G':
            multiplier = 1024.0 * 1024.0 * 1024.0;
            break;
        case 'T':
            multiplier = 1024.0 * 1024.0 * 1024.0 * 1024.0;
            break;
        default:
            break;
        }
        if (multiplier != 1.0) {
            cleaned.pop_back();
        }
    }
    char* end = nullptr;
    const double value = cleaned.empty() ? -1.0 : std::strtod(cleaned.c_str(), &end);
    if (cleaned.empty() || end != cleaned.c_str() + cleaned.size() || !(value >= 0.0)) {
        return fail<std::uint64_t>(ErrorCode::ParseError, "'{}' is not a size (try 200G)", text);
    }
    return static_cast<std::uint64_t>(value * multiplier);
}

/// parseDuration, plus days ("30d"): retention is naturally counted in days.
Result<double> parseRetention(std::string_view text) {
    if (text.size() > 1 && text.back() == 'd') {
        char* end = nullptr;
        const std::string number(text.substr(0, text.size() - 1));
        const double days = std::strtod(number.c_str(), &end);
        if (end == number.c_str() + number.size() && days >= 0.0) {
            return days * 86400.0;
        }
    }
    return toml_util::parseDuration(text);
}

/// "850M-940M": two frequencies and a separator, which may also be ":" or
/// "..". For --range.
Result<Options::Range> parseRange(std::string_view text) {
    const auto bothSides = [&](std::size_t at, std::size_t width) -> std::optional<Options::Range> {
        const auto start = toml_util::parseFrequency(text.substr(0, at));
        const auto stop = toml_util::parseFrequency(text.substr(at + width));
        if (!start || !stop) {
            return std::nullopt;
        }
        return Options::Range{.startHz = *start, .stopHz = *stop};
    };

    std::optional<Options::Range> range;
    if (const std::size_t dots = text.find(".."); dots != std::string_view::npos) {
        range = bothSides(dots, 2);
    } else if (const std::size_t colon = text.find(':'); colon != std::string_view::npos) {
        range = bothSides(colon, 1);
    } else {
        // Not the sign of an exponent, as in "2.4e9-2.5e9" or "1e-3".
        for (std::size_t i = 1; i < text.size() && !range; ++i) {
            if (text[i] == '-' && text[i - 1] != 'e' && text[i - 1] != 'E') {
                range = bothSides(i, 1);
            }
        }
    }
    if (!range) {
        return fail<Options::Range>(ErrorCode::ParseError,
                                    "'{}' is not a range (try --range 850M-940M)", text);
    }
    if (!(range->startHz > 0.0) || !(range->stopHz > range->startHz)) {
        return fail<Options::Range>(ErrorCode::InvalidArgument,
                                    "--range {}: the stop must be above the start", text);
    }
    return *range;
}

Result<Command> commandFromString(std::string_view name) {
    if (name == "sweep") {
        return Command::Sweep;
    }
    if (name == "record") {
        return Command::Record;
    }
    if (name == "serve") {
        return Command::Serve;
    }
    if (name == "watch") {
        return Command::Watch;
    }
    if (name == "doctor") {
        return Command::Doctor;
    }
    if (name == "replay") {
        return Command::Replay;
    }
    if (name == "calibrate") {
        return Command::Calibrate;
    }
    if (name == "info") {
        return Command::Info;
    }
    if (name == "extract") {
        return Command::Extract;
    }
    if (name == "help" || name == "--help" || name == "-h") {
        return Command::Help;
    }
    if (name == "version" || name == "--version") {
        return Command::Version;
    }

    return fail<Command>(ErrorCode::InvalidArgument, "unknown command '{}'", name);
}

/// Parses `--key value` and `--key=value` alike, since both are muscle memory.
struct ArgumentReader {
    int argc = 0;
    char** argv = nullptr;
    int index = 0;

    [[nodiscard]] bool done() const noexcept { return index >= argc; }
    [[nodiscard]] std::string_view peek() const { return argv[index]; }
    std::string_view take() { return argv[index++]; }

    [[nodiscard]] Result<std::string> value(std::string_view flag, std::string_view inlineValue) {
        if (!inlineValue.empty()) {
            return std::string(inlineValue);
        }
        if (done()) {
            return fail<std::string>(ErrorCode::InvalidArgument, "{} needs a value", flag);
        }
        return std::string(take());
    }
};

} // namespace

Result<Options> parseArguments(int argc, char** argv) {
    Options options;

    if (argc < 2) {
        options.command = Command::Help;
        return options;
    }

    auto command = commandFromString(argv[1]);
    if (!command) {
        return std::unexpected(command.error());
    }
    options.command = *command;

    ArgumentReader reader{.argc = argc, .argv = argv, .index = 2};

    while (!reader.done()) {
        std::string_view argument = reader.take();

        // A bare word after the command is the positional input path, which is
        // what `sweeppp-cli info session.sweeps` should obviously mean.
        //
        // Tested against "-", not "--": short flags such as -o and -p must not
        // fall into this branch. A lone "-" is the stdout convention and is a
        // value, not a flag.
        if (argument == "-" || !argument.starts_with("-")) {
            options.inputPath = std::string(argument);
            continue;
        }

        std::string_view inlineValue;
        if (const std::size_t equals = argument.find('='); equals != std::string_view::npos) {
            inlineValue = argument.substr(equals + 1);
            argument = argument.substr(0, equals);
        }

        const auto stringValue = [&]() { return reader.value(argument, inlineValue); };

        const auto frequencyValue = [&]() -> Result<double> {
            auto text = stringValue();
            if (!text) {
                return std::unexpected(text.error());
            }
            return toml_util::parseFrequency(*text);
        };

        const auto durationValue = [&]() -> Result<double> {
            auto text = stringValue();
            if (!text) {
                return std::unexpected(text.error());
            }
            return toml_util::parseDuration(*text);
        };

        const auto intValue = [&]() -> Result<std::int64_t> {
            auto text = stringValue();
            if (!text) {
                return std::unexpected(text.error());
            }
            auto parsed = toml_util::parseFrequency(*text);
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            return static_cast<std::int64_t>(*parsed);
        };

        if (argument == "--device") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.device = *value;
            options.deviceGiven = true;
        } else if (argument == "--param" || argument == "-p") {
            // --param key=value, repeatable. Applied through the generic
            // parameter model, so any device's full surface is reachable from
            // the command line with no per-device flags.
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            const std::size_t equals = value->find('=');
            if (equals == std::string::npos) {
                return fail<Options>(ErrorCode::InvalidArgument,
                                     "--param expects key=value, got '{}'", *value);
            }
            options.deviceParameters[value->substr(0, equals)] = value->substr(equals + 1);
        } else if (argument == "--route-antennas") {
            options.antennaRouting = true;
        } else if (argument == "--rx-port") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.rxPort = *value;
        } else if (argument == "--fft-backend") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.fftBackend = *value;
        } else if (argument == "--fft-size") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.fftSize = static_cast<std::uint32_t>(*value);
        } else if (argument == "--window") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.window = *value;
        } else if (argument == "--overlap") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.overlap = *value;
        } else if (argument == "--average") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.averageCount = static_cast<std::uint32_t>(*value);
        } else if (argument == "--workers") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.workerCount = static_cast<std::uint32_t>(*value);
        } else if (argument == "--no-dc-removal") {
            options.dcRemoval = false;
        } else if (argument == "--flatten") {
            options.flatten = true;
        } else if (argument == "--spur-mask") {
            options.spurMask = true;
        } else if (argument == "--calibration") {
            auto value = reader.value(argument, inlineValue);
            if (!value) {
                return std::unexpected(value.error());
            }
            options.calibrationPath = *value;
        } else if (argument == "--sample-rate") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.sampleRate = *value;
        } else if (argument == "--center") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.centerHz = *value;
        } else if (argument == "--start") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.startHz = *value;
        } else if (argument == "--stop") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.stopHz = *value;
        } else if (argument == "--range") {
            auto text = stringValue();
            if (!text) {
                return std::unexpected(text.error());
            }
            auto range = parseRange(*text);
            if (!range) {
                return std::unexpected(range.error());
            }
            options.ranges.push_back(*range);
        } else if (argument == "--rbw") {
            auto value = frequencyValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.rbwHz = *value;
        } else if (argument == "--throttle") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.throttle = *value;
        } else if (argument == "--every-nth") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.everyNth = static_cast<std::uint32_t>(*value);
        } else if (argument == "--duration") {
            auto value = durationValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.durationSeconds = *value;
        } else if (argument == "--output" || argument == "-o") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.outputPath = *value;
        } else if (argument == "--input" || argument == "-i") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.inputPath = *value;
        } else if (argument == "--listen") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.listenAddress = *value;
        } else if (argument == "--port") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.port = static_cast<std::uint16_t>(*value);
        } else if (argument == "--token") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.token = *value;
        } else if (argument == "--watch-token") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.watchToken = *value;
        } else if (argument == "--max-viewers") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.maxViewers = static_cast<std::size_t>(std::clamp<std::int64_t>(*value, 0, 64));
        } else if (argument == "--record-dir") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.recordDir = *value;
        } else if (argument == "--record-rotate") {
            auto value = durationValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.recordRotateSeconds = *value;
        } else if (argument == "--record-keep") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            auto bytes = parseByteSize(*value);
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            options.recordKeepBytes = *bytes;
        } else if (argument == "--record-keep-age") {
            auto text = stringValue();
            if (!text) {
                return std::unexpected(text.error());
            }
            auto value = parseRetention(*text);
            if (!value) {
                return std::unexpected(value.error());
            }
            options.recordKeepSeconds = *value;
        } else if (argument == "--watchdog") {
            auto value = durationValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.watchdogSeconds = *value;
        } else if (argument == "--record-bins") {
            auto value = intValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.recordBins =
                static_cast<std::uint32_t>(std::clamp<std::int64_t>(*value, 256, 1 << 20));
        } else if (argument == "--state-file") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.stateFile = *value;
        } else if (argument == "--no-state") {
            options.noState = true;
        } else if (argument == "--autostart") {
            options.autostart = true;
        } else if (argument == "--allow-no-token") {
            options.allowNoToken = true;
        } else if (argument == "--from") {
            auto value = durationValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.fromSeconds = *value;
        } else if (argument == "--to") {
            auto value = durationValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.toSeconds = *value;
        } else if (argument == "--config-dir") {
            auto value = stringValue();
            if (!value) {
                return std::unexpected(value.error());
            }
            options.configDir = *value;
        } else if (argument == "--stats") {
            options.stats = true;
        } else if (argument == "--quiet" || argument == "-q") {
            options.quiet = true;
        } else if (argument == "--verbose" || argument == "-v") {
            options.verbose = true;
        } else if (argument == "--help" || argument == "-h") {
            options.command = Command::Help;
            return options;
        } else {
            return fail<Options>(ErrorCode::InvalidArgument, "unknown option '{}'", argument);
        }
    }

    // One list of ranges, however they were given.
    if (!options.ranges.empty()) {
        if (options.startHz != 0.0 || options.stopHz != 0.0) {
            return fail<Options>(ErrorCode::InvalidArgument,
                                 "give --range or --start/--stop, not both");
        }
        if (options.command == Command::Record) {
            return fail<Options>(ErrorCode::InvalidArgument,
                                 "record stays on one frequency (--center) and takes no --range");
        }
        if (options.ranges.size() == 1) {
            // So a command that takes one range can be given it either way.
            options.startHz = options.ranges.front().startHz;
            options.stopHz = options.ranges.front().stopHz;
        } else if (options.command == Command::Extract) {
            return fail<Options>(ErrorCode::InvalidArgument,
                                 "extract cuts out one range: give --range once");
        }
    } else if (options.startHz > 0.0 && options.stopHz > options.startHz) {
        options.ranges.push_back({.startHz = options.startHz, .stopHz = options.stopHz});
    }

    return options;
}

void printUsage() {
    std::println(R"(sweeppp-cli -- headless sweeping, recording and remote serving

USAGE
  sweeppp-cli <command> [options]

COMMANDS
  sweep      Sweep and write CSV. The throughput and correctness harness.
  calibrate  Learn the receiver's floor and spurs. Disconnect the antenna first.
  record     Capture to a .sweeps session file, no GUI.
  serve      Run the radio here and serve the spectrum to a remote Sweep++.
  watch      Connect to a serving node, read-only, and print each pass it
             sends. Does not disturb whoever is controlling it:
             sweeppp-cli watch [token@]host[:port] [--duration 30]
  doctor     Check this machine as a field node: radio, USB, CPU, overload,
             clock, disk, temperature, VPN. Stop the node service first.
             sweeppp-cli doctor --device hackrf [--start 70M --stop 6G]
                                [--record-dir DIR] [--duration 20s]
  replay     Play back a .sweeps file.
  info       Describe devices and FFT backends, or a .sweeps file.
  extract    Cut a time+frequency range out of a .sweeps file.
  help       Print this usage.
  version    Print the version and build details.

SOURCE
  --device <spec>          driver or driver:id (default: synthetic)
                           e.g. synthetic, hackrf, iqfile:/path/capture.cf32
  --param key=value        set any device parameter; repeatable
  --rx-port <id>           which RF input to listen on; `info` lists them
  --route-antennas         sweep each band through the antenna that covers it
  --sample-rate <freq>     e.g. 20M, 100e6
  --center <freq>          fixed-tune centre frequency

SWEEP
  --start <freq>           sweep start; with --stop, sweeps instead of fixed-tune
  --stop <freq>            sweep stop
  --range <from>-<to>      a range to sweep, e.g. 850M-940M. Repeat it to sweep
                           several in one pass; the gaps between them are
                           skipped. Use it in place of --start/--stop
  --rbw <freq>             target resolution bandwidth; sets FFT size

ANALYSIS
  --fft-backend <name>     default: the suggested backend (see `info`)
  --fft-size <n>           default: 4096
  --window <name>          rectangular, hann, hamming, blackman-harris,
                           flat-top, kaiser (default: hann)
  --overlap <fraction>     0..0.95
  --average <n>            FFTs averaged per emitted frame
  --workers <n>            0 = cores - 2
  --no-dc-removal          keep the LO leak; DC removal is on by default
  --flatten                subtract the learned floor shape
  --spur-mask              interpolate across the learned spurs
  --calibration <file>     calibration to read (sweep) or write (calibrate);
                           default: the radio's own in the config folder

THROUGHPUT
  --throttle <mode>        auto | every-nth | all-samples (default: auto)
  --every-nth <n>          with --throttle=every-nth
  --stats                  print the telemetry summary on exit

OUTPUT
  --duration <time>        e.g. 30, 500ms, 2min (default: 5)
  -o, --output <path>      CSV or .sweeps destination; '-' means stdout
  -i, --input <path>       source .sweeps file for replay/info/extract

SERVE
  --listen <address>       where to accept clients. Default: every interface
                           (0.0.0.0) when a --token is given, this machine
                           only (127.0.0.1) when not. A VPN address keeps
                           the node off every other network
  --port <n>               default 7332
  --token <secret>         required for any non-loopback listener
  --allow-no-token         listen beyond loopback without one anyway
  --watch-token <secret>   a second token that only lets its holder watch:
                           the stream, and no control of the node
  --max-viewers <n>        read-only clients served at once (default: 8; 0 = none)
  --record-dir <dir>       record every run there as .sweeps files
  --record-rotate <time>   start a new file this often (default: 1h; 0 = never)
  --record-bins <n>        bins per recorded line (default: 8192)
  --record-keep <size>     delete the oldest recordings once they add up to
                           more than this, e.g. 200G (default: keep all)
  --record-keep-age <time> ... or once they are older than this, e.g. 30d
  --state-file <file>      where the last run is kept (default: config folder)
  --no-state               keep no run between restarts
  --autostart              start sweeping at launch, without waiting for a client
  --watchdog <time>        reopen the radio after this long without samples
                           (default: 20s; 0 = off). If that keeps failing the
                           node exits with status 3, for systemd to restart it
  With --start/--stop or --range (and the ANALYSIS options) the node starts on
  that; otherwise it resumes its kept run, or sweeps the radio's whole range.

EXTRACT
  --from <time>            offset from session start
  --to <time>

CONFIG
  --config-dir <dir>       use this folder instead of the default config folder

EXAMPLES
  # Throughput acceptance test: must sustain the rate, and the sample
  # accounting must reconcile exactly.
  sweeppp-cli sweep --device synthetic --sample-rate 100e6 --duration 30 --stats

  # Sweep 2.4 GHz for Wi-Fi, 10 kHz RBW, to CSV
  sweeppp-cli sweep --start 2.4G --stop 2.5G --rbw 10k -o wifi.csv

  # Learn a bladeRF's floor and spurs with no antenna, then sweep through them
  sweeppp-cli calibrate --device bladerf --start 2300M --stop 3400M --sample-rate 61.44M
  sweeppp-cli sweep --device bladerf --start 2300M --stop 3400M --flatten --spur-mask

  # A field node: HackRF, reachable over Tailscale, recording everything
  sweeppp-cli serve --device hackrf --token s3cret \
      --record-dir ~/sweeps --autostart --start 70M --stop 6G --rbw 100k

  # A node watching three bands and nothing in between
  sweeppp-cli serve --device hackrf --autostart \
      --range 850M-940M --range 2.0G-2.5G --range 5.0G-5.4G

  # What is available in this build?
  sweeppp-cli info)");
}

} // namespace sweeppp::cli

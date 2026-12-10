# Changelog

What changed in each release of Sweep++. The app shows the new entries as
**What's new** after an update.

## [Unreleased]

### New

- **A zoom window per panel on a remote node.** Panels zoomed into different
  parts of the span each get the node's own resolution, up to four windows;
  before, they shared one window from the lowest to the highest, and two
  narrow views far apart got little detail. Works with nodes and desktops not
  yet updated, which keep the single window.
- **A node with a token listens on the network without being told to.**
  `sweeppp-cli serve --token ...` with no `--listen` now accepts clients on
  every interface; before, it answered only the machine it ran on, which from
  the desktop looked like a node that was down. Without a token it still
  listens on loopback only, and `--listen` is used as given.
- **PlutoSDR.** The ADALM-PLUTO, over USB or by network address.
- **Network devices.** Device → Connect to network device adds a PlutoSDR on
  the network, and keeps it listed under Network.
- **Watching a node together.** Tick Read-only when connecting to a Sweep++
  node to watch it without taking it from whoever is controlling it. Several
  viewers can watch at once.
- **Several ranges from the command line.** `sweeppp-cli sweep`, `calibrate`
  and `serve` take `--range 850M-940M`, repeated once per range.
- **Taking over a node no longer starts a tug of war.** When a second desktop
  takes control of a node, the first turns read-only and keeps watching,
  instead of being dropped and taking the node straight back.

![Saved network devices in the device chooser](resources/whats-new/network-devices.png)

![Connecting to a PlutoSDR on the network](resources/whats-new/network-device-dialog.png)

### Fixed

- A narrow, fast sweep on a machine short of CPU no longer stops measuring
  while the display goes on showing the last spectrum it had.
- A zoom window on a remote node no longer goes flat for a few seconds when
  the noise floor drops; the same for the whole spectrum of a remote node.
- A node whose saved run was damaged by a power cut starts sweeping the whole
  range instead of sitting idle.
- A sweep with an impossible setting (an RBW a thousand times too fine, a
  range with no end) is refused with a reason instead of freezing the node or
  the app.
- Starting a sweep on a node straight after connecting to it could leave the
  display empty.
- Settings files are written to disk before they replace the old ones, so a
  power cut does not leave an empty file.
- A profile with its panel dividers at the very edge no longer stops the app
  on some Linux builds.

## [0.2.0] - 2026-10-10

### New

- **Several panels at once.** Up to nine, each with its own zoom, levels and
  waterfall. **Mirror** shows the sweep in every panel; **Spans** gives each
  swept range a panel of its own, under an overview strip of the whole range.
- **Receiver corrections.** Learn the radio's own floor and spurs once, with
  the antenna off, and have them removed from every sweep.
- **Clock time in the History viewer.** Times read from the recording's start
  or as the clock time each line was captured.
- **What's new.** This window, after an update and from Menu → Application.

![Four ranges, each in a panel of its own](resources/whats-new/multi-panel-spans.png)

### Improved

- **Fit to ranges.** Zooms each Mirror panel onto a swept range.
- HackRF Pro is listed as supported, beside the HackRF One.

### Fixed

- The waterfall gets a row for every completed pass.
- The waterfall draws on Wayland.
- New panels start with the waterfall's history.
- Prompts stay in the main window; on macOS, file dialogs open as sheets on it.
- The History viewer's waterfall stays within the recording.

## [0.1.0] - 2026-09-13

The first release.

- Sweeps ranges far wider than the radio sees at once, stitched into one
  picture: a live spectrum with hold and average traces, and a waterfall that
  keeps full detail when zoomed.
- Several ranges in one sweep, with 12 built-in presets.
- Band-plan and channel labels, markers, and automatic signal detection.
- Every run recorded; play it back in the History viewer.
- Antennas per connector, switched by band on two-input radios.
- HackRF One, bladeRF, RTL-SDR and Fobos SDR.

![The main window](resources/whats-new/0.1.0-main-window.png)

[0.2.0]: https://github.com/aurimasniekis/sweeppp/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/aurimasniekis/sweeppp/releases/tag/v0.1.0

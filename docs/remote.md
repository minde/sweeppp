# Remote scanning: a field node and a desktop elsewhere

This fork of Sweep++ adds a **remote mode**. A small computer sits next to the
antenna and the SDR, runs the sweep there, and sends only the finished spectrum
to Sweep++ on your laptop. The connection can be slow (4G, Starlink). The live
spectrum, waterfall, markers, band labels and detections all work as if the
radio were plugged into the laptop.

This page covers what it is, why it is built this way, how to set it up, and
every code change made for it.

- [1. The problem](#1-the-problem)
- [2. The idea: send the spectrum, not the samples](#2-the-idea-send-the-spectrum-not-the-samples)
- [3. How it fits together](#3-how-it-fits-together)
- [4. Try it on one machine first](#4-try-it-on-one-machine-first)
- [5. Field setup](#5-field-setup)
  - [5.1 Hardware](#51-hardware)
  - [5.2 Network: use a VPN](#52-network-use-a-vpn)
  - [5.3 Build Sweep++ on the node (Ubuntu)](#53-build-sweep-on-the-node-ubuntu)
  - [5.4 Radio permissions](#54-radio-permissions)
  - [5.5 Run the node as a service](#55-run-the-node-as-a-service)
  - [5.6 Connect from the desktop](#56-connect-from-the-desktop)
- [6. Using it](#6-using-it)
- [7. Bandwidth](#7-bandwidth)
- [8. What happens when the link drops](#8-what-happens-when-the-link-drops)
- [9. Security](#9-security)
- [10. Command reference](#10-command-reference)
- [11. Protocol specification](#11-protocol-specification)
- [12. What was changed in the code, and why](#12-what-was-changed-in-the-code-and-why)
- [13. Testing that was done](#13-testing-that-was-done)
- [14. Limitations and ideas for later](#14-limitations-and-ideas-for-later)

---

## 1. The problem

The setup:

```
 [antenna] -- [HackRF] -- [mini PC] -- [4G router or Starlink] ~~~ internet ~~~ [laptop, somewhere else]
```

You want to sit at the laptop and see what the remote antenna hears: the
spectrum, the waterfall, a scan from 70 MHz to 6 GHz. You also want to change
the range or gains while you watch.

The obvious approaches fail on a slow link:

| Approach | Why it fails |
|---|---|
| **Remote desktop** (VNC, RDP, ...) to the mini PC | A waterfall is a constantly changing full-screen image, which is the worst case for screen compression. It is sluggish even on a good link and unusable on a weak one. |
| **Stream raw IQ** to the laptop (SoapyRemote, rtl_tcp, a "network SDR") | See the numbers below. |

Raw IQ is far too much data:

| Stream | Data rate |
|---|---|
| HackRF at 20 MS/s, 8-bit I + 8-bit Q | **40 MB/s ≈ 320 Mbit/s** |
| HackRF at its 2 MS/s minimum | 4 MB/s ≈ 32 Mbit/s |
| A typical 4G uplink | 1–20 Mbit/s, often less |
| A Starlink uplink | 5–30 Mbit/s |

Even the minimum rate does not fit. A wideband sweep also retunes the radio
hundreds of times per pass. Doing that across the internet, with its latency,
would make each pass crawl.

## 2. The idea: send the spectrum, not the samples

Sweep++ already turns IQ into spectrum in stages:

```
IQ samples -> FFT pipeline -> sweep engine (stitches steps into one grid) -> display
```

What reaches the display is small: one number per frequency bin, a few
thousand bins per sweep line. Remote mode cuts the chain after the sweep
engine:

```
 ┌──────────── field node (mini PC) ───────────┐             ┌──────── desktop (laptop) ────────┐
 │ HackRF -> pipeline -> sweep engine -> frames │ ==network=> │ frames -> spectrum, waterfall... │
 │                                    \-> .sweeps recording   │                                  │
 └──────────────────────────────────────────────┘ <=controls= └──────────────────────────────────┘
```

- The **node** runs the same pipeline and sweep engine as the desktop app, so
  the code is the same and so are the results. It records everything it
  measures to disk, whether or not anyone is watching.
- The **desktop** receives finished frames and publishes them on the same
  internal bus a local radio's frames use. Nothing downstream can tell the
  difference.
- **Control** (range, gains, resolution, start and stop) travels the other way
  as small text messages.

Three techniques keep the link light (see [section 7](#7-bandwidth) for
measured numbers):

1. **1 byte per bin.** Levels are quantised to 0.5 dB steps, the same encoding
   `.sweeps` recordings use. The radios have 50–70 dB of useful range and a
   byte covers 127.5 dB, so no precision that matters is lost.
2. **Reduction to the width you choose.** A 6 GHz sweep at 200 kHz RBW is about
   45,000 bins. The node reduces it to a width you pick (4,096 by default) by
   keeping the **peak** of each group of bins. A narrow carrier survives; an
   average would bury it in the noise beside it.
3. **Send only what changed.** During a slow wide sweep only the part just
   swept changes between updates, so the node sends only that slice (a
   *patch*). A full frame (a *keyframe*) goes out every 4 seconds, or when the
   grid changes. Frames are optionally compressed with zlib as well.

The node also never queues frames for a slow link. The desktop acknowledges
each frame it receives, and the node keeps at most 3 frames unacknowledged. If
the link cannot keep up, older frames are skipped and you always see the newest
one. What you see is never more than a few frames plus one round trip old,
however much buffering the modem or the network has (see
[section 7](#7-bandwidth) for the measurement).

## 3. How it fits together

```mermaid
flowchart LR
    subgraph node["Field node: sweeppp-cli serve"]
        radio["HackRF"] --> pipe["Pipeline (FFT)"] --> eng["SweepEngine"] --> bus{{"display bus"}}
        bus --> rec["SessionRecorder<br/>.sweeps files, hourly"]
        bus --> tap["Tap: newest frame + newest completed pass"]
        tap --> sender["Sender: reduce, quantise,<br/>patch/keyframe, deflate"]
        ctl["Control handler"] -->|run / stop / set| eng
    end
    sender == "TCP: frames, state, telemetry" ==> rdev
    rdev == "TCP: hello, run, set, stream prefs" ==> ctl
    subgraph desk["Desktop: sweeppp"]
        rdev["RemoteDevice<br/>(the 'remote' radio driver)"] --> dbus{{"display bus"}}
        dbus --> ui["Spectrum, waterfall,<br/>markers, plugins"]
        dbus --> drec["Local .sweeps copy"]
        app["AppState"] -->|Start/Stop, plan, gains| rdev
    end
```

On the desktop, the node shows up as a **radio** with the driver name
`remote`. It describes the node's real radio: its frequency range, its sample
rates, and every setting the device panel shows (gains, bias-T, bandwidth).
The device panel, sweep planner and profiles therefore work unchanged. The
difference is that it does not produce IQ. When you press Start, the app
forwards the run to the node instead of starting its local pipeline.

## 4. Try it on one machine first

You can try the whole thing on one computer before going to the field. You
need the `sweeppp-cli` and `sweeppp` binaries from this fork.

**Terminal 1: a node with the synthetic test radio** (or `--device hackrf` if
one is plugged in):

```sh
sweeppp-cli serve --device synthetic --listen 127.0.0.1 --token test --autostart \
    --start 88M --stop 108M --rbw 50k --no-state
```

`--listen 127.0.0.1` keeps this trial to the one machine. Without it a node
that has a token accepts clients from the network, and `test` is not a token
to do that with.

**Terminal 2: watch what the node sends**, without the GUI:

```sh
sweeppp-cli watch test@127.0.0.1 --duration 10
```

```
connected: Synthetic signal generator @ 127.0.0.1  node running
pass   6701  88 MHz - 108 MHz  601 bins (100% measured)  peak -12.5 dBFS @ 88.92 MHz  frames 16  Downlink 2.9 kB/s ...
```

**Or in the desktop app:**

1. Open Sweep++. Click the device button at the top left, then **Connect to
   network device...**.
2. **Type:** *Sweep++ node*. **Name:** anything. **Address:**
   `test@127.0.0.1`.
3. Click **Connect**, then **Start**. The node is already sweeping, so Start
   joins its run.

## 5. Field setup

### 5.1 Hardware

- **Mini PC.** Any x86-64 Linux machine with a free USB 2.0 port. A HackRF
  sweep keeps a few cores busy, so a recent quad-core Intel N100-class box is
  comfortable. Give it a few hundred GB of disk if you record for days (see
  [section 7](#7-bandwidth)).
- **SDR.** Anything Sweep++ supports. This guide uses a HackRF One or Pro.
- **Router.** 4G or Starlink. The node only makes or accepts one TCP
  connection, so nothing special is needed. You will not be able to reach the
  node directly from the internet, though; see the next section.

### 5.2 Network: use a VPN

4G and Starlink connections are almost always behind **CGNAT**. The mini PC
gets no public address, and nothing on the internet can connect to it. Port
forwarding does not help, because the router has no public address either.

The fix is a mesh VPN. **[Tailscale](https://tailscale.com)** is the easiest
(WireGuard or ZeroTier work too):

```sh
# on the node AND on the laptop
curl -fsSL https://tailscale.com/install.sh | sh
sudo tailscale up
tailscale ip -4          # on the node: e.g. 100.101.102.103
```

Both machines then reach each other on stable `100.x.y.z` addresses through
CGNAT, encrypted, with nothing exposed to the public internet. Make the node
listen on its Tailscale address, or on `0.0.0.0` with a firewall that only
allows the `tailscale0` interface.

> The Sweep++ link itself is **not encrypted**. The token stops strangers from
> driving your radio, but anyone on the path could read the traffic. Run it
> inside a VPN; see [section 9](#9-security).

### 5.3 Build Sweep++ on the node (Ubuntu)

There is no prebuilt package of this fork, so build it on the node. Any Linux
with GCC 14 or newer will do, because the code uses C++23; the
[quick start](quickstart.md) has the package lists for Debian, Ubuntu and
Arch. The commands below are for Ubuntu 24.04, whose default compiler is
older, so they install GCC 14 beside it:

```sh
sudo apt update
sudo apt install git build-essential g++-14 cmake ninja-build pkg-config \
                 libfftw3-dev libhackrf-dev libusb-1.0-0-dev zlib1g-dev
#   add librtlsdr-dev for an RTL-SDR, libbladerf-dev for a bladeRF

sudo mkdir -p /opt/sweeppp && sudo chown "$USER" /opt/sweeppp
git clone https://github.com/minde/sweeppp.git /opt/sweeppp
cd /opt/sweeppp

CC=gcc-14 CXX=g++-14 cmake --preset headless \
    -DSWEEPPP_WITH_BLADERF=OFF -DSWEEPPP_WITH_RTLSDR=OFF \
    -DSWEEPPP_WITH_PLUTO=OFF -DSWEEPPP_WITH_FOBOS=OFF \
    -DSWEEPPP_WITH_UPDATE_CHECK=OFF
cmake --build --preset headless

./build/headless/dist/sweeppp-cli info --device hackrf   # should list the radio
```

- **`headless`** builds no GUI, so no GTK, GLFW or OpenGL is needed on the
  node.
- The node keeps its settings in `~/.config/sweeppp`.
- Turn the `SWEEPPP_WITH_*` options back on for radios you actually have.
- The binary runs from the build tree. It finds its plugins next to itself, so
  there is nothing to install.

### 5.4 Radio permissions

The node must be able to open the radio without root. On Ubuntu the
`libhackrf0` package installs a udev rule that gives the device to the
`plugdev` group:

```sh
sudo usermod -aG plugdev "$USER"     # then log out and in, or reboot
```

Check with `sweeppp-cli info --device hackrf`. If it says it cannot open the
device, the permissions are wrong. Also run `hackrf_info` and confirm the
firmware is current.

### 5.4a Check the whole machine: `sweeppp-cli doctor`

Before you leave the site, and whenever something looks wrong, run:

```sh
sudo systemctl stop sweeppp-node        # doctor needs the radio to itself
/opt/sweeppp/build/headless/dist/sweeppp-cli doctor --start 70M --stop 6G --rbw 200k \
    --record-dir /var/lib/sweeppp/recordings
sudo systemctl start sweeppp-node
```

It runs a real node on the radio for a few seconds (two whole passes of the
range you give it) and checks, in the order things fail in the field:

| Check | Looks at | A warning means |
|---|---|---|
| protocol, compression, FFT | the build | laptop and node must be the same build; without zlib or FFTW, more data or more CPU |
| node, service | port 7332, systemd | a node already holds the radio (stop it for the test); whether the service is installed and running |
| radio | opening it | not plugged in, no permission (with the fix), or busy in another program |
| USB | the link speed the radio reports | a slow port, a bad cable or a hub |
| samples, loss | samples actually arriving | USB or CPU not keeping up (for a fixed tune; a sweep is judged by coverage) |
| coverage | how much of each pass was measured | the CPU cannot process every step: raise RBW, narrow the range |
| overload | clipping and the strongest signal | something strong nearby, usually your own 4G router or Starlink: move the antenna, amp off, lower gains |
| clock | NTP sync | recording timestamps and `watch` age will be wrong |
| disk | free space, writable | little room: set `--record-keep` |
| temperature | the hottest sensor | too hot: heat brings USB dropouts and drift |
| tailscale | `tailscale ip` | not installed or not connected; shows the address to connect to |

It exits 0 if nothing failed, so it also works in a script. Use
`--device hackrf:<serial>` to pick a radio when several are plugged in; `-v`
shows the plugins' log lines too.

### 5.5 Run the node as a service

The node should start at boot and come back after a crash, a radio replug or a
power cut. Unit and settings files are in `packaging/systemd/`:

```sh
cd /opt/sweeppp
sudo cp packaging/systemd/sweeppp-node.service /etc/systemd/system/
sudo cp packaging/systemd/sweeppp-node.env /etc/default/sweeppp-node
sudoedit /etc/systemd/system/sweeppp-node.service   # set User= to your user
sudoedit /etc/default/sweeppp-node                  # token, listen address, range

sudo mkdir -p /var/lib/sweeppp/recordings
sudo chown "$USER" /var/lib/sweeppp/recordings

sudo systemctl daemon-reload
sudo systemctl enable --now sweeppp-node
journalctl -u sweeppp-node -f
```

The settings in `/etc/default/sweeppp-node`:

| Variable | Meaning |
|---|---|
| `SWEEPPP_CLI` | Path to `sweeppp-cli` (`/opt/sweeppp/build/headless/dist/sweeppp-cli`). |
| `SWEEPPP_DEVICE` | `hackrf`, `hackrf:<serial>`, `rtlsdr`, ... |
| `SWEEPPP_LISTEN` | Address to listen on. Your Tailscale IP, or `0.0.0.0`. |
| `SWEEPPP_PORT` | Default `7332`. |
| `SWEEPPP_TOKEN` | The shared secret. Generate one with `openssl rand -hex 16`. |
| `SWEEPPP_RECORD_DIR` | Where recordings go. |
| `SWEEPPP_EXTRA_ARGS` | Anything else for `serve`: range, RBW, gains (`-p lna_gain=24`), `--record-rotate`, `--record-keep 200G`, ... |

**Which sweep runs at boot?**

- If `SWEEPPP_EXTRA_ARGS` contains `--start`/`--stop`, the node sweeps that
  range at every boot.
- To watch several bands and skip what lies between them, give `--range` once
  per band instead:
  `--range 850M-940M --range 2.0G-2.5G --range 5.0G-5.4G`.
- If not, it resumes the run the desktop last gave it, which it keeps in
  `~/.config/sweeppp/remote-server.toml`.

Leave out `--start`/`--stop` and `--range` if you want changes made from the
desktop to survive a reboot.

### 5.6 Connect from the desktop

In Sweep++ on the laptop, click the **device button**, then **Connect to
network device...**:

| Field | Value |
|---|---|
| Type | **Sweep++ node** |
| Name | e.g. `Roof node` |
| Address | `TOKEN@100.101.102.103` (the port defaults to 7332; add `:port` if you changed it) |

**Connect** saves it under *Network* in the device list, so later you just
click it. To check a link from a terminal instead:

```sh
sweeppp-cli watch TOKEN@100.101.102.103
```

## 6. Using it

Once connected, the app behaves as it does with a local radio. The differences
are listed here.

**Start**

- If the node is **already running the same sweep** (for example, it started
  at boot), Start **joins** it. The node keeps sweeping and keeps recording to
  the same file.
- Otherwise Start **sends your sweep** (range, RBW, analysis settings, radio
  settings) to the node, which restarts with it.
- When you connect to a node that is already running, the app first shows the
  node's range and settings rather than your last local ones. Pressing Start
  therefore joins rather than replaces.

**Changing things while running.** Dragging a new range, changing RBW or
averaging, or switching between sweep and fixed tune makes the app send the
new run to the node. That is the same "restart acquisition" a local radio
does. Gains and other radio settings are applied on the node straight away.

**Stop** stops the node's sweep, and its recording file is closed.

**Closing the app, switching radios, or losing the link does not stop the
node.** It keeps sweeping and recording. Only an explicit Stop stops it. This
is deliberate: a field node should not go quiet because your laptop went to
sleep.

**Several people on one node.** One client is the **controller**: it sets the
range and the radio's settings, and starts and stops the node. Any number of
others (8 by default, `--max-viewers`) can connect as **viewers**. A viewer gets
the same spectrum and can change nothing on the node.

- **Connecting as a viewer.** In **Connect to network device**, tick
  **Read-only**. The saved address then starts with `watch:` instead of `tcp:`,
  and you can type it that way too: `watch:TOKEN@100.101.102.103`.
  `sweeppp-cli watch` always connects as a viewer.
- **What a viewer sees.** The controller's range, resolution and corrections,
  followed as they change. The radio's settings are shown greyed out. The
  device panel's **Role** line says `viewer, read-only`; the controller's says
  how many viewers are connected.
- **What a viewer can still set.** Its own "Remote link" settings below, its
  zoom, its own display and its own local recording. Start and Stop start and
  stop the stream to that viewer only.
- **A second controller takes over** from the first. The first is not dropped:
  it is told, turns read-only and keeps watching, and it stays a viewer if its
  link drops and reconnects. To take control back, connect again. Viewers are
  left connected throughout. (On a node started with `--max-viewers 0` there
  is no viewer to become: the first is shown out and does not reconnect.)
- **A token that can only watch.** Start the node with `--watch-token <secret>`
  as well as `--token`. Whoever connects with the watch token is a viewer,
  whether they tick Read-only or not. Without it, a viewer uses the node's own
  token, and read-only is a choice the client makes, not something the node
  enforces.

**Several nodes at once.** One Sweep++ window shows one node. To watch radios
in three places, run the application three times, each with a settings folder
of its own:

```sh
sweeppp --config-dir ~/.config/sweeppp-north &
sweeppp --config-dir ~/.config/sweeppp-harbour &
sweeppp --config-dir ~/.config/sweeppp-hill &
```

In each, the first time, **Connect to network device... → Sweep++ node** and
give that site's address and token. From then on each window reopens its own
node when started the same way.

- **Why a folder each.** The folder holds the node's address and token, the
  layout, the markers and the profiles. Three windows on one folder all read
  the same settings and the last one closed overwrites the others. The folder
  is created if it does not exist; name it after the site.
- **Telling them apart.** The window title carries the radio and the node's
  address (`HackRF Pro @ 100.101.102.103`), and the device panel's **Link**
  line says the same.
- **Each node is separate.** Its own controller, its own range and gains, its
  own recording on its own disk. Nothing set in one window reaches another
  node. One window per node may be the controller; open any of them
  **Read-only** if someone else is driving that site.
- **Recordings made on the desktop** go to the `sessions` folder inside each
  window's own settings folder, so they are separate per site as well.
- **Link usage adds up.** Each window has its own connection, so three nodes
  cost three times the figures in [Bandwidth](#7-bandwidth), on the desktop's
  side. Each node's own link carries only its own stream. On a weak link,
  lower **Update rate** and **Resolution** in the windows you are not looking
  at.
- **A node per site, not a radio per window.** Each site runs its own node
  (`sweeppp-cli serve`) with its own token; do not point two nodes at one
  radio.
- **Without the application.** `sweeppp-cli watch TOKEN@NODE` in three
  terminals prints each site's passes and strongest signal, read-only, and is
  the quickest check that all three are up.

What separate windows do not give is one site compared with another: the same
band from three places on one frequency axis, or one list of detections for
all of them. The application holds one radio at a time, so that is not
something a setting turns on.

A launcher per site saves typing. On Linux, as
`~/.local/share/applications/sweeppp-north.desktop`:

```ini
[Desktop Entry]
Type=Application
Name=Sweep++ North
Exec=sh -c 'exec sweeppp --config-dir "$HOME/.config/sweeppp-north"'
```

**Device panel → "Remote link".** These settings are local to the laptop and
control what the node sends you:

| Setting | Default | What it does |
|---|---|---|
| Update rate | 5 Hz | The most frames per second the node sends. Completed passes always take priority, so the waterfall keeps every line it can. |
| Resolution | 4096 bins | The most bins per frame, for the overview and for the zoom detail each. Wider grids are reduced by peak. |
| Compress | on | zlib-compress each frame. Greyed out if either end was built without zlib. |
| Show sweep progress | on | Send the sweep as it draws in. **Off** sends only completed passes, which uses the least bandwidth on a slow, wide sweep. |

**Zooming in shows real detail.** The node sends the whole span reduced to
the link resolution, plus, while you are zoomed in, the part on screen at up to
the node's own resolution. The desktop lays the two together:

- A 70 MHz – 6 GHz sweep at 200 kHz RBW has about 45,000 bins on the node. At
  4096 bins, the overview is one bin per 1.5 MHz. Zoom into 2.4 – 2.5 GHz and
  that window comes at the node's 133 kHz bins, while the rest stays at
  overview resolution.
- Each panel has a window of its own, so two panels on bands far apart are
  both sharp and nothing is spent on what lies between them. Panels whose
  ranges overlap share one. The node serves four windows; with more panels
  than that on separate ranges, the two nearest share one.
- The windows are sent once the view holds still for 0.3 s, so a pan or a
  zoom does not flood the link.
- Each window costs one more frame per update, up to the resolution setting
  in size, and only while zoomed in. Four zoomed panels on a weak link are
  four times that: lower **Resolution**, or close a panel.
- A node not yet updated serves one window, covering all the panels, as
  before.
- The grid the desktop publishes stays the same size whether you are zoomed
  or not (the node's resolution, at most 131,072 bins), so the waterfall does
  not reset when you zoom. Older waterfall lines keep the resolution they
  arrived with.

**Device panel → health readings.** These show the link and the node's state:

| Reading | Meaning |
|---|---|
| Link | `connected`, or `reconnecting: <reason>` (red). |
| Downlink | Bytes per second arriving from the node. |
| Round trip | Ping time to the node. |
| Node | `sweeping` / `fixed tune` / `stopped`. |
| Node sweep rate, Node pass coverage | How fast the node sweeps, and how much of each pass it actually measured. Low coverage means the node's CPU or USB cannot keep up. |
| Node drops | Samples the node lost. |
| Node recording | The file the node is writing, or `off`. |

**Messages from the node** (a run it refused, a lost or restored link, another
laptop taking over) appear as toasts.

**Recording happens on both ends.**

- The **node** records everything at up to `--record-bins` (8,192 by default)
  bins per line, a new file every hour, into `--record-dir`. This is the
  complete record. Copy files off with `scp`/`rsync` and open them in Sweep++
  (**History viewer**). Use `sweeppp-cli extract` on the node to cut out just
  a time and frequency range before copying.
- The **desktop** records what it was shown, at link resolution, exactly as it
  does with a local radio, and offers to save it when you stop.

**Calibration** (floor flattening and spur mask) is learned on the node, where
the radio is:

```sh
# on the node, antenna disconnected, same sample rate / gains you will sweep with
sudo systemctl stop sweeppp-node
/opt/sweeppp/build/headless/dist/sweeppp-cli calibrate --device hackrf --start 70M --stop 6G --sample-rate 20M
sudo systemctl start sweeppp-node
```

Then turn on **Flatten** and **Spur mask** in the desktop's Analysis panel; the
node applies its own calibration file. The desktop's **Learn** button does not
work for a remote node; it shows a message pointing here.

## 7. Bandwidth

Measured with this build:

| Setup | Grid on node | Sent | Link usage |
|---|---|---|---|
| HackRF Pro, 70 MHz – 6 GHz, RBW 200 kHz, defaults (5 Hz, 4096 bins, progress on) | 44,772 bins | 4,071 bins | **≈ 1.5 kB/s** (12 kbit/s) |
| Synthetic radio, 88 – 108 MHz, RBW 50 kHz, 5 Hz | 601 bins | 601 bins | ≈ 2.9 kB/s |

Rough guide for other settings: each frame costs about one byte per sent bin
for a keyframe, and much less for a patch. Compression saves another 30–60 %.

- **Worst case:** a narrow, fast sweep with progress on. Every update changes
  everything, so expect about `update rate × resolution × 0.6` bytes/s. For
  example, 10 Hz × 8192 bins ≈ 50 kB/s.
- **Weak link** (under 50 kbit/s): set the update rate to 1–2 Hz, the
  resolution to 2048, and turn progress off.
- **Good link:** raise the resolution to 16,384 or more and the update rate to
  10+ for a sharper, smoother picture.

**Disk on the node.** A recording line is up to `--record-bins` bytes,
compressed into tiles. A slow wide sweep (one pass every few seconds) writes
little, around tens of MB per hour. A fast narrow sweep writes one line per
pass: hundreds of passes per second can mean around 1 MB/s. Files rotate
hourly, and the recorder stops by itself if the disk falls below 512 MB free.
For a node left unattended, give it a budget, and it deletes its own oldest
files:

```sh
sweeppp-cli serve ... --record-dir /var/lib/sweeppp/recordings --record-keep 200G --record-keep-age 30d
```

Only files the node itself named (`sweeppp-<timestamp>.sweeps`) are deleted,
oldest first, and never the one being written.

## 8. What happens when the link drops

| Event | Behaviour |
|---|---|
| Link drops (modem reboot, satellite handover, tunnel) | Both ends notice within about 30 s through pings and TCP keepalive, or at once if the connection resets. The node **keeps sweeping and recording**. The desktop shows `Link: reconnecting` and a toast, and retries with backoff (1, 2, 4, 8, then every 15 s). |
| Link returns | The desktop reconnects, re-sends its link settings, and **re-joins** the node's run. A toast says so. |
| Node rebooted with nothing kept (`--no-state`) | After reconnecting, the desktop sees the node stopped and **re-sends the last run**, so you get your sweep back. |
| Desktop app closed or crashed | The node notices and keeps going. |
| A second desktop connects with the right token | It **takes over**, and the first is disconnected. The usual reason for a "second" connection on a flaky link is the first one being half-dead, so refusing it would lock you out. |
| A send blocks on a dead link | Sends time out after 20 s, and the connection is dropped and re-established. |
| Radio stops delivering samples (USB hiccup, wedged firmware) | The node's **radio watchdog** notices after 20 s (`--watchdog`), tells the desktop, then closes, reopens and restarts the radio. It tries up to 3 times within 10 minutes. After that it exits with status 3, and systemd starts a fresh process. |
| Radio unplugged | Reopening fails, so the node exits (status 3). systemd retries every 5 s, never giving up. Each try fails until the radio is back, then the node resumes the kept run. |
| Node hangs (stuck inside a driver call) | The node sends systemd a heartbeat from its main loop. If the heartbeat stops for 60 s, systemd kills it and starts it again. |
| Node crashed | With the systemd unit: restarted after 5 s, resuming the kept run. |

## 9. Security

- **Token.** Every client must present the node's token. A wrong token is
  refused at once. The token is compared in constant time.
- **Watch token.** `--watch-token` is a second token that gives the stream and
  no control. The node enforces it: `run`, `stop` and `set` from that
  connection are ignored. It must differ from `--token`, and needs `--token`
  set on any non-loopback listener.
- **No token on an open listener is refused.** `serve` will not listen beyond
  loopback without `--token`, unless you explicitly add `--allow-no-token`.
- **A token opens the node to the network.** With `--token` and no
  `--listen`, the node listens on every interface, which on a field node
  includes the 4G or Starlink side as well as the VPN. It says so when it
  starts. To keep it to the VPN, give `--listen` the VPN address.
- **No encryption.** Frames and the token travel in clear text, so run the link
  inside Tailscale/WireGuard. Do not expose port 7332 to the internet.
- **Where the token is stored.** The desktop keeps the address, token included,
  in its settings file (`~/.config/sweeppp/settings.toml`, under network
  devices).
- **What a controller can do.** Change the sweep, the analysis settings and the
  radio's settings (including bias-T), and start and stop the node. It cannot
  read or delete files, or run commands.

## 10. Command reference

### `sweeppp-cli serve`

```
sweeppp-cli serve [options]
```

| Option | Default | Meaning |
|---|---|---|
| `--device <spec>` | `synthetic` | The radio: `hackrf`, `hackrf:<serial>`, `rtlsdr`, ... |
| `--listen <addr>` | `0.0.0.0` with a token, `127.0.0.1` without | Address to listen on. `0.0.0.0` means every interface. Left out, a node with a `--token` accepts clients on every network the machine is on, and a node without one only from the machine itself. Give a VPN address to keep it to that network. |
| `--port <n>` | `7332` | TCP port. |
| `--token <secret>` | none | Required from clients. Mandatory unless listening on loopback. Giving one is also what opens the node to the network when `--listen` is left out. |
| `--allow-no-token` | | Listen beyond loopback without a token anyway. |
| `--watch-token <secret>` | none | A second token whose holder can only watch. |
| `--max-viewers <n>` | `8` | Read-only clients served at once; a further one is refused. `0` takes none. |
| `--autostart` | off | Start sweeping at launch instead of waiting for a client. |
| `--watchdog <time>` | `20s` | Reopen the radio after this long without samples; `0` turns it off. If reopening keeps failing, exit with status 3. |
| `--start`, `--stop`, `--range`, `--rbw`, `--sample-rate`, `--average`, `--window`, `--fft-size`, `-p key=value`, `--no-dc-removal`, `--flatten`, `--spur-mask` | | The run to start with (same meaning as for `sweep`). With `--start`/`--stop` or `--range` this overrides the kept run. `--range` can be repeated for several ranges. |
| `--fft-backend <name>` | best available | `fftw`, `pocketfft`, ... |
| `--record-dir <dir>` | none | Record every run there as `.sweeps` files. |
| `--record-rotate <time>` | `1h` | Start a new file this often; `0` means never. |
| `--record-bins <n>` | `8192` | Bins per recorded line. |
| `--record-keep <size>` | keep all | Delete the oldest recordings once the node's files add up to more than this, e.g. `200G`. Checked every minute. |
| `--record-keep-age <time>` | keep all | Delete recordings older than this, e.g. `30d`. |
| `--state-file <file>` | `<config>/remote-server.toml` | Where the last run is kept between restarts. |
| `--no-state` | | Keep nothing between restarts. |
| `-v`, `-q` | | More or less logging. |

Examples:

```sh
# Field node on Tailscale: HackRF, 70 MHz-6 GHz at boot, recording everything
sweeppp-cli serve --device hackrf --listen 100.101.102.103 --token "$(cat ~/.sweeppp-token)" \
    --autostart --start 70M --stop 6G --rbw 200k -p lna_gain=24 -p vga_gain=20 \
    --record-dir /var/lib/sweeppp/recordings

# Waits for a desktop to tell it what to do; remembers it across reboots
sweeppp-cli serve --device hackrf --token s3cret
```

### `sweeppp-cli watch`

```
sweeppp-cli watch [token@]host[:port] [--duration <time>] [--token <secret>]
```

Connects as a viewer, joins the node's run, and prints one line per completed pass: range,
bins, how much was measured, the strongest signal, the pass's **age** on
arrival (how far behind live you are; needs both clocks in sync, which NTP
does), and the link rate. It
leaves the node exactly as it found it, and does not disconnect a desktop that
is controlling it. Use it to check a link, or the node itself, without the
desktop. It needs a node that knows about viewers (protocol 3); an older node
refuses it.

### `sweeppp-cli doctor`

```
sweeppp-cli doctor [--device <spec>] [--start <f> --stop <f> --rbw <f>] [--record-dir <dir>] [--duration <time>] [--port <n>]
```

Checks the machine as a field node; see [5.4a](#54a-check-the-whole-machine-sweeppp-cli-doctor).
Without `--device` it tests the one radio it finds. Exits 1 if any check
failed.

### Desktop

The node appears as a radio with driver `remote` and id `tcp:[token@]host[:port]`,
added through **Connect to network device... → Sweep++ node**. A profile saved
while connected to a node reopens that node.

## 11. Protocol specification

Plain TCP, little-endian, protocol version **2**. Every message is:

```
u32  payloadBytes      at most 64 MiB
u16  type
u16  reserved          0
u8[payloadBytes]       payload
```

Control messages carry a **TOML document** as UTF-8 text. That is the same
format as Sweep++'s settings files, so a run sent over the wire is literally
a profile, and no extra schema or JSON dependency is needed. Frames are
binary.

| Type | # | Direction | Payload |
|---|---|---|---|
| Hello | 1 | C → S | `protocol`, `token`, `client`, `role` (`control` or `watch`; `control` if absent) |
| Welcome | 2 | S → C | `role` (the one given), `device` (info table), `parameters` (array of parameter descriptions), `sample_rates`, `rx_ports`, `retune_settle`, `delivery_samples`, `native_format`, `compression`, `server`, `fft_backend` |
| Reject | 3 | S → C | `reason`; the server closes the connection |
| Control | 4 | C → S | `op` plus arguments (below) |
| State | 5 | S → C | `running`, `sweeping`, `error`, `profile` (the effective run as a profile table), `values` (current radio settings), `selected_rx_port`, `recording` |
| Frame | 6 | S → C | binary, below |
| Config | 7 | S → C | an acquisition config (centre, span, sample rate, FFT size, window, RBW, gains, ...) and its `generation` |
| Telemetry | 8 | S → C | about 1 Hz: `running`, `measured_sps`, `drop_fraction`, `processed_fraction`, `passes`, `sweep_rate`, `coverage`, `predicted_pass_seconds`, `recording`, `recorded_bytes`, `health`, `viewers`, `controller` |
| Ping / Pong | 9 / 10 | both | empty; each side pings every 5 s |
| Notice | 11 | S → C | `level` (`error`/`warning`/`info`), `message` |
| Ack | 12 | C → S | empty; one per overview Frame received (flow control, below) |

**Handshake.** The client sends Hello. The server answers Reject, or Welcome
followed by State. Anything else within 10 s closes the connection.

**Takeover.** When a controller connects and there is one already, the node
sends the earlier one a second Welcome with `role = "watch"`, a warning Notice
and the State, and treats it as a viewer from then on. A client that receives
a Welcome mid-stream adopts the role in it. On a node that takes no viewers
the earlier controller is sent a Reject and closed, and a client that gets a
Reject mid-stream stops reconnecting.

**Roles and versions.** The protocol is at version 3, which added roles. A node
serves versions 2 and 3; a version 2 client is a controller. A controller sends
2 in its Hello, since it uses nothing newer, so a new desktop still drives an
older node. A viewer sends 3, and an older node refuses it rather than letting
it displace the controller. A viewer may send `attach`, `detach` and `stream`.
`run`, `stop` and `set` from a viewer get a warning Notice and the State again.
After a controller's `run`, `stop` or `set`, every client is sent the State.

**Control operations:**

| `op` | Arguments | Effect |
|---|---|---|
| `run` | `profile` (a full Sweep++ profile table) | Stop, apply the plan, analysis settings, corrections and radio settings, start, and stream to this client. The run is kept in the state file. |
| `attach` | | Stream the current run to this client without changing it. |
| `detach` | | Stop streaming to this client; the node keeps running. |
| `stop` | | Stop the node's run. |
| `set` | `key`, `value` | Set one radio setting. A setting that needs a stopped stream cycles the run. `sample_rate` on a sweep updates the plan. |
| `stream` | `max_fps`, `max_bins`, `compress`, `partials`, `views`, `view_from`, `view_to` | This client's frame preferences. `views` is the windows on screen, a list of `[from, to]` pairs in Hz, at most four; the node joins overlapping ones, and the nearest when there are more. `view_from`/`view_to` is one window, read when `views` is absent; a client sends both, the pair covering all its windows, so a node from before `views` still serves it. No window, or zero width, means none. |

**Frame payload:**

```
u32  configGeneration   which Config message describes it
u64  sequence           the node's frame sequence
u64  wallTimeNs         when it was measured (Unix epoch)
u64  sweepPass
u32  sweepStep
u8   flags              bit 0 passComplete, bit 1 keyframe, bit 2 detail, bit 3 hasDetail,
                        bits 4-7: on a detail frame, which window (0-3); on an overview
                        with hasDetail, a bit per window that has detail (none set,
                        from an older node, means window 0)
f64  startHz            first bin of the (reduced) grid
f64  binWidthHz         bin spacing of the (reduced) grid
f64  sourceBinWidthHz   bin spacing on the node before reduction
u32  averageCount
f32  clippedFraction
f32  originDb           level of byte value 0 + 0.5 dB steps
u32  gridBins           size of the whole grid
u32  patchOffset        first bin this frame carries (0 for a keyframe)
u32  count              bins carried
u8   encoding           0 raw, 1 delta + deflate
u32  dataBytes
u8[dataBytes]           levels
```

- **Level bytes.** Byte `0` means "never measured". Byte `n ≥ 1` means
  `originDb + 0.5 × n` dB (dBFS). These are the `.sweeps` tile semantics.
- **Delta + deflate.** Each byte is replaced by its difference from the
  previous one (mod 256), then zlib-deflated. Noise floors differ by a step or
  two between neighbours, which compresses well.
- **Keyframe or patch.** A keyframe replaces the client's grid. A patch
  overwrites `count` bins starting at `patchOffset`, and applies only if the
  client's grid matches the patch's `gridBins`, `startHz`, `binWidthHz` and
  `configGeneration`. Otherwise it is ignored until the next keyframe. TCP is
  reliable and in order, so patches never arrive out of sequence. The node
  quantises patches against the keyframe's origin, so bytes mean the same
  thing across the chain.
- **What the node sends, and when.** A sender thread per client holds only the
  newest frame and the newest completed pass. At most `max_fps` times a
  second it sends an unsent completed pass first, otherwise the newest frame.
  Partial frames go out only if `partials` is on (fixed tune frames always
  count). If nothing changed since the last frame, nothing is sent.
- **Zoom detail.** When the client has a view narrower than 90 % of the span,
  and cutting it from the node's spectrum gives finer bins than the overview,
  the node sends a **detail** frame (flag bit 2) just before each overview
  frame. Both are cut from the same spectrum. The detail frame carries the
  window at up to `max_bins`, with its own grid and its own keyframe/patch
  shadow. It is not acknowledged and not counted in the window. The overview
  that follows has **hasDetail** (bit 3) set. The client then publishes a grid
  at `sourceBinWidthHz` (capped at 131,072 bins over the span): the overview
  is upsampled by repetition, and the detail is laid over the bins it fully
  covers. Each published bin is the peak of the received bins it overlaps.
  Without hasDetail the client drops the detail and shows the overview alone.
- **Several zoom windows.** A client with panels on different parts of the
  span sends a window for each in `views`, and the node keeps a detail grid
  per window, up to four, each at up to `max_bins`. A detail frame says which
  window it is in the upper bits of the flags, and the overview says which
  windows have detail, so the client lays over exactly those and drops one the
  node has stopped sending. The bits were zero before, which reads as the
  first window: no protocol version changed, and an old client or an old node
  on either end gets the single window it always had.
- **Flow control.** The client sends an Ack for every Frame as soon as it
  arrives. The node keeps at most `kFramesInFlight` = 3 frames
  unacknowledged. While the window is full it sends nothing, and when an Ack
  frees a slot it picks whatever is newest *then*. Socket limits alone
  (`TCP_NOTSENT_LOWAT`, also set, at about 16 KiB) cannot do this: the kernel
  buffers at both ends and a 4G modem's deep queue absorb frames, and at
  4 kB/s a few tens of kilobytes is ten seconds of the past. Counting Acks
  bounds the lag end to end, whatever the path buffers.

## 12. What was changed in the code, and why

The work is on the **`main`** branch (merged from `feat/remote` and `feat/remote-field`) of
[github.com/minde/sweeppp](https://github.com/minde/sweeppp), a fork of
[aurimasniekis/sweeppp](https://github.com/aurimasniekis/sweeppp) based on
upstream `main` after v0.2.0. Upstream had already planned for this:

- `sweeppp-cli serve` existed with `--listen/--port/--token` "accepted but
  unused".
- The network-device list said "A Sweep++ server is the next row".
- The `.sweeps` format reserves a `Telemetry` record "for the streaming
  protocol".

This fork fills in those gaps, following the code's existing patterns.

### New files

| File | What it is |
|---|---|
| `lib/libsweeppp/include/sweeppp/remote/RemoteProtocol.hpp`, `src/remote/RemoteProtocol.cpp` | The wire protocol: message framing, `Connection` (a blocking TCP socket with read deadlines, a send mutex, keepalive, send timeout and the unsent-bytes cap), `Listener`, endpoint parsing (`token@host:port`, IPv6), frame reduction (peak-keeping), quantisation, frame encode/decode (raw or delta+deflate, keyframe or patch), and TOML forms of the device info, parameters, receive ports and acquisition config. |
| `lib/libsweeppp/include/sweeppp/remote/RemoteServer.hpp`, `src/remote/RemoteServer.cpp` | The node. It owns the radio, `Pipeline` and `SweepEngine`, wired as in the desktop's `AppState::start`. It also owns a `Tap` on the display bus that keeps the newest frame and pass, one `Session` per client (a reader thread for handshake and control, a sender thread for frames, telemetry and pings), the recorder with hourly rotation and size/age retention, flow control by frame acknowledgements, and the kept-run state file. One controller is served at a time, and a newer one takes over; viewers are served alongside it, up to `maxViewers`. |
| `lib/libsweeppp/include/sweeppp/remote/RemoteDevice.hpp`, `src/remote/RemoteDevice.cpp` | The desktop side: an `ISdrDevice` named `remote`, plus its factory (`registerRemoteDriver()`). It describes the node's radio, forwards settings, adds the four "Remote link" settings, reports link health through `healthReadings()`, decodes frames (keeping the patched grid) and publishes them onto a `FrameBus`. A thread keeps the link up and reconnects with backoff, resuming the run afterwards. |
| `tests/test_remote.cpp` | Tests: endpoint parsing, peak reduction and cropping, frame round-trips (raw/compressed, keyframe/patch, refusing an out-of-bounds patch), profile ↔ table round-trip, and an end-to-end test: a real `Server` on loopback with the synthetic radio, a `RemoteDevice` connecting, a wrong token refused, frames arriving with the right range, a new run moving the stream, detach leaving the node running, and stop stopping it. |
| `packaging/systemd/sweeppp-node.service`, `sweeppp-node.env` | Runs the node at boot with restart-on-failure and a clean SIGINT stop (so recordings close with their index). |
| `docs/remote.md` | This document. |

### Changed files

| File | Change | Why |
|---|---|---|
| `lib/libsweeppp/include/sweeppp/profile/Profile.hpp`, `src/profile/Profile.cpp` | Added `Profile::fromTable()` and `Profile::toTable()`. `load()` now goes through `fromTable()`. | A "run" on the wire is a profile (plan, analysis, corrections, radio settings), and so is the node's kept state. Sharing the one parser means the desktop and the node cannot disagree about what a profile means. Behaviour of `load`/`save` is unchanged. |
| `lib/libsweeppp/CMakeLists.txt` | Added the three `src/remote/*.cpp` files. Optional `find_package(ZLIB)` defines `SWEEPPP_REMOTE_HAVE_ZLIB`. | zlib is optional: without it frames are sent uncompressed, at roughly twice the bytes. zlib is linked privately into `libsweeppp`, and nothing GPL-incompatible is added. |
| `bin/sweeppp-cli/src/main.cpp` | Implemented `serve` (was "not available yet"): builds `ServerOptions`, turns `--start/--stop/...` into an initial run, refuses a tokenless non-loopback listener, handles SIGINT/SIGTERM. Added `watch`, a terminal client that prints passes, their age and link stats. | The node is the CLI, so it inherits the plugin loading, logging, crash handler and config handling `sweep` and `record` already have. |
| `bin/sweeppp-cli/src/Options.hpp`, `Options.cpp` | New options `--record-dir`, `--record-rotate`, `--record-bins`, `--record-keep`, `--record-keep-age`, `--state-file`, `--no-state`, `--autostart`, `--allow-no-token`. New command `watch`. Help text updated. | |
| `bin/sweeppp/src/AppState.hpp`, `AppState.cpp` | **`initialise()`** registers the `remote` driver. **`remoteDevice()`** says whether the open device is a node. **`start()`** for a node configures the local engine (for the Analysis panel only, never started), then sends the run, or **attaches** if the node already runs the same one, and starts the local session copy. **`stop()`** sends Stop only if this client is active. **`releaseRemote()`** (detach without stopping) runs on close, device switch, adoption and quit. **`running()`** reflects the node. **`adoptDevice()`** points the node's frames at the display bus and shows the node's current run if it is already running. **`pollDeviceStartup()`** does not push saved settings onto a node that is already running. **`applyPipelineConfig()`** and **`setCorrectionSettings()`** re-send the run instead of touching the idle local pipeline. **`startLearning()`** refuses with directions to `sweeppp-cli calibrate`. **`pumpFrames()`** turns node notices into toasts. | The GUI's acquisition was built around a local pipeline. These are the points where a node must be driven differently. Everything after the display bus (traces, waterfall, markers, plugins, recording) is untouched. |
| `bin/sweeppp/src/MainWindowPanels.cpp` | A "Sweep++ node" row in the network-device kinds (driver `remote`, scheme `tcp:`). | This is the row upstream left a placeholder comment for. The connect dialog, the saved-devices list and reopening all come from the existing PlutoSDR network-device code. |
| `tests/CMakeLists.txt` | Adds `test_remote.cpp`. | |

### Field hardening (from branch `feat/remote-field`)

| Area | Change | Why |
|---|---|---|
| Radio watchdog (`RemoteServer`) | Watches the raw count of samples delivered. A running node that gets none for `--watchdog` seconds closes, reopens and restarts the radio (`recoverRadio()`), and tells clients. After 3 tries within 10 minutes, or a reopen that fails, `run()` returns with `watchdogTripped()` and the CLI exits with status 3. | A stalled radio does not crash anything: the sweep engine keeps publishing passes with every step unmeasured. So frames are no sign of life; samples are. A clean exit lets systemd start a fresh process, which also clears libusb state. |
| systemd integration | `READY=1` once listening and `WATCHDOG=1` from the main loop, sent as a datagram to `$NOTIFY_SOCKET` (no libsystemd dependency). Unit: `Type=notify`, `WatchdogSec=60`, `StartLimitIntervalSec=0`. | A node hung inside a driver call cannot help itself; systemd can kill it. An unattended node must never stop retrying. |
| `sweeppp-cli doctor` (`main.cpp`) | Runs a real `Server` on the radio for a few seconds and reads `Server::health()` (new). It also checks the clock, disk, temperature, Tailscale and the service. | One command that answers "is this box ready for the field?", testing the same code the node runs. |
| Settings from another radio | New `applyDeviceParameters()` (in `Profile`): saved radio settings the open radio does not declare are skipped quietly (logged at debug), not sent and warned about. The app's profile loading and the node's run, recovery and kept run all use it, and the node also drops such settings from its kept run. | Switching a node from the synthetic test radio to a HackRF used to bring along `emitters`, `noise_floor` and the like, with a warning each on every start. |
| Range fields stop at the radio's limits | The sweep editor clamps an edited range (typed, centre/span, or a preset) to the open radio's tuning range, with one info toast. A range wholly outside is dropped when there are others. | "1 MHz to 6.1 GHz" used to be accepted while typing and refused only at Start, with an error. |
| Zoom detail (protocol 2) | The client sends its visible window. The node adds a detail frame per update, at up to native resolution. The client composes a constant-size grid at the node's bin width. `resamplePeak()` is shared by both. | Zooming in used to show the overview's widened bins. A constant grid keeps the waterfall from resetting on every zoom. |

### Design decisions, briefly

- **The node is the desktop's own engine.** The CLI runs the same `Pipeline`
  and `SweepEngine` the GUI does, so the node's results match a local radio's.
- **Through the radio abstraction, not around it.** The node looks like a
  radio, so the device panel, planner, profiles and saved network devices
  needed no new UI. The link settings are ordinary radio settings and the
  link status is ordinary health readings, both drawn by existing generic
  panels.
- **Control as TOML profiles.** No new dependency and no second schema. The
  messages are readable in a packet dump.
- **Acknowledged frames, a window of 3.** This bounds the lag end to end,
  whatever buffering the path has. The bad-link test showed socket limits
  alone did not.
- **Latest-wins, never queue.** On a slow link fresh data matters more than
  complete data, and the node's own recording is the complete record.
- **The node keeps running; the desktop is a viewer and controller.** Only an
  explicit Stop stops it. Disconnects, crashes and closing the app do not.
- **Newest controller wins.** On a flaky link a stale half-open connection is
  more likely than an intruder holding the token. Viewers never displace
  anyone, so they are not subject to this.

## 13. Testing that was done

How to test a build before it goes to the field, in software and then on the
hardware, is in [testing.md](testing.md). What follows is what was done when
remote mode was written.

- **Unit and end-to-end tests:** `ctest --preset dev`, or
  `./build/dev/dist/sweeppp-tests -tc="remote*"`. All 278 tests in the suite
  pass, including the 5 new ones.
- **Real hardware:** a HackRF Pro (r1.2) node sweeping 70 MHz – 6 GHz at RBW
  200 kHz (44,772-bin grid, 833 steps) was watched over loopback with
  `sweeppp-cli watch`. Every pass arrived 100 % measured at 4,071 bins, using
  about 1.5 kB/s.
- **Ubuntu 24.04 build:** the exact commands in [5.3](#53-build-sweep-on-the-node-ubuntu)
  were run in a clean `ubuntu:24.04` container. The build succeeded, found
  the HackRF plugin and FFTW, and a node built there served a `watch` client.
- **Simulated bad link:** a throttling proxy between node and client, at
  4 kB/s with 400 ms latency and a modem-sized buffer, using a 70 MHz – 6 GHz
  sweep:
  - **Before flow control,** each pass arrived later than the one before:
    1.4 s old at first, 5.6 s after 30 s, and still growing.
  - **With Acks,** passes arrived steadily **0.55–0.75 s** old, about one
    round trip, for the whole run.
  - **Hard cut** (connections reset): the desktop reconnected within about
    10 s, re-joined the run and kept going. The node kept sweeping throughout.
  - **Black hole** (connection stays open, nothing gets through, like a dead
    satellite link): both ends declared the link dead after about 20–30 s and
    reconnected once it came back.
- **Desktop:** the app was started against a local synthetic node through a
  saved `remote` device. It connected, and closing the app left the node
  sweeping and recording, as intended. The node's recording closed cleanly
  (`sweeps info` reads it).
- **Zoom detail:** in the end-to-end test, with the link limited to 128 bins,
  setting a 4 MHz view raised the distinct neighbouring bins in that window
  from 34 to 115. The published grid size stayed the same.
- **Radio watchdog:** tested with the IQ-file radio set not to loop, which
  goes silent when its file ends, the way a stalled radio does:
  - The node noticed after the 4 s test timeout and reopened the radio three
    times. At the fourth stall it exited with status 3.
  - With the file deleted, so reopening fails, it exited with status 3 at
    once.
  - A connected `watch` client showed the node's warnings, and reconnected.
- **systemd:** run as a transient `Type=notify` service with
  `WatchdogSec=6`, the node became active only after `READY=1`. It was not
  killed while its heartbeats kept coming, and it stopped cleanly with status
  0.
- **`doctor`** against the HackRF Pro: radio, USB 2.0 high speed, 18.7 MS/s,
  100 % coverage, no clipping, clock, disk, temperature. It also correctly
  flagged a wrong `--device` and the missing Tailscale.
- **Recording retention:** `--record-keep` and `--record-keep-age` deleted
  exactly the oldest node files to get under the limit, and left the current
  file and unrelated files alone.
- **Not yet tested:** a real 4G/Starlink link; long unattended runs;
  interactive use of every panel against a node. Report anything odd with
  `journalctl -u sweeppp-node` from the node and the desktop's log
  (`~/.config/sweeppp/sweeppp.log`).

## 14. Limitations and ideas for later

- **The link is not encrypted.** Use a VPN. Native TLS would be the next step.
- **POSIX only.** The node and the desktop client work on Linux (and should on
  macOS). The Windows desktop has no socket code yet; connecting reports that.
- **Four zoom windows.** Panels zoomed into different places get a window
  each, up to four. With more, the two nearest share one, and so on.
- **No audio or demodulation.** For listening to a signal the node found, run
  [OpenWebRX+](https://github.com/luarvique/openwebrx) on the node alongside it
  (stop `sweeppp-node` while OpenWebRX holds the HackRF, since only one program
  can use the radio at a time).
- **Antenna routing is off on nodes.** It depends on assignment files on the
  node's disk that the desktop cannot see or edit.
- **Desktop performance graphs** (FFT load, USB link) show the desktop's idle
  pipeline. The node's equivalents are in the device panel's health readings.
- **One controller at a time.** A second desktop that is not connected
  read-only takes control, and the first becomes a viewer. Control goes to
  whoever asked for it last; there is no way to refuse a takeover from someone
  who holds the node's token. Give people who should only watch the
  `--watch-token`.
- **A viewer of a stopped node waits.** Its Start arms the stream, and frames
  arrive once the controller starts the node.

# Quick start: remote server, local client

The radio sits on a remote machine (the **server**, also called the node)
that runs `sweeppp-cli serve`. You watch and control it from the desktop app
on your own PC (the **client**).

```
 remote server                          your PC
 HackRF -> sweeppp-cli serve  <------>  sweeppp (desktop app)
           port 7332           network
```

This page is the short path. [Remote scanning](remote.md) has the details:
running the node as a service, recording, bandwidth and security.

## Before you start

- Both machines must be built from this fork, ideally from the same commit.
- The client must be able to reach the server on TCP port 7332.
- The link is **not encrypted**. The token only stops strangers from driving
  your radio. On anything but a trusted LAN, put both machines on a VPN such
  as [Tailscale](https://tailscale.com), and never expose port 7332 to the
  internet.

## Part 1: the remote server

Do this on the machine the HackRF is plugged into.

### 1. Build the node

The server can be any Linux machine. It needs no GUI, so it uses the
`headless` build. Install the build tools and the libraries for every
supported radio, so the node works with whichever one you plug in.

Debian, Ubuntu and their derivatives:

```sh
sudo apt update
sudo apt install git build-essential cmake ninja-build pkg-config \
                 libfftw3-dev zlib1g-dev libcurl4-openssl-dev \
                 libhackrf-dev libbladerf-dev librtlsdr-dev libusb-1.0-0-dev libiio-dev
```

Arch and its derivatives:

```sh
sudo pacman -S --needed git base-devel cmake ninja pkgconf fftw zlib curl \
                        hackrf bladerf rtl-sdr libusb libiio
```

On another distribution, install the same things under its own package names.

The code is C++23 and needs **GCC 14 or newer**. Check with `g++ --version`.
If yours is older, install GCC 14 beside it (on Debian and Ubuntu:
`sudo apt install g++-14`); `make` then uses it by itself.

Get the source and build:

```sh
sudo mkdir -p /opt/sweeppp && sudo chown "$USER" /opt/sweeppp
git clone https://github.com/minde/sweeppp.git /opt/sweeppp
cd /opt/sweeppp

make headless
```

The binary is `build/headless/dist/sweeppp-cli`. It runs from the build tree,
so there is nothing to install. The server keeps its settings, and the run it
was last given, in `~/.config/sweeppp`.

If a library cannot be installed, leave that driver out by configuring by
hand, for example without the bladeRF and PlutoSDR drivers:

```sh
cmake --preset headless -DSWEEPPP_WITH_BLADERF=OFF -DSWEEPPP_WITH_PLUTO=OFF
cmake --build --preset headless
```

This bypasses `make`, so if your default compiler is older than GCC 14, put
`CC=gcc-14 CXX=g++-14` in front of the first line.

### 2. Check the radio

```sh
./build/headless/dist/sweeppp-cli info --device hackrf
```

It should list the radio. If it cannot open it, your user most likely lacks
permission for the USB device. How that is granted depends on the
distribution. On Debian and Ubuntu the device belongs to the `plugdev` group:

```sh
sudo usermod -aG plugdev "$USER"     # then log out and in
```

Elsewhere, check the udev rule that came with the `hackrf` package.

### 3. Find the server's address

On a VPN, use the VPN address. With Tailscale:

```sh
tailscale ip -4          # e.g. 100.101.102.103
```

On a LAN, use the machine's LAN address (`ip -4 addr`).

### 4. Start the server

Pick a token, for example with `openssl rand -hex 16`. The examples below use
`test`.

```sh
./build/headless/dist/sweeppp-cli serve --device hackrf \
    --listen 100.101.102.103 --token test
```

`--listen` is the address from step 3, or `0.0.0.0` for every interface.
Without `--listen` the server only accepts connections from itself.

The server now waits for a client to tell it what to sweep. Leave it running.

Useful additions:

| Option | What it does |
|---|---|
| `--autostart --start 70M --stop 6G --rbw 200k` | Sweep that range straight away, without waiting for a client. |
| `--range 850M-940M --range 2.4G-2.5G` | Sweep several ranges and skip what lies between them. |
| `--watch-token <secret>` | A second token whose holder can only watch. |
| `--record-dir <dir>` | Record every run there as `.sweeps` files. |
| `--port <n>` | Listen on a port other than 7332. |

To have the server start at boot and restart after a failure, see
[Run the node as a service](remote.md#55-run-the-node-as-a-service).

## Part 2: the local client

Do this on your own PC.

### 1. Build the desktop app

Install the libraries first, including those for every supported radio.

Arch and its derivatives:

```sh
sudo pacman -S --needed base-devel cmake ninja pkgconf fftw glfw gtk3 curl \
                        hackrf bladerf rtl-sdr libusb libiio
```

Debian, Ubuntu and their derivatives:

```sh
sudo apt install build-essential cmake ninja-build pkg-config \
                 libfftw3-dev libglfw3-dev libgl1-mesa-dev libgtk-3-dev libcurl4-openssl-dev \
                 libhackrf-dev libbladerf-dev librtlsdr-dev libusb-1.0-0-dev libiio-dev
```

Then build:

```sh
cd /opt/sweeppp
make build
```

The app is `build/dev/dist/sweeppp`. It keeps its settings, including the
servers you connect to, in `~/.config/sweeppp`.

> **Built this fork before?** Older builds were "Sweep++ Nightly" and kept
> their settings in `~/.config/sweeppp-nightly`. An existing build directory
> stays that way until you delete it and build again. To keep your old
> settings, copy them over:
> `cp -rn ~/.config/sweeppp-nightly/. ~/.config/sweeppp/`

If a library is missing, the build stops and names it, for example:

```
libbladeRF was not found, and Sweep++ does not vendor it.
```

Install it and run `make build` again. If you cannot install it, leave that
driver out instead; a client that only connects to remote servers needs no
radio drivers of its own:

```sh
make without WITHOUT="bladerf pluto"
```

The app is then `build/without-bladerf-pluto/dist/sweeppp`. `make modules`
lists everything that can be switched off. For other systems see
[Building from source](build.md).

### 2. Check the link (optional)

```sh
./build/dev/dist/sweeppp-cli watch test@100.101.102.103
```

A line starting `connected read-only:` means the address, port and token are
right. After that it prints one line per completed pass. No passes appear
until the server is sweeping.

### 3. Connect from the desktop app

```sh
./build/dev/dist/sweeppp
```

1. Click the device button at the top left, then **Connect to network
   device...**.
2. Fill in:

   | Field | Value |
   |---|---|
   | Type | **Sweep++ node** |
   | Name | anything, e.g. `Roof node` |
   | Address | `test@100.101.102.103` |

3. Leave **Read-only** unticked. That makes this client the controller, the
   one that sets the range and gains. Ticked, it only watches.
4. Click **Connect**.
5. Click the range button in the middle of the top bar and set a start and
   stop frequency, or pick a preset.
6. Click **Start**.

The address has the form `TOKEN@HOST[:PORT]`; the port is only needed if you
changed it. The server is saved under *Network* in the device list, so next
time you just click it.

Closing the app does not stop the server. It keeps sweeping, and you rejoin
the same run when you reconnect.

## Several clients and several servers

### Several clients on one server

A server has one **controller** and up to 8 **viewers** (`--max-viewers`).

- The first person connects as in Part 2, with **Read-only** unticked. They
  set the range and gains, and start and stop the sweep.
- Everyone else ticks **Read-only** in **Connect to network device...**, or
  types the address as `watch:TOKEN@HOST`. They see the controller's sweep
  and can change only their own zoom, display and local recording.
- Keep only one controller. A second client that is not read-only takes
  control from the first, the first reconnects and takes it back, and the two
  keep displacing each other.

To give people a token that cannot control the radio, start the server with
a second one:

```sh
./build/headless/dist/sweeppp-cli serve --device hackrf \
    --listen 100.101.102.103 --token test --watch-token lookonly
```

Whoever connects with `lookonly@100.101.102.103` is a viewer, whether they
tick Read-only or not.

### Several servers from one PC

Each server is its own machine with its own radio, started as in Part 1. Give
each one its own token.

On your PC, add every server once through **Connect to network device...**,
with a name that tells them apart:

| Name | Address |
|---|---|
| `Roof node` | `tokenA@100.101.102.103` |
| `Mast node` | `tokenB@100.101.102.104` |

They are all saved under *Network* in the device list. One app window shows
one server at a time: click another one in the list to switch. The server you
leave keeps sweeping.

To watch several servers side by side, open one app window per server. Give
each window its own settings directory so they do not overwrite each other's
settings:

```sh
./build/dev/dist/sweeppp --config-dir ~/.config/sweeppp-roof &
./build/dev/dist/sweeppp --config-dir ~/.config/sweeppp-mast &
```

Connect each window to its server once; it is remembered in that directory.

For a quick look at every server without the app, run one `watch` per server
in its own terminal:

```sh
./build/dev/dist/sweeppp-cli watch tokenA@100.101.102.103
./build/dev/dist/sweeppp-cli watch tokenB@100.101.102.104
```

### Several clients and several servers together

The two combine freely. Every server keeps its own controller and its own
viewers, so a client can control one server and be read-only on another.

## If something does not work

| Symptom | Likely cause |
|---|---|
| The client cannot connect at all | The server listens on `127.0.0.1` (no `--listen`), a firewall blocks port 7332, or the VPN is down on one side. |
| The client is refused on connect | Wrong token in the address, or the two machines run different builds. |
| `serve` refuses to start | `--listen` beyond loopback without `--token`. |
| The server says the radio is busy | Another program, or another node, holds the HackRF. |
| `watch` connects but prints no passes | The server is not sweeping yet. Press Start in the app, or use `--autostart`. |

On the server, `sweeppp-cli doctor` checks the radio, USB, sample flow, clock,
disk and Tailscale, and suggests fixes.

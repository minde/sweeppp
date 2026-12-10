# Testing for the field

A node sits next to an antenna with nobody near it, and during an exercise
there is no time to fix it. This page is the procedure for finding out, before
that, whether a build can be trusted. It has two parts: the automatic tests,
which run on any development machine with no radio, and the tests on the real
radio, the real link and the real box, which come after the automatic ones are
green.

- [1. What testing can and cannot promise](#1-what-testing-can-and-cannot-promise)
- **Part one: automatic tests**
  - [2. Quick start](#2-quick-start)
  - [3. The commands](#3-the-commands)
  - [4. The gate before hardware](#4-the-gate-before-hardware)
  - [5. Running one test, and reading a failure](#5-running-one-test-and-reading-a-failure)
  - [6. What the fault tests do](#6-what-the-fault-tests-do)
  - [7. What runs on a pull request](#7-what-runs-on-a-pull-request)
  - [8. Adding a test](#8-adding-a-test)
- **Part two: tests with real devices**
  - [9. What you need](#9-what-you-need)
  - [10. Preparing the node](#10-preparing-the-node)
  - [Stage A: bench, radio on the desk](#stage-a-bench-radio-on-the-desk)
  - [Stage B: the node as it will be deployed](#stage-b-the-node-as-it-will-be-deployed)
  - [Stage C: the link, made bad on purpose](#stage-c-the-link-made-bad-on-purpose)
  - [Stage D: fault drills](#stage-d-fault-drills)
  - [Stage E: soak](#stage-e-soak)
  - [Stage F: before and during the exercise](#stage-f-before-and-during-the-exercise)
  - [11. The test record](#11-the-test-record)
- [12. What is not covered](#12-what-is-not-covered)

---

## 1. What testing can and cannot promise

Tests do not produce a reliability figure. A figure such as 99.99 % comes from
hours run on the real hardware without a failure, and 99.99 % of a 24-hour
exercise is under 9 seconds of outage, which no amount of desk testing can
demonstrate.

What testing can do is check that every failure that is expected in the field
is **recovered from without a person**. The node is built in layers for that,
and each layer has tests:

| When this fails | This takes over | Tested by |
|---|---|---|
| The link drops, stalls or crawls | The desktop reconnects and re-attaches; the node keeps sweeping and recording regardless | link tests (section 6), stage C |
| The radio stops delivering samples | The node's watchdog reopens the radio (`--watchdog`, 20 s) | watchdog tests, stage D |
| Reopening does not help, or the radio is gone | The node exits with status 3 and systemd restarts it every 5 s until the radio is back | watchdog tests, stage D |
| The process hangs inside a driver | systemd's own watchdog (`WatchdogSec=60`) kills and restarts it | stage D |
| The process crashes or the power fails | systemd starts it at boot; it resumes the run kept in its state file; recordings written before the cut are still readable | power-cut test, stage D |
| The state file is damaged by the power cut | The node falls back to sweeping the radio's whole range rather than sitting idle | restart tests |
| A peer sends rubbish, or an operator sends an impossible run | It is refused with a reason; the node and its other clients are untouched | hostile-peer tests |

The aim of the procedure below is that each row has been seen to work, on the
build that will be deployed, on the hardware that will be deployed.

---

# Part one: automatic tests

Everything in this part runs on a development machine against the built-in
synthetic radio. No hardware is needed.

## 2. Quick start

Once, to set the build up. The development build needs the libraries of every
radio plugin that is switched on, so switch off the ones you do not have
([build.md](build.md) lists the packages):

```sh
cmake --preset dev -DSWEEPPP_WITH_BLADERF=OFF -DSWEEPPP_WITH_PLUTO=OFF
```

Then, every time:

```sh
make test          # the whole suite, about 3 minutes
```

and before a build goes anywhere near a node:

```sh
CC=clang CXX=clang++ make reliability     # everything; about an hour and a half
```

Both end with a line saying whether they passed, and exit non-zero if not.

The sanitizer builds keep their own build trees and need the same switches the
first time they are configured:

```sh
CC=clang CXX=clang++ cmake --preset asan -DSWEEPPP_WITH_BLADERF=OFF -DSWEEPPP_WITH_PLUTO=OFF
CC=clang CXX=clang++ cmake --preset tsan -DSWEEPPP_WITH_BLADERF=OFF -DSWEEPPP_WITH_PLUTO=OFF
```

Use Clang for them. GCC builds them too, but then the sanitizers also report
inside the vendored FFT code.

If a build tree was made when the repository was at another path, CMake
refuses to use it. Delete that tree (`rm -rf build/dev`) and configure again.

## 3. The commands

| Command | What it answers | Time |
|---|---|---|
| `make test` | Does it work? The whole suite, including the fault tests at their short settings and the power-cut test. | about 3 min |
| `make asan` | Does it touch memory it should not? The suite under AddressSanitizer and UBSan. | about 10 min |
| `make tsan` | Do its threads race? The suite under ThreadSanitizer. | about 10 min |
| `make check` | The three above, plus the standalone build of the `.sweeps` library. | about 30 min |
| `make flaky` | Does it pass **every** time? Each link and node test run `REPEAT` times (default 20); one failure fails. | about 3 min per repeat: 1 h at 20 |
| `make soak` | Does it still pass after hours of it? Five fault tests run for `SOAK_SECONDS` each (default 600), plus the cases that wait out real timeouts. | 5 x `SOAK_SECONDS` + 5 min: 1 h at 600 |
| `make reliability` | `check`, then `flaky`, then a 60 s soak. | about 1.5 h |

The times are from one desktop machine; a slower one takes longer, and the
tests allow for that.

What the knobs are:

| Setting | Where | Meaning |
|---|---|---|
| `REPEAT=<n>` | `make flaky REPEAT=100` | How many times each link and node test is run. |
| `SOAK_SECONDS=<n>` | `make soak SOAK_SECONDS=3600` | How long each long-running fault test goes on for. |
| `SWEEPPP_SOAK_SECONDS` | environment, when running the test binary yourself | The same; unset, the tests use a few seconds. |
| `SWEEPPP_SLOW_TESTS=1` | environment | Also run the tests that wait out a real timeout (the 30 s silent-link limit). `make soak` sets it. |
| `SWEEPPP_POWER_CUT_ROUNDS` | environment | How many times the power-cut test kills the node (default 4). |

## 4. The gate before hardware

A build goes to the hardware tests in part two when all of this is true:

1. `make reliability` is green.
2. `make flaky REPEAT=100` is green. It takes four to five hours, so leave it
   overnight. A test that fails one run in a hundred is a fault that will turn
   up during an exercise.
3. `make soak SOAK_SECONDS=3600` is green: an hour of link cuts, an hour of
   clients coming and going, an hour of an operator changing settings. About
   five hours; another night.
4. The commit is tagged, and that exact commit is what gets built on the node
   and on every desktop. Node and desktop must be the same build.

**When a test fails, the failure is the finding.** Do not rerun until it
passes. A timing-dependent failure in these tests is the same failure that
happens on a slow link or a busy CPU.

## 5. Running one test, and reading a failure

The tests are doctest binaries in `build/dev/dist/`: `sweeppp-tests` for the
core library, one `sweeppp-plugin-<name>-tests` per plugin, and
`sweepsfile-tests`. `ctest` runs each test case as its own entry.

```sh
# by name, through ctest (a regular expression)
ctest --test-dir build/dev --output-on-failure -R 'watchdog'

# every fault test, or every link test
ctest --test-dir build/dev --output-on-failure -R '^reliability:'
ctest --test-dir build/dev --output-on-failure -R '^(reliability|remote):'

# one test, directly, with the node's log on screen (a wildcard, not a regex)
./build/dev/dist/sweeppp-tests -tc='reliability: the watchdog*'

# the same one under a sanitizer
ASAN_OPTIONS=abort_on_error=1:detect_leaks=0 \
    ./build/asan/dist/sweeppp-tests -tc='reliability: the watchdog*'

# one test, 200 times, stopping at the first failure
ctest --test-dir build/dev --output-on-failure -R 'full house' --repeat until-fail:200

# the list of what there is
ctest --test-dir build/dev -N -R '^(reliability|remote):'

# the power-cut test by hand, ten rounds
tests/reliability/power-cut.sh build/dev/dist/sweeppp-cli build/dev/dist/sweeps 10
```

Reading a failure:

- **A doctest failure** names the file, the line and the condition that did
  not hold (`REQUIRE( node.opened() ) is NOT correct!`). The lines above it are
  the node's and the client's own log for that test, with timestamps; that is
  where the cause usually is.
- **`Subprocess aborted` under a sanitizer** means the sanitizer stopped the
  run. Its report is in the output: the kind of fault in the first line, then
  the stack. Read the first frame that is in `lib/` or `bin/`.
- **A ThreadSanitizer report** shows two stacks, one for each thread that
  touched the same memory. Both are needed to see the race.
- **`make soak`** hides the node's log, because an hour of it is unreadable.
  A failure still prints what it needs; to see everything, run the one test
  directly as above with `SWEEPPP_SOAK_SECONDS` set.
- **The power-cut test** keeps its working directory when it fails and prints
  where (`kept for a look: ...`): the node's log for each round, the state
  file and the recordings.
- The full output of the last `ctest` run is in
  `build/<preset>/Testing/Temporary/LastTest.log`.

Leak detection is off in the sanitizer settings on purpose: the plugin SDK
keeps each event subscription for the life of the process, which is reported
as a leak in every plugin test. The fault tests check for leaks themselves, by
counting open files and threads before and after thousands of connections.

## 6. What the fault tests do

They are in `tests/test_remote_faults.cpp` and `tests/reliability/`, and each
one states what must still be true afterwards. The tools they use are in
`tests/RemoteFixtures.hpp`: a proxy that cuts, stalls and throttles a link, a
raw TCP peer that sends whatever it is told to, and a radio that can be made to
stop delivering.

| Fault | What must hold |
|---|---|
| Truncated, bit-flipped and random frames, lying length fields | The decoder refuses them; no crash, no oversized allocation |
| Control messages holding characters the TOML parser cannot classify | Refused before the parser sees them |
| Peers that say nothing, send noise, claim 4 GB messages, stall mid-message, send a broken hello | The node keeps sweeping and serves the next real client |
| A controller sending malformed controls, NaN and infinite values, an impossible run, 20,000 stray acknowledgements | Each is refused; the node is not wedged |
| A viewer sending `run`, `stop`, `set` | The node's run is unchanged |
| 64 connections at once, most of them dead weight | A real client is still served |
| The link cut repeatedly | The desktop reconnects and frames resume every time; the node never stopped |
| The node unreachable for a while | The desktop keeps trying, finds it again, and the run is unchanged |
| The node restarted with nothing kept | The desktop gives it its run back |
| A 4 kB/s link | Frames keep arriving and stay under a few seconds old |
| A link that goes silent without closing (slow test) | Noticed within the silence limit and replaced |
| The node stopped and started | It resumes the run it was given; its recordings verify |
| A damaged or empty state file | The node still starts, and sweeps |
| A recording directory that cannot be written | The node still sweeps and serves |
| The radio stalls | The watchdog reopens it, clients are told, samples flow again; twice in a row |
| The radio stalls and reopening does not help, or it is gone | The node exits for the service manager, with the reason |
| Clients connecting and vanishing for the whole soak | No growth in open files or threads |
| Eight viewers and a controller changing ranges | Every viewer follows every change |
| An operator changing everything at random | A normal run afterwards gives a normal picture |
| A second controller connecting | It takes control; the first becomes a viewer and stays one across reconnects |
| `kill -9` of the node mid-sweep, repeatedly | Earlier recordings read back; the restarted node resumes the same sweep |

## 7. What runs on a pull request

`.github/workflows/pr.yml` runs, on every pull request: the suite, both
sanitizers (Clang), the standalone `.sweeps` library checks, and a
`reliability` job that is `make flaky REPEAT=10` followed by
`make soak SOAK_SECONDS=45`. A pull request that fails any of them does not
merge.

That is a floor, sized to finish in a reasonable time. The long runs of
section 4 are for before a deployment and are run by hand.

## 8. Adding a test

Every fault found, on the bench or in the field, gets a test that fails
without the fix. That is how the list in section 6 came to be.

- Put it in `tests/test_remote_faults.cpp`, and name it `reliability: ...`
  with a sentence that says what must hold. The name is how `make flaky` and
  `make soak` find it.
- Build it from the fixtures in `tests/RemoteFixtures.hpp`:

  | Fixture | What it is |
  |---|---|
  | `TestNode` | A node on the synthetic radio, on a port of its own. |
  | `Collector` | A frame sink that counts what a client receives. |
  | `ChaosProxy` | Stands between client and node: `cut()`, `down()`, `stall()`, `throttle()`. |
  | `RawPeer` | A bare TCP connection that sends exactly the bytes it is given. |
  | `registerFlakyRadio()` | A radio (`flaky`) that can be told to stop delivering, or to fail to open. |
  | `waitUntil(...)` | Waits for a condition with a deadline. Use it instead of a sleep. |
  | `openDescriptors()`, `liveThreads()` | For checking nothing was leaked. |

- Never wait a fixed time for something to happen; wait for the thing, with a
  generous deadline. Sanitizer builds are five to twenty times slower.
- If it can usefully run for longer, take its length from `soakSeconds(quick)`
  so `make soak` stretches it. If it has to wait out a real timeout of tens of
  seconds, guard it with `slowTestsEnabled()`.
- Then run it the way it will be run: once, 100 times
  (`--repeat until-fail:100`), and under both sanitizers.

---

# Part two: tests with real devices

Do these only on a build that passed the gate in section 4, in this order.
Each stage has a pass condition; stop at the first stage that does not meet
it, fix the cause, and start that stage again.

> None of this part has been run by the tooling or by whoever wrote the
> automatic tests. It needs the radio, the node and the link, and it is the
> part that software tests cannot stand in for. Treat the first time through
> as a test of the procedure too, and correct this page where it is wrong.

## 9. What you need

- The node exactly as it will be deployed: the computer, the radio (note its
  serial), the USB cable, the power supply, the antenna, the case.
- The link it will use: the 4G router or Starlink, and the VPN (Tailscale or
  WireGuard) between node and desktop.
- A desktop with the same commit built, and a second machine (any laptop) for
  a second client.
- A known signal: a signal generator, or failing that a strong broadcast
  station whose frequency you know. A 50 ohm terminator for the radio's input.
- A way to cut power that is not the shutdown command: a switched socket.
- SSH access to the node over the VPN.
- Time: stages A to D are a day. Stage E is three days to a week, unattended.

## 10. Preparing the node

1. Build the tagged commit on the node, headless
   ([remote.md section 5.3](remote.md#53-build-sweep-on-the-node-ubuntu)),
   and the same commit on every desktop. Check with `sweeppp-cli version` on
   each; the commit must match.
2. Give the user the radio's USB permissions
   ([remote.md section 5.4](remote.md#54-radio-permissions)).
3. Install the service
   ([remote.md section 5.5](remote.md#55-run-the-node-as-a-service)) and set
   `/etc/default/sweeppp-node`: device, listen address, token, recording
   directory, and in `SWEEPPP_EXTRA_ARGS` the range, the gains and
   `--record-keep`.

Throughout, `NODE` is the node's VPN address and `TOKEN` its token. On the
node, `sweeppp-cli` and `sweeps` are in `/opt/sweeppp/build/headless/dist/`.
`sweeppp-cli doctor`, `sweep` and `info` need the radio to themselves, so stop
the service around them:

```sh
sudo systemctl stop sweeppp-node
# ... the command ...
sudo systemctl start sweeppp-node
```

### Stage A: bench, radio on the desk

Radio plugged into the node, on a desk, service stopped.

1. **The radio is seen.** `sweeppp-cli info` lists it, with the serial and
   firmware you expect.
2. **The machine is fit.**
   `sweeppp-cli doctor --device hackrf --start 70M --stop 6G --rbw 200k --record-dir /var/lib/sweeppp/recordings`
   exits 0. Read every warning: USB speed, sample loss, coverage, overload,
   clock, disk and temperature are each a field failure waiting. What each
   line means is in [remote.md section 5.4a](remote.md#54a-check-the-whole-machine-sweeppp-cli-doctor).
3. **It measures the truth.** Sweep a range containing the known signal and
   check its frequency and level against the generator. Then put the
   terminator on the input and check the floor is where it was last time. A
   radio that has drifted or been damaged shows here and nowhere else.
4. **It keeps up for an hour.**
   `sweeppp-cli sweep --device hackrf --start 70M --stop 6G --rbw 200k --duration 3600 --stats -o /dev/null`
   Pass: no growth in dropped samples over the hour, coverage steady, no
   errors. Note the CPU load and the temperature at the end.

Use the range, RBW and gains the exercise will use, not the ones above, if
they differ.

### Stage B: the node as it will be deployed

The node in its case, on its own power supply, with its own antenna and
router, service enabled.

1. **It starts by itself.** Reboot the node. Without logging in, from the
   desktop: `sweeppp-cli watch TOKEN@NODE --duration 60` prints a pass per
   line. Pass: passes arrive within two minutes of power-on.
2. **Its clock is right.** The `age` column of `watch` is small and steady.
   A large or drifting age means NTP is not working, and every recording
   timestamp will be wrong.
3. **It records.** After ten minutes, on the node,
   `sweeps info` on the newest file in the recording directory shows lines
   being added, and `df` shows the disk filling at the rate you planned for.
   Write the rate down; stage F needs it.
4. **Retention works.** Set `--record-keep` to a small size for the test,
   wait for it to be exceeded, and check the oldest file is deleted and the
   newest is not. Set it back afterwards.
5. **The desktop drives it.** Connect with the GUI, change the range, the RBW
   and a gain, press Stop and Start. Then connect the second machine as a
   viewer and check it follows. Then connect the second machine as a
   controller: the first must turn read-only and stay connected.

### Stage C: the link, made bad on purpose

The real link (4G or Starlink through the VPN) is tested as it is, and then
made worse than it will ever be. Impairment is added on the node with
`tc netem`, on the interface the VPN uses (`tailscale0` here):

```sh
# 600 ms delay, 100 ms jitter, 5 % loss, 64 kbit/s
sudo tc qdisc add dev tailscale0 root netem delay 600ms 100ms loss 5% rate 64kbit
# ... test ...
sudo tc qdisc del dev tailscale0 root
```

Your SSH session runs over the same interface and will be as slow as the
link. For the 100 % loss step below it will stop altogether, so run that one
so that it undoes itself:

```sh
sudo sh -c 'tc qdisc change dev tailscale0 root netem loss 100%; sleep 120; tc qdisc del dev tailscale0 root'
```

For each of: the plain link, the impaired link above, and `rate 16kbit`:

1. `sweeppp-cli watch TOKEN@NODE --duration 600`. Pass: passes keep arriving,
   and the age stays within a few seconds rather than growing.
2. With the GUI: the picture updates, and a range change takes effect.
3. **Cut it** for two minutes with the command above. Pass: the desktop shows
   the link lost, and reconnects by itself within about 30 s of the link
   returning. On the node, `journalctl -u sweeppp-node` shows it swept
   throughout.
4. **Cut it for real.** Pull the router's power for five minutes. Same pass
   condition, plus: the recording has no gap for those five minutes.

### Stage D: fault drills

Each drill is a failure the node is supposed to survive alone. Watch
`journalctl -u sweeppp-node -f` on the node and a `watch` or the GUI on the
desktop. For every drill the pass condition is the same three things: **the
node is sweeping again without anyone touching it, the desktop is showing it
again without anyone touching it, and the recordings from before the fault
still open** (`sweeps info <file>`).

| Drill | How | Expect |
|---|---|---|
| Radio unplugged | Pull the USB cable for 30 s, then replug | The watchdog reports no samples, the node exits with status 3, systemd restarts it until the radio is back; sweeping within a minute of replugging |
| Radio unplugged, long | Pull it for 10 minutes | The same, with systemd still retrying at the end (`StartLimitIntervalSec=0`) |
| Process killed | `sudo systemctl kill -s KILL sweeppp-node` | Restarted within about 5 s, the same range resumed |
| Process hung | `sudo systemctl kill -s STOP sweeppp-node` | systemd's watchdog notices after 60 s, then kills and restarts it; sweeping again within about two minutes |
| Power cut | Pull the node's power mid-sweep; wait 10 s; restore. **Do this at least ten times.** | Boots, sweeps the same range, all earlier recordings open, the state file is intact |
| Power cut while changing settings | Change the range from the desktop and pull the power within a second | Boots and sweeps either the old range or the new one, never nothing |
| Disk full | Fill the recording disk to under 512 MB free (`fallocate -l <size> /var/lib/sweeppp/recordings/fill`) | Recording stops by itself with a warning; **the sweep and the stream carry on**. Remove the file and note when recording resumes: at the next run or rotation, or only after a restart |
| Network gone at boot | Boot with the router off, turn it on after five minutes | The node was sweeping and recording all along; the desktop reaches it once the VPN is up |
| Heat | Run stage A.4 with the case closed in the warmest place it will be used | No USB dropouts, temperature below the limit `doctor` warns at |
| Low supply voltage | If it runs from a battery or a long cable, run at the lowest voltage expected | No radio dropouts; a marginal supply shows as USB resets |

A recording the node started only seconds ago has a header and no line yet,
and `sweeps info` cannot read it until its first line is written; leave the
newest file out of the check for the first minute after a restart.

After a power cut, the file that was being written may have a torn last
record. `sweeps info` reads it and `sweeps verify` reports the damage; that is
expected for that one file. Every file closed before the cut must pass
`sweeps verify`.

A drill that needs a person to recover it is a failed drill, even if the
recovery is one command.

### Stage E: soak

The node, in its deployed form, on the real link, left alone.

1. Note the starting point: `systemctl show sweeppp-node -p NRestarts`, the
   time, and after the first hour the node's own memory:
   `grep RssAnon /proc/$(systemctl show sweeppp-node -p MainPID --value)/status`.
   Not the memory line of `systemctl status`: that one also counts the file
   cache of the recordings being written, and climbs by hundreds of megabytes
   an hour on a node that is leaking nothing.
2. Connect a desktop and leave both for **at least 72 hours**; a week is
   better. On another machine leave a watcher running with its output kept:

   ```sh
   sweeppp-cli watch TOKEN@NODE --duration 10080min 2>&1 | tee watch-soak.log
   ```

   (`--duration` takes seconds or minutes; 10080 minutes is a week.)

3. Once or twice a day, do one stage D drill of your choice, and write down
   which and when.
4. At the end, check:
   - `NRestarts` has grown by the number of drills that restart the node.
     Every other restart needs explaining from the journal.
   - `journalctl -u sweeppp-node` has no watchdog message outside a drill.
   - The node's own memory (`RssAnon`, as above) is where it was after the
     first hour.
   - The `watch` log has passes for the whole period, with gaps only at the
     drills.
   - Every recording file opens, and the files cover the whole period.
   - The desktop is still connected and still updating.

The soak is where a reliability figure comes from: hours run, and hours of
those with a working picture. Write both numbers down.

### Stage F: before and during the exercise

**The day before**, on the hardware that is going:

- [ ] The commit on the node and on every desktop is the tested one
      (`sweeppp-cli version` on each).
- [ ] `sweeppp-cli doctor` exits 0 on the node, at the site or as close to it
      as possible. Read the overload line: a nearby transmitter changes it.
- [ ] One power-cut drill and one USB drill, both passed.
- [ ] Disk space for the length of the exercise at the measured fill rate,
      with `--record-keep` set.
- [ ] The token, the node's VPN address, and a second way in (SSH over the
      VPN) are written down somewhere that is not the node.
- [ ] A spare radio, USB cable and power supply, each of which has itself
      passed stage A.
- [ ] The previous build is still on the node in another directory, so going
      back is changing one path in `/etc/default/sweeppp-node`.

**During the exercise**, the things to look at, in order, when the picture
looks wrong:

1. The device panel's **Link** line and the node's health readings: is it the
   link, or the node?
2. `sweeppp-cli watch TOKEN@NODE` from a second machine: is it this desktop?
3. `ssh` to the node, `journalctl -u sweeppp-node -n 100`: what does the node
   say happened?
4. `sudo systemctl restart sweeppp-node` is safe at any time. It resumes the
   same run, and costs a few seconds of spectrum.

Do not change builds during an exercise. Write down what happened, with the
time, and reproduce it afterwards on the bench. Then add a test for it
(section 8).

## 11. The test record

Keep one of these per build taken to hardware. The next deployment's test is
a comparison with this one, and a number that has moved (floor, fill rate,
temperature, time to recover) is a finding even when the stage passed.

```text
Build:        commit ........  tag ........  date ........
Software:     make reliability [ ]   flaky x100 [ ]   soak 3600 s [ ]
Node:         computer ........  OS ........  power supply ........
Radio:        model ........  serial ........  firmware ........
Link:         ........ (4G / Starlink)  VPN ........
Run:          range ........  RBW ........  gains ........

Stage A   radio seen [ ]   doctor exit 0 [ ]  warnings: ........
          known signal: expected ........ measured ........
          floor, terminated: ........ dBFS (last time ........)
          1 h sweep: dropped ........  coverage ........ %  CPU ........  temp ........
Stage B   passes within ........ s of power-on   age ........ s
          fill rate ........ GB/h   retention [ ]   takeover [ ]
Stage C   plain: age ........      600 ms/5 %/64k: age ........      16k: age ........
          reconnect after 2 min cut: ........ s   after 5 min router off: ........ s
Stage D   USB 30 s [ ] ........ s    USB 10 min [ ]    kill [ ] ........ s    hang [ ] ........ s
          power cut x ........ [ ]   during change [ ]   disk full [ ]   no network at boot [ ]
          heat [ ]   low voltage [ ]
Stage E   hours run ........   hours with a picture ........   restarts ........ (drills ........)
          memory after 1 h ........  at end ........
Notes:    ........
```

## 12. What is not covered

Be clear about what the automated tests leave to the hardware stages and to
the operator:

- **Real radios.** Every automated test uses the synthetic radio. Driver
  behaviour, USB, firmware and RF performance are stage A and stage D.
- **The desktop GUI.** The remote client underneath it is tested; the windows,
  plots and dialogs are not driven by any test.
- **The real network path.** The test proxy cuts, stalls and throttles a
  loopback connection. CGNAT, the VPN, MTU problems and a modem's own queueing
  are stage C.
- **Power loss itself.** `kill -9` loses what the process had not written; a
  real power cut can also lose what the kernel had not written. Stage D's
  power-cut drill, repeated, is the only test of that.
- **The link is not encrypted.** That is a security limit rather than a
  reliability one, but a node reachable without the VPN can be disturbed by
  anyone who can reach it. Keep it inside the VPN.
- **Windows.** The remote client has no socket code on Windows.

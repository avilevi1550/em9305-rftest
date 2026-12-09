<!-- Copyright (c) 2026 Avi Levi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# em9305-rftest

A Zephyr external module with RF test commands for an EM Microelectronic
**EM9305**: carrier wave, channel and TX power, and direct test mode packet
TX and RX. It is not a controller driver. The EM9305 is an ordinary HCI
controller on the board's `zephyr,bt-hci` transport (for example
`zephyr,bt-hci-uart`), and the module sends its commands through Zephyr's
Bluetooth host with `bt_hci_cmd_send_sync()`. It has the `em9305` shell
commands, an application for the **MAX32660EVSYS**, and an EM9305 emulator
for **native_sim** with tests.

Targets Zephyr **v4.5.0** (pinned in `west.yml`) with Zephyr SDK 1.0.1. It
also builds and passes its tests on Zephyr main (`v4.5.0-6030-g6a8099f56a15`).

## Layout

```
zephyr/module.yml               module definition (Kconfig, CMake)
include/em9305/em9305.h         RF test API
include/em9305/em9305_emul.h    emulator controls for tests
drivers/em9305/em9305.c         RF test state and commands, over bt_hci_cmd_send_sync()
drivers/em9305/em9305_shell.c   shell commands
drivers/em9305/em9305_emul.c    EM9305 emulator on a zephyr,uart-emul device
app/                            application (max32660evsys, native_sim)
tests/drivers/em9305/           ztest suites (native_sim)
west.yml                        west manifest: Zephyr v4.5.0 + needed HALs
.github/workflows/ci.yml        CI: compliance, build, test + coverage, results
```

## Configuration

There is no devicetree node for the module. Turn it on with Kconfig:

```
CONFIG_BT=y
CONFIG_EM9305=y
CONFIG_EM9305_SHELL=y
```

The board must have a `zephyr,bt-hci` chosen node that points at the
EM9305's HCI transport. The module calls `bt_enable()` on first use (or from
`em9305_init()`) and then only sends HCI commands; it does not advertise,
scan or connect. Other options: `CONFIG_EM9305_DEFAULT_CHANNEL`,
`CONFIG_EM9305_TX_POWER_MIN_DBM`/`MAX_DBM`/`DEFAULT_DBM` (-28 to +20, the
range of EMSRC Transmitter Test).

## Hardware: MAX32660EVSYS to EM9305

`app/boards/max32660evsys.overlay` stands in for a board that has the
EM9305 wired up: a `zephyr,bt-hci-uart` node on **UART0** at **921600 baud,
8N1, no flow control**, chosen as `zephyr,bt-hci`. A board that already has
such a node needs nothing from it. The console and shell stay on UART1 (the
board's USB serial).

| MAX32660 | EM9305 |
|----------|--------|
| P0.4 (UART0 TX) | UART RX |
| P0.5 (UART0 RX) | UART TX |
| GND | GND |
| (optional) any GPIO | RESET (set `reset-gpios` on the `zephyr,bt-hci-uart` node) |

RTS/CTS (P0.7/P0.6) are not used. The EM9305 firmware must run its HCI UART
at 921600 without flow control.

## Build and flash

```sh
source .venv/bin/activate
west build -b max32660evsys em9305-rftest/app -d build/em9305-max32660
west flash -d build/em9305-max32660
```

The app's `CMakeLists.txt` adds the module through `ZEPHYR_EXTRA_MODULES`.
To use the module from other apps, add it to your west manifest instead.

## Shell commands

```
em9305 freq <ch_idx 0-39>                  BLE channel index (37=2402, 0=2404 ... 36=2478, 38=2426, 39=2480 MHz)
em9305 power <dBm>                         TX power (CONFIG_EM9305_TX_POWER_MIN/MAX_DBM)
em9305 cw on | off                         unmodulated carrier on the current channel
em9305 tx start <len> [s] [payload] [phy]  continuous DTM packet TX; payload 0-7, phy 1=1M 2=2M 3=S8 4=S2;
                                           s stops it after that many seconds (0 or none: no limit)
em9305 tx stop                             ends packet TX and prints how many packets were sent
em9305 rx start [s] [phy] [expected_len]   continuous RX; phy 1=1M 2=2M 3=S8 4=S2; give expected_len for PER;
                                           s stops it after that many seconds and prints the statistics
em9305 rx stop                             ends RX and prints the statistics
em9305 mem read <addr> <len>               read <len> bytes at <addr> (EMSMM 0xFD01)
em9305 mem write <addr> <byte>...          write bytes at <addr> (EMSMM 0xFD03)
em9305 xo read                             read the crystal oscillator trim (0-63)
em9305 xo write <0-63>                      set the crystal oscillator trim
em9305 status | reset
em9305 hci <opcode> [byte ...]             raw HCI command, for bring-up
```

Changing `freq` or `power` while CW or packet TX is running restarts the test
with the new setting. While RX is running, `freq` is refused so the
statistics stay on one channel.

The EMSMM memory commands read and write arbitrary controller addresses.
`em9305 xo read` and `em9305 xo write` sit on top of them to read and set the
crystal oscillator trim: a 6-bit field in the register at `EM9305_XO_TRIM_REG`.
A write is a read-modify-write, so the other register bits are preserved. On a
controller that enforces it the EMSMM commands need USER authentication; this
module targets a board with it disabled.

Two-board packet test (illustrative output):

```
board A:  em9305 freq 19
          em9305 power 0
          em9305 tx start 37
board B:  em9305 freq 19
          em9305 rx start 0 1 37
          ... wait ...
board B:  em9305 rx stop
RX off. Statistics:
  channel:   19 (2444 MHz)
  phy:       1M
  duration:  10.000 s
  packets:   15980
  rate:      1598 pkt/s
  RSSI:      -61.3 dBm (average)
  expected:  16000
  PER:       0.12 %
```

`expected_len` (the TX board's packet length) turns on PER. The expected count
uses the DTM packet interval `I(L) = ceil((L + 249) / 625) * 625 us`. The
controller's packet counter is 16 bit, so keep a run under about 40 s on 1M
with short packets. The shell warns when the counter may have wrapped. The
average RSSI comes from EMSRC Receiver Test End, read as a signed 16-bit
value in 0.1 dBm.

## Which HCI commands are used

| Function | HCI command |
|----------|-------------|
| reset | HCI_Reset `0x0C03`, then Set RF Power again |
| packet TX | **vendor** EMSRC Transmitter Test `0xFCC1`, mode `0x00` (packet). Params: mode, RF channel, length, payload, PHY, power (dBm) |
| CW | **vendor** EMSRC Transmitter Test `0xFCC1`, mode `0x08` |
| stop packet TX or CW | **vendor** EMSRC Transmitter Test End `0xFCC2` |
| packet RX | **vendor** EMSRC Receiver Test `0xFCC5`. Params: RF channel, PHY, sync word `0x71764129` (the LE test access address) |
| stop RX, packet count and average RSSI | **vendor** EMSRC Receiver Test End `0xFCC6` |
| TX power | **vendor** EMSRC Set RF Power `0xFCC4`, param: int8 dBm |

Every command goes through `bt_hci_cmd_send_sync()`. The host maps a
non-zero HCI status to an error code: `-EINVAL` for Invalid HCI Command
Parameters, `-EACCES` for Command Disallowed, `-EIO` for most others. The
shell prints which one it was.

### Vendor opcodes

The vendor opcodes come from the EM9305 datasheet (version 4.5.3, 20-Aug-25),
section 11.2.5 "EMS Radio Control (EMSRC) Commands", Table 11-6. They are constants in
`include/em9305/em9305.h`, not Kconfig options. The deprecated opcodes listed
in the datasheet's backward compatibility table (`0xFC11`, `0xFC12`, `0xFC26`)
are not used. The only standard HCI command the module sends is HCI_Reset.
The memory commands (EMSMM), which the XO trim commands build on, are in
Table 11-7.

## native_sim demo (no hardware)

```sh
west build -b native_sim em9305-rftest/app -d build/em9305-native
build/em9305-native/zephyr/zephyr.exe   # shell on this terminal
```

The demo puts Zephyr's H:4 driver (`zephyr,bt-hci-uart`) on a
`zephyr,uart-emul` device, and the emulator on the other end of it. The
Bluetooth host starts against the emulator as it would against the chip, and
the emulator answers to the same vendor opcodes as the real EM9305. It counts
one RX packet every 625 us whatever the PHY and length are, so its PER is not
meaningful. At boot the UART emulator logs "Cannot find emulator for
'bt_hci_uart'": it looks for a bus emulator on each child node, and the H:4
node is not one. It is harmless.

## Mock serial and tests

`tests/drivers/em9305` runs the module, the Bluetooth host and Zephyr's H:4
driver against the EM9305 emulator, over a `zephyr,uart-emul` device. The
emulator takes the UART's TX data through
`uart_emul_callback_tx_data_ready_set()`, so it needs no devicetree node. It
parses the H:4 commands, answers the host's start-up commands, keeps the
controller state (mode, RF channel, power, PHY), answers with Command
Complete, and can fail a chosen opcode with a chosen status or report a set
RX packet count.

Suites:

- `em9305_driver`: host start-up, every API call, state rules, restarts,
  statistics and PER, error statuses, raw HCI commands
- `em9305_shell`: every shell command, its output and its error messages

One scenario in `tests/drivers/em9305/tests.yaml`, `em9305.rf_test`.

The app (`app/tests.yaml`) also runs on native_sim. Twister checks that it
boots and prints its "ready" line.

Not covered by tests: a controller that does not answer. Timeouts are the
host's: `bt_enable()` returns `-ETIMEDOUT` after 10 s, and a later command
without an answer trips the host's assert.

## CI

`.github/workflows/ci.yml` copies the structure of Zephyr's own workflows
(`compliance.yml`, `twister.yaml`, `codecov.yaml`). It uses only twister,
gcovr, junit2html, Zephyr's `scripts/ci` tools and pinned GitHub actions.
`west.yml` builds the workspace: Zephyr **v4.5.0** with `hal_adi`, `cmsis`
and `cmsis_6`, and `mbedtls` (with `tf-psa-crypto` where the Zephyr version
lists it) for the Bluetooth host's crypto.

| Job | When | What |
|-----|------|------|
| `compliance` | pull requests | Zephyr's `check_compliance.py` on the PR's commits. ClangFormat and LicenseAndCopyrightCheck only warn, as in Zephyr. |
| `build` (stage 1) | push, PR | `twister --build-only` for max32660evsys, native_sim and native_sim/native/64. The native_sim builds are gcov-instrumented. Uploads the builds, the max32660evsys firmware and the build JUnit report. |
| `test` (stage 2) | after `build` | `twister --test-only --coverage` runs the stage 1 builds that can run here (native_sim). It writes a driver-only coverage report (HTML, Cobertura, Markdown in the job summary) and uploads to Codecov on push if `CODECOV_TOKEN` is set. |
| `test-results` | after both | Publishes the JUnit reports as the "Build Results" and "Unit Test Results" check runs, and as HTML (junit2html). |

### Where the test report is

Twister prints only a summary line unless you pass `-v`. Per-test results go
to files in the output directory:

| File | Contents |
|------|----------|
| `twister_report.xml` | JUnit, one entry per ztest test case (about 150 here) |
| `twister.xml` | JUnit, one entry per test configuration (build + run) |
| `twister.json` | everything, including logs and timings |
| `coverage/index.html`, `coverage.json` | coverage (with `--coverage`) |

In CI the `test-results` job publishes these as check runs, with a per-test
list in the job summary, and uploads `test-reports-html`.

### Running the stages locally

From the west workspace root (the folder that holds `.west/`):

```sh
source .venv/bin/activate

# Stage 1: build everything
west twister -T em9305-rftest/app -T em9305-rftest/tests \
  -p max32660evsys -p native_sim -p native_sim/native/64 \
  --build-only --enable-coverage \
  --coverage-platform native_sim --coverage-platform native_sim/native/64 \
  --inline-logs -v -O twister-out

# Stage 2: run the native_sim builds, collect coverage
west twister -T em9305-rftest/app -T em9305-rftest/tests \
  -p native_sim -p native_sim/native/64 --test-only \
  --coverage --coverage-platform native_sim --coverage-platform native_sim/native/64 \
  --coverage-tool gcovr --coverage-basedir em9305-rftest --coverage-formats html,xml \
  --inline-logs -v -O twister-out

# Driver-only coverage
gcovr -r em9305-rftest --add-tracefile twister-out/coverage.json \
  --filter em9305-rftest/drivers/em9305/ --exclude '.*_emul\.c' --txt
```

Last local run (Zephyr `v4.5.0-6030-g6a8099f56a15`): 5/5 configurations
built, 4 ran and 1 was build-only (max32660evsys), 96/96 test cases passed,
none skipped. The max32660evsys image uses 81 KB of flash and 20 KB of RAM.
CI's `test` job prints the current coverage in its summary.

### Style files

`.clang-format`, `.checkpatch.conf`, `.gitlint` and `.editorconfig` are
copies of Zephyr's, so the compliance checks apply Zephyr's style. `.gitlint`
loads Zephyr's commit rules from `../zephyr/scripts/gitlint`, where west puts
Zephyr.

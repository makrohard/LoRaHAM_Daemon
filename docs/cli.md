# Command line

Every option `loraham_daemon` accepts, what each one defaults to, and the RF settings the selected
band starts with. Board wiring and the meaning of the `--hw` presets live in
[hardware.md](hardware.md); unit files, socket paths and running two bands at once live in
[deployment.md](deployment.md); changing RF settings on a running daemon is
[conf-protocol.md](conf-protocol.md).

## Contents

- [Synopsis](#synopsis)
- [Options](#options)
- [Radio selection](#radio-selection)
- [Foreground and background](#foreground-and-background)
- [Boot overrides for TX and CAD](#boot-overrides-for-tx-and-cad)
- [Startup RF defaults](#startup-rf-defaults)
- [Argument errors](#argument-errors)

## Synopsis

```
loraham_daemon --radio 433|868|915 [options]
```

`--radio` is the only mandatory option. With nothing else given, the daemon runs in the
foreground and prints traffic to the terminal; debug lines appear only with `--debug`.

```
./loraham_daemon --radio 433
./loraham_daemon --radio 868
```

The first invocation owns the 433 MHz radio, the second the 868 MHz radio.

## Options

| Option | Argument | Accepted values | Default |
| --- | --- | --- | --- |
| `-d`, `--daemon` | none | — | off (foreground) |
| `-v`, `--version` | none | — | — |
| `--debug` | none | — | off |
| `--radio MODE` | required | `433`, `868`, `915` (`915`: `pinedio-usb-1262` and `meshstick-1262` only) | none — must be given |
| `--hw PRESET` | required | `loraham`, `uputronics-ce0`, `uputronics-ce1`, `waveshare-sx1262`, `meshstick-1262`, `pinedio-usb-1262`, `ch341-rfm98pw-433` | `loraham` |
| `--radio-error MODE` | required | `retry`, `exit`; `retry` on USB stick presets only | `retry` on a USB stick preset, `exit` on an SPI board |
| `--tx-mode MODE` | required | `direct`, `managed` | `managed` |
| `--cad-monitor VAL` | required | `on`, `off` | `off` |
| `--cad-rssi DBM` | required | integer dBm, `-130`..`0` | `-90` |
| `--high-power` | none | — | off |
| `--ocp MA` | required | integer mA the chip can represent (see below) | `100` |
| `--id ID` | required | 1–16 of `a-z 0-9 -`, first a letter | none (band names) |
| `--usb-serial S` | required | 1–8 printable characters, no space; USB stick presets only | none (the only stick, or the one stick without a serial) |
| `--usb-port P` | required | `<bus>-<port>[.<port>...]` (numbers of 1–3 digits, at most 7 ports); USB stick presets only; not with `--usb-serial` | none |
| `--rflog VAL` | required | `on`, `off`; `on` needs `--rflog-path` | `off` |
| `--rflog-path PATH` | required | absolute path of the [RF log](../loraham_daemon/README.md#run) | none |
| `-h`, `--help` | none | — | — |

`-v` / `--version` prints the version and exits with success. `-h` / `--help` prints the usage
text (options, defaults, the socket paths of every band) and exits with success. The version
string comes from `daemon_version.h` alone, which is also what the daemon prints at startup:

```
$ ./loraham_daemon --version
loraham_daemon 1.8.0

$ ./loraham_daemon --radio 433
[Daemon] loraham_daemon 1.8.0
```

`--radio-error`, `--tx-mode`, `--cad-monitor` and `--rflog` compare case-insensitively. `--radio` and `--hw` match exactly, so
`--hw LORAHAM` is rejected with the list of known presets. What each `--hw` preset wires up is in [hardware.md](hardware.md).

`--radio-error` decides what a radio I/O error after the start does. `retry`: where the daemon can
recover in-process; today the USB stick. An I/O error with the stick still present, or a failed
set-up after a replug, closes the stick and opens it again on a backoff (1, 2, 4 … 1024 s, then
every 30 min, forever; the step returns to 1 s after 10 min of `RADIO=READY`) instead of exit `5`.
Meanwhile `RADIO=UNPLUGGED`: TX and `SET` are refused, every socket stays open. A replug (a USB
event) re-opens at once. The log has one line per fault and per attempt, and `<stick> back after N
attempts: RADIO=READY`. If the USB library refuses to close the stick, nothing is opened again and
every attempt line says `the library kept the old handle: restart the daemon`. A failed open that it
cannot undo ends the daemon with exit `5` in both modes
([deployment.md](deployment.md#exit-codes-and-restart-behaviour)). `exit`: exit `5`. The SPI boards always exit `5`; an explicit `retry` there is a usage error. `GET STATUS`
shows the mode as `RADIOERR=` and the faults as `USBFAULT=`
([conf-protocol.md](conf-protocol.md#get-status)). A USB stick without libusb hotplug runs `exit`; its startup note says so when `retry` was given.

`--high-power` is a bare flag like `--debug`: present means on, absent means off, and any value
(`--high-power=off`) is a usage error. What it permits is in [Boot overrides](#boot-overrides-for-tx-and-cad).

## Radio selection

One process drives one band. The selection is unset until `--radio` is parsed, and the daemon
refuses to start without it:

```
missing option: --radio (433, 868 or 915)
```

The value must be `433`, `868` or `915`; anything else is rejected with `invalid radio mode: <value>`
and `allowed: 433, 868, 915`. `915` is a band of its own (its own sockets, lock and logs, never an
868 process on another frequency), and only the USB SX1262 sticks serve it; every other preset
refuses it as an invalid hardware profile. The daemon does not know the region it runs in: 915 is
for the regions where 902–928 MHz may be used, and the stick's variant must be the one made for
that band. Both failures print the usage text and exit non-zero. Argument parsing
runs before any I/O setup, so a missing or invalid selection fails before locks, GPIO, sockets or
RadioLib are touched.

Only the sockets of the selected band are created. Running both bands means running two processes;
see [deployment.md](deployment.md).

## Foreground and background

Without `-d` the daemon stays in the foreground and writes to the terminal.

`-d` / `--daemon` puts it into the background: double `fork()` with `setsid()` between them,
`umask(007)`, `chdir("/")`, `stdin` from `/dev/null`, and `stdout` plus `stderr` redirected to the
single file `/tmp/lora_daemon.log` (with `--id ID`: `/tmp/lora_daemon-ID.log`). Without `--id` that
file is not per band — two backgrounded processes share it. Under a supervisor such as systemd the flag is unnecessary: the service manager already
detaches the process and captures its output.

`--debug` raises the log level from the default normal level to debug. Without it, debug lines are
suppressed in both foreground and background mode.

## Boot overrides for TX and CAD

`--tx-mode`, `--cad-monitor` and `--cad-rssi` set the starting state of the one band selected by
`--radio`; `CONF` can change the same settings afterwards at runtime. The other options below are
fixed for the life of the process: no `CONF` command can grant or revoke `--high-power`.

| Option | Sets | Notes |
| --- | --- | --- |
| `--tx-mode MODE` | the boot TX mode | `managed` when the option is absent |
| `--cad-monitor VAL` | the boot `CAD=0/1` monitoring opt-in | off when absent |
| `--cad-rssi DBM` | the CAD busy RSSI threshold | keeps the built-in `-90` dBm when absent |
| `--high-power` | permission for `POWER=20` on an SX127x board, `21`–`22` on `meshstick-1262` | off when absent; accepted and inert on the other SX1262 presets |
| `--ocp MA` | the PA over-current limit, at every power level | 100 mA when absent, on every chip |
| `--id ID` | the names of this process's sockets, lock and `-d` log: `lora-ID.sock`, `loraf-ID.sock`, `loraconf-ID.sock`, `instance-ID.lock`, `/tmp/lora_daemon-ID.log`; `ID=` in `GET STATUS` | the band's names when absent |
| `--usb-serial S` | which Meshstick to open when two or more are plugged in (pine64 compares the first 8 characters); `BOUND=` in `GET STATUS` names the stick opened | the only stick, or the one stick without a serial |
| `--usb-port P` | which stick to open: the one on USB port `P`, whatever its serial says (one, none, or unreadable), opened by port (other sticks are never opened); `BOUND=` names what was read; needs the libch341 build with port selection, else exit `4` | as without it |

`--cad-monitor` exists so that a `CONF` client which cannot send `SET CADMONITOR=1` still gets the
`CAD=0`/`CAD=1` stream. It takes a required argument: a bare `--cad-monitor` with no value is a
usage error and exits non-zero.

`--cad-rssi` takes a plain integer. Non-integer text and values outside `-130`..`0` are rejected.
What the threshold does at runtime is in [limits.md](limits.md).

`--high-power` permits exactly `POWER=20` on an SX127x board — the datasheet's restricted +20 dBm
mode — and `21`–`22` on `meshstick-1262` (startup line `WARNING SX1262 POWER 21..22 permitted
(--high-power)`; [limits.md](limits.md)), nothing else. **The permission is process-wide:** once the process was started with it,
*any* client's `SET POWER=20` on that band is admitted — a MeshCom firmware or a chat client that
carries 20 in its own configuration will then drive the chip at +20 dBm, and the duty-cycle contract
below applies to everything that band transmits. Otherwise it selects no power (the boot default is unchanged, a client still has to
`SET POWER=20`), it does not admit 18 or 19, and it enforces no duty cycle. With the flag on an
SX127x process the daemon prints a five-line `WARNING` block once at startup and one line per
accepted `POWER=20`:

```
[433] WARNING SX127x +20 dBm permission enabled (--high-power); this flag does not select power
[433] WARNING at +20 dBm: transmit duty cycle <= 1 %, antenna VSWR <= 3:1, chip VDD 2.4-3.7 V (SX1276/7/8 datasheet 5.4.3)
[433] WARNING provide proper cooling for the chip; cooling does not relax these limits
[433] WARNING no duty-cycle measurement or enforcement exists; the operator is responsible
[433] WARNING outside-spec operation can damage hardware; warranty void if disregarded
```

Without the flag a `SET POWER=20` (Meshstick: `21`, `22`) is refused before any hardware effect, with
`high-power mode not enabled (start with --high-power)` as the logged reason (the wire reply is the
ordinary `ERR INVALID`). The permission and the running chip family are reported in `GET STATUS`
as `HIGHPOWER=` and `CHIPFAMILY=` ([conf-protocol.md](conf-protocol.md)). The contract, the
over-current limit and the board caveat are in [limits.md](limits.md) and [hardware.md](hardware.md).

`--ocp MA` sets the PA over-current limit for the life of the process, at every power level,
`POWER=20` included. Only values the chip of the `--hw` preset can represent are accepted, nothing
is rounded: SX127x `0` (protection off), 45–120 in steps of 5, 130–240 in steps of 10; SX1262 5–140
in steps of 5 (the SX1262 has no "off"). Without it the limit is 100 mA on every chip. It is
reported in `GET STATUS` as `OCP=`. One line is printed at startup for `--ocp 0`, and when
`--high-power` is given on an SX127x board without `--ocp` or with a value of 100 or less (on an
SX1262 `--high-power` has its own line; no OCP warning follows); a value above 100
under `--high-power` runs without a notice:

```
[433] WARNING OCP disabled (--ocp 0): warranty void, hardware may be in danger
[433] WARNING OCP 100 mA under --high-power: may limit output power (give --ocp above 100)
```

## Startup RF defaults

Every band comes up in LoRa mode. These values are applied inside the driver during startup, before
any `CONF` client connects.

| Setting | `--radio 433` | `--radio 868` | `--radio 915` |
| --- | --- | --- | --- |
| `FREQ` | `433.900` MHz | `869.525` MHz | `906.875` MHz |
| `SF` | `12` | `11` | `11` |
| `BW` | `125` kHz | `250` kHz | `250` kHz |
| `CR` | `5` | `5` | `5` |
| `CRC` | on | on | on |
| `PREAMBLE` | `8` | `16` | `16` |
| `SYNC` | `0x12` | `0x2B` | `0x2B` |
| `LDRO` | forced `1` | `AUTO` | `AUTO` |
| `POWER` | `10` dBm | `10` dBm | `10` dBm |

`AUTO` sets LDRO from `SF` and `BW`. The parameter names and their runtime ranges are in
[conf-protocol.md](conf-protocol.md).

## Argument errors

Every rejected option prints a reason, then the usage text (not for the two `--rflog` options), then
exits non-zero.

A USB stick preset refuses to start without its library, or when it cannot open the stick it
should (no stick, a serial not attached or not unique, two sticks without a serial, no permission,
sticks still arriving 2 s into the selection).
It prints `[CH341] refused: <reason> (exit 4).` without the usage text, and exits `4`. The reasons
are described in [hardware.md](hardware.md#elecrow-meshstick-usb).

**Contract:** when the stick is plugged in but pine64 could not take it (another program holds it, a
kernel driver could not be detached, or its serial could not be read), the reason starts with
`BUSY:` — `[CH341] refused: BUSY: stick <serial or port> present but pine64 could not select or open
it (…) (exit 4).` (after the daemon's time stamp when its output is stamped). No other reason
starts with `BUSY:`; a controller may retry exactly this case by matching `[CH341] refused: BUSY:`
within the line.

A socket path longer than 107 bytes (the directory plus `loraconf-<id>.sock`) is refused before
anything is bound: `[SOCKET] refused: socket path too long (<n> bytes, at most 107): <path> (exit 4).`

A daemon built without lgpio ([hardware.md](hardware.md#host-and-packages))
refuses every preset but the USB sticks the same way, before any lock, socket or device:
`[GPIO] refused: preset <name> needs the Pi's SPI and GPIO, and this daemon was built without lgpio (USB stick presets only: meshstick-1262, pinedio-usb-1262, ch341-rfm98pw-433) (exit 4).`

| Cause | Message |
| --- | --- |
| Bad `--radio` value | `invalid radio mode: <value>` + `allowed: 433, 868, 915` |
| Bad `--radio-error` value | `invalid --radio-error: <value>` + `allowed: retry, exit` |
| `--radio-error retry` on an SPI preset | `--radio-error retry is only for a USB stick preset (an SPI board exits 5 on a radio I/O error)` |
| Bad `--tx-mode` value | `invalid TX mode: <value>` + `allowed: direct, managed` |
| Bad `--cad-monitor` value | `invalid CAD monitor value: <value>` + `allowed: on, off` |
| Bad `--cad-rssi` value | `invalid CAD RSSI value: <value>` + `allowed: integer dBm between -130 and 0` |
| Bad `--hw` value (or a USB stick preset with a band it does not have) | `invalid hardware profile: <value>` + `known: loraham, uputronics-ce0, uputronics-ce1, waveshare-sx1262, meshstick-1262, pinedio-usb-1262, ch341-rfm98pw-433` |
| `--high-power` with a value | getopt's `option '--high-power' doesn't allow an argument`, then the usage text |
| `--ocp` not a number | `invalid --ocp (an integer in mA): <value>` |
| `--ocp` the chip cannot represent | `invalid --ocp for <family>: <n> mA (valid: <set>)` |
| Bad `--id` | `invalid --id (1-16 of a-z 0-9 -, starting with a letter): <value>` |
| Bad `--usb-serial`, or `--usb-serial` / `--usb-port` without a USB stick preset | `invalid --usb-serial (1-8 printable characters, no space; pine64 compares the first 8): <value>` / `--usb-serial / --usb-port are only for a USB stick preset (meshstick-1262, pinedio-usb-1262, ch341-rfm98pw-433)` |
| Bad `--usb-port`, or both `--usb-serial` and `--usb-port` | `invalid --usb-port (<bus>-<port>[.<port>...], e.g. 1-1.2): <value>` / `--usb-serial and --usb-port exclude each other` |
| Any non-option argument | `unknown argument: <arg>` |
| Bad `--rflog` value | `invalid RF log switch (on\|off): <value>` |
| Bad `--rflog-path` value | `invalid RF log path (an absolute path is required): <value>` |
| `--rflog on` without a path, or a path that cannot be opened | `--rflog on needs --rflog-path <absolute path>` / `cannot open RF log <path>: <reason>` |
| `--radio` missing | `missing option: --radio (433, 868 or 915)` |

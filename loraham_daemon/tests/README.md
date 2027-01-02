# LoRaHAM daemon tests

This directory contains the daemon test sources.

## Usage

Run the regular test suite from the daemon source directory:

```bash
./run_tests.sh
```

Or from this `tests/` directory:

```bash
../run_tests.sh
```

The runner builds the production daemon with `build.sh`, builds the test
binaries, and then runs each test against the built daemon binary.

RF transmit tests are disabled by default. Enable them only with suitable
hardware, frequency settings, and RF conditions:

```bash
./run_tests.sh --TX --rx-seconds 15
```

## Runner behavior

`run_tests.sh` runs every binary in its `test_binaries` list. It refuses to start if a
`loraham_daemon` process is already running, checks for lingering daemon
processes after each test, parses per-test `Summary:` lines, and prints a final
OK/FAIL/SKIP/XFAIL/XPASS table.

The tests put the daemon's sockets in `/tmp`. A killed run can leave them there, and
`test_interface_baseline` then fails. With no daemon running, remove them:

```bash
rm -f /tmp/lora*.sock
```

### Radio hardware

A daemon instance only stays up once its radio reports ready, and no radio can
be probed without an SPI device. `test_interface_baseline`, `test_config_stream`,
`test_client_lifecycle`, `test_conf_status`, `test_conf_stats` and
`test_rssi_multiclient` therefore check for `/dev/spidev0.*` before they start a
daemon and report `SKIP` for that part where there is none — a machine without
radio hardware, which includes every hosted CI runner. Everything those binaries
do without a daemon still runs there: `test_interface_baseline` keeps its CLI
cases, the waveshare fail-closed check and the held-GPIO-lock exit. It skips
three further cases individually, because they too need a radio: the two
single-radio socket modes, and the unusable-`spi0.lock` exit, which is only
reached once the band gets as far as taking the SPI lock.

One case runs on the opposite condition: `unavailable gpiochip0 exits
LOCK_ERROR` needs a host WITHOUT `/dev/gpiochip0` and skips where the node
exists, because there the daemon gets past LED setup and the case would pass
without proving anything.

The check is for the precondition, not for a daemon that failed: where an SPI
device exists these tests run for real and a daemon that does not come up is a
`FAIL`, so the skip cannot mask a regression. `test_multi_instance` uses the
same rule.

### Tests CI runs beside the runner

- `test_daemon_liveness.sh`: the runner's check for a running daemon, which must not count one that has exited and waits to be reaped.
- `test_ci_tmp_leftovers.sh`: CI's check that a test run leaves nothing in `/tmp`.
- `test_no_lgpio_daemon.sh`: below.
- `test_help_options.sh`: below.

## Test concept

The tests should protect externally relevant behavior:

- daemon build, startup, shutdown, and signal handling
- public command-line behavior, including selected-radio mode
- public UNIX socket behavior and cleanup
- CONFIG command parsing, validation, rejection, and apply safety
- raw DATA socket chunking, framed DATA helpers, and RF packet handling helpers
- client lifecycle, queued output, and slow/nonblocking client behavior
- timing, event-loop, radio-health, and TX-result semantics that affect daemon behavior


## Coverage overview

CONFIG/protocol:

- `test_config_parser`
- `test_config_stream_buffer`
- `test_config_stream`
- `test_config_value`
- `test_config_policy`
- `test_config_validate`
- `test_config_apply_transactional`
- `test_config_dispatch`

DATA/RF/TX:

- `test_data_tx`
- `test_data_tx_queue_runtime`
- `test_tx_result`
- `test_daemon_tx_outcome`
- `test_daemon_tx_policy`
- `test_daemon_tx_job`
- `test_daemon_tx_executor`
- `test_daemon_tx_completion`
- `test_daemon_tx_queue`
- `test_daemon_tx_worker`
- `test_daemon_tx_async_worker`
- `test_daemon_tx_async_runtime`
- `test_radio_tx_limit` (the payload rule: SX127x+FSK is 63 -- the 64-byte FIFO minus the length
  byte that variable-length mode puts in it -- and nothing else narrows; the live wrapper answers
  with the maximum when there is no radio to ask; and the three 255 storage ceilings stay 255,
  because narrowing them would cripple LoRa and turn a radio constraint into a wire-protocol one)
- `test_rf_packet`
- `test_framed_data` (including `TX_RESULT` layout)
- `test_framed_data_tx`
- `test_framed_rx_contract` (`RX_PACKET` carries RSSI and SNR before the RF bytes; raw clients see the RF bytes only)
- `test_tx_failure_keeps_client`

Client/socket/runtime:

- `test_client_output_queue`
- `test_client_nonblocking`
- `test_client_queued_broadcast`
- `test_client_slow_output`
- `test_event_loop_output_flush`
- `test_client_lifecycle`
- `test_rssi_multiclient`
- `test_unix_socket`

Lifecycle/helper behavior:

- `test_daemon_radio_selection` (`--radio` 433, 868 and 915; anything else refused)
- `test_hf_path` (the HF path of 868 and 915, not 433: the RX buffer cleared after a read, inside its length; the 50 ms TX guard, counted through a test hook, never timed)
- `test_hardware_profile` (`--hw` preset resolution: legacy per-band identity, Uputronics NC pins/capabilities/slot LEDs, Waveshare SX1262 pin set, the USB sticks' CH341 pin sets, bands and no Pi claims, the Meshstick's 22 dBm ceiling, while every Pi preset stays non-USB, unknown-preset rejection)
- `test_ch341_hal` (the real `Ch341Hal`, `Sx1262Driver` and pinned RadioLib on `tests/fakes/ch341_fake_adapter.h` backed by the SX126x register model: boot, the RX pin's level on D6, the library's own poll of it never started, RXEN on D1 in RX/standby, SET POWER up to 22 under the preset ceiling, FSK and back, closed opcode list; startup USB failures latch without exiting; the device closes exactly once on a clean stop, a `begin()` failure after open and, in a forked child, the exit 5 after a failed transfer or a lost device)
- `test_instance_id` (`--id`: the accepted format, the socket/lock/`-d` log names with and without it on both bands, r3/r3f distinct, the 107-byte socket path limit measured in bytes incl. a multibyte directory; the 915 band's names, range 902.0–928.0, boot defaults and no LED; the real binary refuses a bad id with exit 1 and an over-long path with exit 4, `--radio 915` on a Pi preset and an unknown band with exit 1)
- `test_usb_wait` (the unplug-wait state machine on fakes: a loss sets UNPLUGGED at once, LEFT decides gone, else the 500 ms deadline and the presence check; teardown waits for radio_mutex without blocking; an arrival during the teardown is kept, one while READY dropped; a reopen runs one step per pass; an I/O error with the stick present and a failed re-init: `--radio-error exit` ends with exit 5, `retry` closes the stick and retries on the backoff)
- `test_ch341_monitor` (the real `ch341_monitor.c` against `tests/fakes/stub_libusb`: no hotplug -> no monitor; pollfds and their generation; bind by bus/port/address; the presence check opens nothing and sends nothing; a new connection at the same address, a LEFT after the first look and a removal after the first look all read as gone; the one-stick scan steps; the two serial requests share one 200 ms budget; more than 64 sticks counted; references released)
- `test_ch341_select` (which Meshstick: `--usb-serial` in either order, inconclusive and not-unique cases, Rule B holds/releases/cap/seed/gap, the stick without a serial and its port, BUSY with the `BUSY:` reason, ACCESS from its first observation and cleared on resolution, the settle on an ARRIVED burst, more than 16 sticks, `BOUND=` text, unreadable serials, `--usb-port`: that port only, opened by port, refusals and the library without the open by port)
- `test_config_replay` (the replay record through the real CONF apply path: last value per key, a MODE switch starts over, failed/rejected keys and GETRSSI not recorded, the replay reproduces the record, the per-key values `GET STATUS` reports as `FREQ=`/`SF=`/`POWER=`)
- `test_config_replay_sx1262` (the replay through the real apply path to the real `Sx1262Driver` on the SX126x register model: every LoRa and every SX1262 FSK key recorded and replayed, `POWER=22` with its warning again, the over-current limit after the re-init and after a replayed MODE)
- `test_ch341_process` (the real daemon binary on a scripted Meshstick library, `tests/fakes/ch341_process_fake.c`: unplug keeps every client and accepts new ones, TX refused, one TX result for a TX in flight; a radio in `FAILED` notices the unplug too and is `READY` after the return; `USBWAIT=`/`BOUND=` follow the runtime; same port, other port, a serial or unreadable-serial stick on the port, BUSY until released; the return replays the configuration; `--radio-error exit`: exit 5 for an I/O error with the stick present, a failed re-init and a failed replay; `retry`: the backoff and the recovery; ACCESS exit 4 at start and a wait on reopen; `--id` instances side by side, a duplicate id exits 3 before any USB open, a second id on a claimed stick exits 4 with `BUSY:`; `--usb-serial` / `--usb-port` refusals exit 1; `--usb-port` opens its port only, a library without the open by port exits 4; an open that fails and cannot be undone: exit 5, and the next start is `READY`; SIGTERM closes the monitor after the stick; no spin on a stale monitor fd; no hotplug keeps exit 5; started with `-d` and `--rflog on`, a received packet's line is in the RF log file and not in the background log, whose file `/tmp/lora_daemon-bg<pid>.log` the test removes; a full send queue with bytes waiting in an open and a closed raw DATA client: the main loop does not run through, and every chunk is sent once afterwards; a MANAGED send on a chip that never ends its channel check: `RADIO_ERROR`, and the daemon answers and stops)
- `test_ch341_loader` (fake adapter libraries built at run time: missing file, not a shared object, missing dependency, missing symbol, wrong commit and no expected commit are each refused with the reason, leave the table untouched and leave no refused library loaded; the right commit loads every entry; the optional `loraham_ch341_open_port` resolved when exported, NULL otherwise; the bundle path is `<exe dir>/lib/`)
- `test_ch341_adapter` (the real `ch341_adapter.c`, compiled at run time against a stub pine64 library: open marks D3/D5 as outputs and close deinitialises once; a failing D3 or D5 pin-mode call makes open return NULL after deinitialising; a failing init returns NULL with nothing to deinitialise, and when it could not be undone the memory stays and errno says so; a 0 with a NULL handle or OUT transfer is a failed open; a Rule B walk writes one pin command per open (RESET high, D0 state low), no SPI, nothing on release, references balanced over three cycles; built against a library with `pinedio_init_at_port`: the open by port passes its port with the same settings, an empty port opens nothing; without it the symbol is absent)
- `test_ch341_no_dlopen` (a copy of the real daemon with a marker library in `lib/`: every existing preset on both bands never opens it and still reports its SPI chip select; `meshstick-1262` does open it, without any library exits 4 naming the missing file, and with an acceptable library prints no Pi chip-select line)
- `test_build_ch341` (`build.sh` over a stub pine64 tree with its own lock: wrong commit, local edit, extra file, plain directory, a directory inside another repository and an unusable `PINEDIO_DIR` are refused before any compile; the clean tree builds `lib/libloraham-ch341.so` with the measured commit and hands the daemon the lock's commit and `-ldl`; no tree builds the daemon alone; a rebuild of the same output directory without a tree removes the earlier library; `<lgpio.h>` found links `-llgpio`, not found compiles with `-DLORAHAM_NO_LGPIO` and no `-llgpio`, found only through an option given in `LDFLAGS` links `-llgpio` too, read from the recorded daemon compile)
- `test_no_lgpio_daemon.sh <daemon>` (CI's `no-lgpio` job, a daemon built on a host without lgpio: it links no lgpio; every SPI preset on 433 and 868 is refused with the `[GPIO] refused` line and exit 4 and leaves no file in `LORAHAM_SOCKET_DIR` or `LORAHAM_RUNTIME_DIR`; a USB stick preset passes that gate, with the library (its instance lock is taken in `LORAHAM_RUNTIME_DIR`: the positive control) and without it; a regular file at its data socket path in `LORAHAM_SOCKET_DIR` stops it at the bind step (the socket dir control); a too long `LORAHAM_SOCKET_DIR` is refused by name)
- `test_help_options.sh <daemon>` (CI's `no-lgpio` job: `--help` lists every long option of the daemon's option table)
- `test_tx_mode_boot` (`--tx-mode` parsing, default MANAGED, fail-closed on invalid values)
- `test_cad_monitor_boot` (`--cad-monitor` parsing, default off, fail-closed on invalid values)
- `test_high_power_boot` (`--high-power`: unset is OFF, the bare flag is ON, idempotent, reset)
- `test_ocp_boot` (`--ocp`: digits-only parsing, the exact representable set per chip family, the
  family default when absent, and the one startup notice line per case)
- `test_cad_rssi_boot` (`--cad-rssi` parsing and range, unset keeps the default)
- `test_rflog` (the RF log: line format, `--rflog` / `--rflog-path` parsing, the roll-over at the size limit with the same inode)
- `test_rx_rearm` (a failed RX re-arm: `FAILED` at boot; at runtime latched, counted, retried once a second and `FAILED` after the limit)
- `test_event_loop` (persistent reconciliation, mask changes, stale removal, and fd reuse)
- `test_daemon_timing`
- `test_daemon_lifecycle`
- `test_radio_health`
- `test_sx127x_power_register` (real driver + pinned RadioLib on the register model: `POWER=20` writes `RegPaDac` 0x87 with the same OCP as every level (100 mA, or `--ocp`: 150 mA on every path, 0 = OcpOn cleared), 17 / a `MODE` switch / a boot over a boosted chip restore 0x84, no permission or 18/19 touch nothing, a rejected write is a returned error)
- `test_radio_cad_probe` also pins that no packet is delivered twice: the probe
  takes the packet-received alert OFF DIO0 before scanning and reinstalls it after, because
  `startChannelScan()` remaps that pin from RxDone to CadDone -- left attached, CAD completion would
  fire the RX callback and deliver the previous packet again.
- `test_radio_cad_probe` (incl. capability gating: a profile that declares no trustworthy active CAD
  never calls scanChannel and answers from the passive RSSI probe; and the preconditions --
  outside LoRa or while an RX re-arm is pending the passive probe makes ZERO radio calls and the
  active probes keep their non-destructive snapshot but run neither the CAD nor the re-arm)
- `test_radio_cad_probe` also pins that a probe leaves a frame still arriving alone (BUSY with no
  standby, IRQ clear, scan or re-arm, on both probe sites and through the MANAGED wait), and the
  bound on that: no header yet = the 4 B airtime, valid header = the 255 B airtime, from the first
  sighting; past it the scan decides; a quiet reading, a completed packet or any successful RX re-arm
  starts a new sighting (a frame right behind a drained one is not cut);
  a frame that keeps arriving is never scanned, flapping noise is scanned at each quiet reading;
  past the bound a status that stays true is held off (the scan decides at every probe, also over
  re-arms) until it reads NONE once, so the MANAGED loop (daemon_tx_executor, CADIDLE 5 polls) keys
- `test_radio_cad_params` (the SX126x CAD parameter table and the SF / bandwidth record the driver keeps for it)
- `test_sx1262_cad_params` (`SET CADSYM` / `CADPEAK` / `CADMIN` through the CONF path to the bytes the chip is sent, by `GET CHANNEL` and by the MANAGED gate; the time limit of the wait for the finished check: a late signal still counts, a missing one gives no verdict, one log line and a chip in standby, and the next check works)
- `test_rx_drain` (the main loop's receive drain on the real `Sx1262Driver` and `Sx127xDriver` against the
  pinned RadioLib on the register models: on a USB stick a high RX pin brings the packet out without a callback,
  a low one never takes back what the channel check found, and the pin is read in `FAILED` too, where it brings
  no packet; on an SX1262 in LoRa a good packet or an empty
  notice leaves reception running, and when a second frame ends meanwhile, length and start read belong to one
  frame, and none is delivered twice (not covered: a frame read so late that the next one has overwritten it);
  a failed step, a bad packet, one more finished frame after the second look or a stopped chip sets reception
  up again; a header error alone changes nothing)
- `test_cad_rx_progress` (both probe sites on the REAL `Sx1262Driver` and `Sx127xDriver` against the
  REAL pinned RadioLib and the register models: SX1262 RX latches PREAMBLE_DETECTED on top of
  RadioLib's default RX IRQs with DIO1 still on RxDone only; a latched preamble or header without
  RxDone (also beside a stale header error, which raises no interrupt), and SX127x RegModemStat signal synchronized / header valid,
  are BUSY with no standby, CAD or IRQ clear reaching the chip; RxDone (on SX127x latched in
  RegIrqFlags, whatever RegModemStat shows) keeps the pending-packet path, a header error alone and SX127x
  signal-detected alone, and RX on-going alone (0x04 / 0x24, what idle sx1276 boards read all the time),
  a normal probe, and the MANAGED TX keys on that idle status; the SX127x stage: header valid is HEADER
  also beside sync / RX on-going, sync alone PREAMBLE; FSK RX keeps RadioLib's no-argument call)
- `test_sx127x_cad_register` (register-polled CAD on the REAL `Sx127xDriver` against the REAL pinned
  RadioLib, with `tests/fakes/sx127x_register_model.h` where the chip would be: CadDone alone is
  FREE, CadDone+CadDetected in the same sample is BUSY, a chip that never asserts CadDone is a
  bounded error and not a verdict, the flags are tested before they are cleared and none are left
  standing, the chip is returned to standby, no pin is consulted on either the DIO1-routed or the
  DIO1-less profile, and the deadline is computed from the driver's cached SF/BW -- seeded at boot,
  moved by a successful `SET`, NOT moved by one the chip rejected, and reset by LoRa re-entry.
  It also pins POWER+OCP as one setting: RegOcp reads 100 mA -- the silicon default -- after boot,
  after `SET POWER` and after a switch in BOTH directions, because RadioLib re-pins it to 60 mA
  inside `beginFSK()`, below the 87 mA the PA draws at +17 dBm. And `SET POWER` 0/18/19/20 write no
  register at all. And LDRO:
  boot writes the bit the configuration needs, `SET LDRO=AUTO` CLEARS a stale bit left in the chip
  by a previous run (RadioLib's `autoLDRO()` sets a flag and writes nothing), AUTO keeps tracking
  later SF/BW changes, and an explicit `LDRO=0` still wins where AUTO would have set it. Finally TX:
  a transmission whose DIO0 never asserts returns `ERR_TX_TIMEOUT`, never `ERR_NONE` -- which is
  what makes the HAL's "answer LOW on a read error" safe, since the wait is bounded at 150 % of
  the computed time-on-air -- and the chip is still parked in standby afterwards)
- `test_sx1262_ocp_register` (the real `Sx1262Driver` and the real pinned RadioLib on
  `tests/fakes/sx126x_register_model.h`: RegOcp 0x08E7 holds the value the driver was given (the rig gives 140 mA, the top of the range, or 100 mA) after boot, after `SET POWER`, after
  `MODE=FSK` and after the return to LoRa, where RadioLib alone leaves 60 mA; a value RadioLib refuses (145 mA, past
  `--ocp`'s validation) fails `begin()` with RadioLib's error; a RegOcp write the chip answers with an error fails the
  boot and `MODE=FSK`; and the test fails on any SPI opcode the minimal model has
  not been checked against)
- `test_radio_register_image` (both real drivers and the real pinned RadioLib on the register
  models, every band's boot defaults: boot, RX re-arm, FSK and back, CAD free/detected and every
  SET key over its accepted values; per case the setter's return code, the RX interrupt pin/edge
  and what the chip holds -- SX127x all registers, SX1262 every opcode sent with its last
  parameter bytes plus the register windows RadioLib writes -- compared line by line with
  `tests/golden/radio_register_image.inc`, recorded with the pinned RadioLib (its first line names
  the revision; a pin update regenerates it with `--print FILE` in the same commit and names every
  moved byte there); every RX arm must be continuous RX)
- `test_radio_rx_verdict` (same rigs: one received frame per case, read the daemon's way
  (getPacketLength(), then readData()); per case the length, readData()'s return code -- the
  daemon delivers only RADIOLIB_ERR_NONE -- the returned bytes and the flags left behind:
  SX127x LoRa good / payload CRC error / header without CRC under CRC=1 and CRC=0 / short read,
  SX127x FSK with and without CrcOk, SX1262 LoRa and FSK good / CRC error / header error / a
  failed or timed-out command; compared with `tests/golden/radio_rx_verdict.inc`, recorded like
  the register image; independent of the golden, every case must be delivered or dropped as the
  daemon's rule says)
- `test_radio_units` (`radio_hz.h`, `radio_units.h`: every policy-listed LoRa BW and SX126x RXBW to the exact Hz
  RadioLib takes, band defaults and FSK values to the nearest Hz, the TCXO voltage table incl.
  crystal and refused voltages, and every SX1262 hardware profile's voltage)
- `test_cad_monitor_state` (opt-in `CAD=0/1` CONF monitor: single-edge emission, RX-pending must not suppress `CAD=0`, free-confirmation hysteresis/dead band, non-destructive to RX, and latch-reset semantics)

Multi-instance (split per-band) operation:

- `test_daemon_led` (selection-aware LED ownership: 433-only / 868-only claims, duplicate-band rejection is fatal, and profile-disabled LED (`led_pin` NC) stays healthy without claims)
- `test_instance_lock` (per-band instance-ownership locks: 433/868 ownership, duplicate rejection, release-unblocks-restart, and shared-lock inode stability)
- `test_gpio_lock` (the GPIO pin locks: a held pin refused, taken before the hardware is touched, released when that fails)
- `test_spi_kernel_cs` (kernel chip selects: the HAL opens the spidev of the CE line and never claims it as a GPIO)
- `test_locking_pihal` (process-shared SPI transaction lock: cross-process exclusion, recursion guard, fail-closed when the lock dir is unusable, no transfer without the lock, EINTR-retry vs hard-failure on both lock and unlock, and fatal-on-hard-unlock; no radio hardware needed)
- `test_hal_gpio_failclosed` (HAL GPIO failure semantics: an lgpio read error is never surfaced as a pin
  level and never as a truthy one -- RadioLib's TX and CAD waits are `while(!digitalRead(irq))`, so a
  negative code read through `uint32_t` would end the wait at once and report success; a failed
  gpiochip open does not proceed to SPI and does not block a retry; and a read on a pin whose alert was
  detached stays legal, because every TX detaches and reinstalls it; and the failure message of each per-pin
  lgpio operation names the lgpio call, the pin and lgpio's error text and code, at startup and once operational; and a claim
  of a line that is busy is tried 50 times, 2 ms apart, once operational, and works when the line gets free; and an SPI
  device that cannot be opened is tried for five seconds, named in the log with the remedy and ends
  `lora_init()` as a startup failure, one that comes late is taken, one lost later is fatal; and a missing SX127x, or
  another chip in its place, gets its diagnosis and does not count as a GPIO or SPI fault. Injects lgpio failures through
  `tests/fakes/lgpio.h`, so no library and no hardware are involved)
- `test_hal_gpio_release` (HAL destruction releases its GPIO claims, a replacement HAL can claim the same
  lines in the fake, and shutdown closes the chip while every pin lock remains held.)
- `test_runtime_lockdir` (trusted lock-directory/file validation: missing, symlink, non-directory, group/world-writable, non-root-owner-when-required, regular-file and non-regular/symlink lock files, and override-mode directory creation)
- `test_stdout_stamp` (UTC timestamps on the log: a line built from SIX printf calls comes out as
  ONE stamped line -- which is why this is a stream wrapper and not a stamped printf -- stderr is
  stamped too so a redirected log is not half-timed, two concurrent threads never splice their
  half-lines together, and an unterminated line is still flushed at shutdown. Each case runs in a
  forked child, because the wrapper replaces `stdout` for the whole process)
- `test_packaging` (deployment artifacts: `systemd/tmpfiles.d/loraham.conf` exists and documents `/run/lock/loraham`; the unit has no `RuntimeDirectory`/`EnvironmentFile` and keeps `RestartPreventExitStatus`)
- `test_multi_instance` (integration: duplicate same-band rejection with socket survival, simultaneous 433+868, and independent shutdown; requires radio hardware)

Public integration baseline:

- `test_interface_baseline` (CLI incl. `--hw` preset acceptance/rejection, per-band socket exposure, waveshare-profile fail-closed without HAT, LoRa/FSK config, RF write paths, and the startup exit codes: a held GPIO lock, an unusable `spi0.lock` and an unopenable `gpiochip0` all exit `LORAHAM_EXIT_LOCK_ERROR` (4, restart-suppressed), never the restartable 1)


## CAD and TX

`test_tx_failure_keeps_client`: recoverable RF/TX execution failures are reported through the existing ERROR path without closing the framed client connection.

- `test_conf_status` covers `TXRESULT`, `TXMODE`, and `GET CHANNEL` CONF state reporting.
- `test_radio_cad_probe` verifies the real-CAD helper and the DIRECT-mode immediate (no-CAD) TX behavior.

- `test_daemon_tx_outcome` verifies internal TX outcome to framed TX_RESULT status mapping.

- `test_daemon_tx_job` verifies the TX job and result data structures.

- `test_daemon_tx_executor` verifies the synchronous TX executor seam and raw `TxResult` preservation.

- `test_daemon_tx_queue` verifies the bounded TX queue contract and synchronous drain seam.

- `test_daemon_tx_worker` verifies the synchronous TX worker test facade and drain seam.

- `test_data_tx_queue_runtime` also pins two listen-before-talk invariants: a hardware CAD error is
  never converted into a transmission by `CADTXAFTERTIMEOUT` (which is an opt-in over valid BUSY
  observations, not over broken scans), while a genuinely busy channel still follows the opt-in;
  and the synchronous and queued CAD wait loops reach the SAME decision from the same scripted
  FREE/BUSY/ERROR sequence, so the `TXQUEUE` setting does not quietly change LBT behaviour.
- `test_data_tx_queue_runtime` also pins the FSK payload boundary at the consumer that matters:
  62 and 63 bytes are sent, 64 and 255 are rejected as INVALID_PACKET before the sender is called
  and before anything is queued, and LoRa still carries the full 255.
- `test_data_tx_queue_runtime` verifies the DATA TX async queue path, last-completion bookkeeping, target/sequence/generation propagation, completion queue handoff, RAW/MANAGED CAD wait policy behavior, MANAGED stable-idle enforcement, CAD-timeout flag preservation, and synchronous TX-busy timeout behavior with fast bounded test limits.

- `test_daemon_tx_async_worker` verifies the standalone async TX worker lifecycle.

- `test_daemon_tx_async_worker_stress` verifies concurrent submit/stop accounting.

- `test_daemon_tx_async_runtime` verifies the daemon-owned async TX worker's lifecycle state.

- `test_daemon_tx_completion` verifies encoding internal TX completion results as framed `TX_RESULT` frames, bounded completion queue behavior, targeted slot delivery, stale slot-generation rejection and accounting, main-loop drain delivery, and final-only queued result policy.

- `test_daemon_tx_policy` verifies the central CAD/TX timing policy constants and pure helper behavior used by the DATA TX CAD wait path.

- `test_daemon_stats` verifies the statistics behind `GET STATS`: one count per TX result, a CAD timeout that counts as neither busy nor error, the whole line with every counter at its maximum, the uptime past 32 bits of milliseconds, and counting while the line is written.

- `test_daemon_stats_cad_timeout_send` verifies the dedicated MANAGED send-after-CAD-timeout statistics field.

/*
 * Ch341Hal: the Meshstick's RadioLib HAL, and the daemon contract it keeps.
 *
 * The REAL Ch341Hal runs the REAL Sx1262Driver and the REAL pinned RadioLib,
 * with tests/fakes/ch341_fake_adapter.h where the adapter table would be and
 * the SX126x register model behind it. Pins are the Meshstick's CH341 lines:
 * CS D0, DIO1 D6, RESET D2, BUSY D4, RXEN D1.
 *
 * What it shows:
 *   - boot, SET POWER (22 dBm under the preset's ceiling), FSK and back work over this HAL, RegOcp is 140 mA, the
 *     RX interrupt lands on D6, RXEN (D1) is driven HIGH in RX and LOW in
 *     standby, and every SPI opcode sent is one the model has been checked
 *     against;
 *   - before the radio is operational a failed USB call latches a startup
 *     failure and does not exit; a device that never opened is "bus not
 *     ready";
 *   - the device is closed exactly once on every exit the daemon controls:
 *     the clean stop, a startup failure after open (begin() fails), and the
 *     exit 5 after a failed transfer or a lost device once operational.
 *     Closing is what re-attaches the kernel driver, and exit 5 is _exit(),
 *     which runs no destructor -- so those cases run in a forked child and
 *     the close is counted through the fake's close log.
 */

#include "../ch341_hal.h"
#include "../sx1262_driver.h"
#include "fakes/ch341_fake_adapter.h"
#include "../config_policy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- assert helpers ------------------------------------------------------ */

static int g_ok = 0;
static int g_fail = 0;

static void expect_int(const char *name, long got, long want)
{
    if (got == want) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s: expected %ld, got %ld\n", name, want, got);
    }
}

static void expect_hex(const char *name, unsigned got, unsigned want)
{
    if (got == want) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s: expected 0x%02X, got 0x%02X\n", name, want, got);
    }
}

/* ---- the stick ----------------------------------------------------------- */

static const uint16_t REG_OCP = 0x08E7;
static const uint8_t OCP_140MA = 140 / 2.5;   /* 0x38 */

static const uint32_t PIN_CS = 0, PIN_RXEN = 1, PIN_RST = 2, PIN_BUSY = 4, PIN_DIO1 = 6;

static RadioRfDefaults lora_defaults(void)
{
    RadioRfDefaults def{};

    def.freq_mhz = 869.525f;
    def.spreading_factor = 11;
    def.bandwidth_khz = 250.0f;
    def.sync_word = 0x2B;
    def.preamble_len = 16;
    def.coding_rate = 5;
    def.crc_on = true;
    def.ldro = -1;
    def.power_dbm = 10;

    return def;
}

static int g_rx_cb_calls = 0;
static void rx_cb(void) { g_rx_cb_calls++; }

/* ---- U4: the radio over the HAL ------------------------------------------ */

static void test_radio_over_ch341(void)
{
    Sx126xRegisterModel model;
    fake_ch341_reset(&model);
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        Module mod(&hal, PIN_CS, PIN_DIO1, PIN_RST, PIN_BUSY);
        Sx1262Driver drv(&mod, 1.8f, (int)PIN_RXEN, 140);
        RadioRfDefaults def = lora_defaults();

        expect_int("device opened once", g_fake_ch341.opens, 1);
        expect_int("bus ready once open", hal.spi_lock_ready(), 1);

        expect_int("boot succeeds", drv.begin(&def), RADIOLIB_ERR_NONE);
        expect_hex("boot: OCP 140 mA", model.peek(REG_OCP), OCP_140MA);
        expect_int("CS (D0) driven, ends HIGH", g_fake_ch341.level[PIN_CS], 1);
        expect_int("RESET (D2) pulsed LOW then HIGH",
                   g_fake_ch341.writes_low[PIN_RST] > 0 && g_fake_ch341.level[PIN_RST] == 1, 1);
        /* T15b handoff: whatever a Rule B walk left on the pins (RESET high,
         * the D0 state bit low, no command), the owner's open + begin()
         * resets the chip before its first SPI command. */
        expect_int("handoff: the owner's begin() resets the chip before any SPI transfer",
                   g_fake_ch341.spi_at_reset_done, 0);

        drv.setPacketReceivedAction(rx_cb);
        expect_int("RX interrupt on D6", (long)g_fake_ch341.irq_pin, (long)PIN_DIO1);
        /* The library polls only a pin with a callback, and that is how it notices a lost stick. */
        expect_int("RX interrupt: the library has a callback", g_fake_ch341.irq_cb != nullptr, 1);
        if (g_fake_ch341.irq_cb)
            g_fake_ch341.irq_cb();
        expect_int("RX interrupt: the library's call does not reach the daemon", g_rx_cb_calls, 0);

        expect_int("startReceive succeeds", drv.startReceive(), RADIOLIB_ERR_NONE);
        expect_int("RX: RXEN (D1) HIGH", g_fake_ch341.level[PIN_RXEN], 1);
        expect_int("standby succeeds", drv.standby(), RADIOLIB_ERR_NONE);
        expect_int("standby: RXEN (D1) LOW", g_fake_ch341.level[PIN_RXEN], 0);

        expect_int("SET POWER=14 accepted",
                   drv.applyLoraParam("t", "POWER", "14"), RADIOLIB_ERR_NONE);
        printf("\n");
        config_policy_set_sx1262_power_max(22);   /* what meshstick-1262 sets at startup */
        expect_int("SET POWER=22 accepted under the 22 dBm ceiling",
                   drv.applyLoraParam("t", "POWER", "22"), RADIOLIB_ERR_NONE);
        printf("\n");
        config_policy_sx1262_power_max_reset();
        expect_int("MODE=FSK succeeds", drv.switchMode(RADIO_MODE_FSK, &def), RADIOLIB_ERR_NONE);
        expect_int("MODE=LORA succeeds", drv.switchMode(RADIO_MODE_LORA, &def), RADIOLIB_ERR_NONE);
        expect_hex("back to LoRa: OCP 140 mA", model.peek(REG_OCP), OCP_140MA);
        expect_int("no startup failure latched", hal.gpio_startup_ok(), 1);

        g_fake_ch341.read_raw[PIN_BUSY] = 16;   /* the library returns the masked bit */
        expect_int("a set input reads as 1, not the raw bit", (long)hal.digitalRead(PIN_BUSY), 1);
        g_fake_ch341.read_raw[PIN_BUSY] = 0;

        /* Every opcode sent, each one the model has been checked against
         * (the list of test_sx1262_ocp_register plus the RX/standby ones). */
        static const struct { uint8_t op; const char *name; } checked[] = {
            { 0x0D, "WriteRegister (stored)" },
            { 0x1D, "ReadRegister (answered from the map)" },
            { 0x8A, "SetPacketType (stored)" },
            { 0x11, "GetPacketType (answered)" },
            { 0x17, "GetDeviceErrors (read, zero = no error)" },
            { 0xC0, "GetStatus (status byte only)" },
            { 0x00, "NOP (standby wake-up, reply ignored)" },
            { 0x02, "ClearIrqStatus (write)" },
            { 0x08, "SetDioIrqParams (write)" },
            { 0x80, "SetStandby (write)" },
            { 0x82, "SetRx (write)" },
            { 0x86, "SetRfFrequency (write)" },
            { 0x88, "SetCadParams (write)" },
            { 0x89, "Calibrate (write)" },
            { 0x8B, "SetModulationParams (write)" },
            { 0x8C, "SetPacketParams (write)" },
            { 0x8E, "SetTxParams (write)" },
            { 0x8F, "SetBufferBaseAddress (write)" },
            { 0x93, "SetRxTxFallbackMode (write)" },
            { 0x95, "SetPaConfig (write)" },
            { 0x96, "SetRegulatorMode (write)" },
            { 0x97, "SetDio3AsTcxoCtrl (write)" },
            { 0x98, "CalibrateImage (write)" },
            { 0x9D, "SetDio2AsRfSwitchCtrl (write)" },
            { 0xA0, "SetLoRaSymbNumTimeout (write; RadioLib 8 sends 0 on every LoRa RX arm)" },
        };
        int unchecked = 0;
        for (int op = 0; op < 256; op++) {
            if (!model.seen[op])
                continue;
            const char *name = nullptr;
            for (const auto &c : checked)
                if (c.op == op)
                    name = c.name;
            printf("[TRACE] opcode 0x%02X %s\n", op, name ? name : "NOT CHECKED");
            if (!name)
                unchecked++;
        }
        expect_int("no opcode outside the checked list", unchecked, 0);
        expect_int("not closed while in use", g_fake_ch341.closes, 0);
    }
    expect_int("clean stop: closed exactly once", g_fake_ch341.closes, 1);
}

/* ---- startup failures latch, they do not exit ------------------------------ */

static void test_startup_failures_latch(void)
{
    Sx126xRegisterModel model;

    /* The device never opened: bus not ready, nothing to close. */
    fake_ch341_reset(&model);
    g_fake_ch341.open_ok = false;
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        uint8_t out[3] = { 0xC0, 0, 0 }, in[3] = { 9, 9, 9 };

        expect_int("not opened: bus not ready", hal.spi_lock_ready(), 0);
        hal.spiTransfer(out, sizeof(out), in);
        expect_int("not opened: transfer answers zeros", in[0] | in[1] | in[2], 0);
        expect_int("not opened: startup failure latched", hal.gpio_startup_ok(), 0);
    }
    expect_int("not opened: nothing closed", g_fake_ch341.closes, 0);

    /* Opened, a transfer fails before the radio is operational. */
    fake_ch341_reset(&model);
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        uint8_t out[3] = { 0xC0, 0, 0 }, in[3] = { 9, 9, 9 };

        g_fake_ch341.fail_transceive = true;
        hal.spiTransfer(out, sizeof(out), in);
        expect_int("startup transfer failure: latched, process still here", hal.gpio_startup_ok(), 0);
        expect_int("startup transfer failure: zeros", in[0] | in[1] | in[2], 0);
        g_fake_ch341.in_error = true;
        hal.check_runtime();
        expect_int("before operational: a lost device does not exit", 1, 1);
    }
    expect_int("startup failure: closed once by the teardown", g_fake_ch341.closes, 1);

    /* Opened, begin() fails (no SX126x answers): the startup cleanup's
     * teardown closes the device. */
    fake_ch341_reset(&model);
    model.poke(0x0320, 'X');
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        Module mod(&hal, PIN_CS, PIN_DIO1, PIN_RST, PIN_BUSY);
        Sx1262Driver drv(&mod, 1.8f, (int)PIN_RXEN, 140);
        RadioRfDefaults def = lora_defaults();

        expect_int("begin() fails on a chip that is not an SX126x",
                   drv.begin(&def) != RADIOLIB_ERR_NONE, 1);
    }
    expect_int("begin() failure after open: closed exactly once", g_fake_ch341.closes, 1);
}

/* ---- U7: exit 5 closes the device first -------------------------------- */

/* Run `inject` in a forked child on an operational HAL; return the child's
 * exit code and how many closes it logged. */
static void run_operational_child(const char *label, void (*inject)(Ch341Hal *hal))
{
    char log[] = "/tmp/loraham-ch341-close.XXXXXX";
    int fd = mkstemp(log);
    close(fd);

    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        Sx126xRegisterModel model;
        fake_ch341_reset(&model);
        g_fake_ch341.close_log = log;
        Ch341Hal *hal = new Ch341Hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        hal->gpio_mark_operational();
        inject(hal);
        _exit(99);   /* not reached when the HAL exits 5 */
    }

    int status = 0;
    waitpid(pid, &status, 0);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    int closes = 0;
    FILE *f = fopen(log, "r");
    char line[16];
    while (f && fgets(line, sizeof(line), f))
        closes++;
    if (f)
        fclose(f);
    unlink(log);

    std::string t = std::string(label) + ": exit 5";
    expect_int(t.c_str(), code, LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR);
    t = std::string(label) + ": device closed exactly once before the exit";
    expect_int(t.c_str(), closes, 1);
}

static void inject_failed_transfer(Ch341Hal *hal)
{
    uint8_t out[3] = { 0xC0, 0, 0 }, in[3];
    g_fake_ch341.fail_transceive = true;
    hal->spiTransfer(out, sizeof(out), in);
}

static void inject_lost_device(Ch341Hal *hal)
{
    g_fake_ch341.in_error = true;
    hal->check_runtime();
}

/* ---- Unplug-wait: a loss latches instead of exiting --------------------- */

static void setFlagStub(void) { }

static int g_loss_calls = 0;
static void on_loss_count(void) { g_loss_calls++; }
static int g_stderr_pipe = -1;          /* read end; -1 = not watching */
/* A zero-length SPI transfer after READY (the library answers it 0, a no-op) is not a USB failure: no loss is
 * latched and on_loss is not called; the next transfer still reaches the stick. With a library that answered it
 * with an error (zero_len_fails, the -EINVAL of fork 14baca68 that the adapter maps to -1), the HAL latched a
 * stick loss. */
static void test_zero_length_no_loss(void)
{
    Sx126xRegisterModel model;
    fake_ch341_reset(&model);
    Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
    hal.set_loss_wait(on_loss_count);
    hal.gpio_mark_operational();
    uint8_t out[1] = { 0 }, in[1] = { 0 };
    hal.spiTransfer(out, 0, in);
    expect_int("zero-length transfer after READY: no loss latched", hal.loss_latched() ? 1 : 0, 0);
    int before = g_fake_ch341.transceives;
    uint8_t o2[3] = { 0xC0, 0, 0 }, i2[3] = { 0, 0, 0 };
    hal.spiTransfer(o2, 3, i2);
    expect_int("zero-length transfer after READY: the next transfer reaches the stick",
               g_fake_ch341.transceives - before, 1);
}

/* The RX pin's level, which the main loop reads instead of waiting for an edge. */
static void test_irq_level(void)
{
    Sx126xRegisterModel model;
    fake_ch341_reset(&model);
    g_loss_calls = 0;
    Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
    hal.set_loss_wait(on_loss_count);

    expect_int("the stick decides by the RX pin's level", hal.irq_by_level(), 1);
    g_fake_ch341.read_raw[PIN_DIO1] = 64;
    expect_int("RX pin high, not attached: no packet", hal.irq_level(), 0);
    hal.attachInterrupt(PIN_DIO1, rx_cb, 1);
    expect_int("RX pin high: a packet waits", hal.irq_level(), 1);
    g_fake_ch341.read_raw[PIN_DIO1] = 0;
    g_fake_ch341.read_raw[PIN_BUSY] = 16;
    expect_int("RX pin low, another pin high: no packet", hal.irq_level(), 0);

    hal.gpio_mark_operational();
    g_fake_ch341.read_raw[PIN_DIO1] = -1;
    expect_int("RX pin read fails: no packet", hal.irq_level(), 0);
    expect_int("RX pin read fails: the loss is latched by that call", hal.loss_latched() ? 1 : 0, 1);
    expect_int("RX pin read fails: on_loss ran once", g_loss_calls, 1);
    const int reads = g_fake_ch341.reads;
    expect_int("after the loss: no packet", hal.irq_level(), 0);
    expect_int("after the loss: the stick is not read", g_fake_ch341.reads - reads, 0);
}

static int g_logged_before_loss = -1;   /* bytes already written to stderr when on_loss ran */
static void on_loss_cb(void)
{
    g_loss_calls++;
    if (g_stderr_pipe >= 0) {
        int n = 0;
        ioctl(g_stderr_pipe, FIONREAD, &n);
        g_logged_before_loss = n;
    }
}

static void test_loss_wait(const char *label, bool by_transfer)
{
    Sx126xRegisterModel model;
    fake_ch341_reset(&model);
    g_loss_calls = 0;
    Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
    hal.set_loss_wait(on_loss_cb);
    hal.attachInterrupt(6, setFlagStub, 1);   /* DIO1, as RadioLib attaches it */
    hal.gpio_mark_operational();

    uint8_t out[3] = { 0xC0, 0, 0 }, in[3] = { 1, 1, 1 };
    /* W12 B2: stderr goes to a pipe; on_loss must run before anything is
     * written to it (admission before the log). */
    int pfd[2];
    int saved = dup(2);
    if (pipe(pfd) == 0) {
        fflush(stderr);
        dup2(pfd[1], 2);
        g_stderr_pipe = pfd[0];
    }
    if (by_transfer) {
        g_fake_ch341.fail_transceive = true;
        hal.spiTransfer(out, sizeof(out), in);
    } else {
        g_fake_ch341.in_error = true;
        hal.check_runtime();
    }
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    if (g_stderr_pipe >= 0) {
        int n = 0;
        ioctl(g_stderr_pipe, FIONREAD, &n);
        std::string t2 = std::string(label) + ": on_loss ran before the log line was written";
        expect_int(t2.c_str(), g_logged_before_loss == 0 && n > 0, 1);
        close(pfd[0]);
        close(pfd[1]);
        g_stderr_pipe = -1;
    }
    std::string t = std::string(label) + ": the loss is latched, no exit";
    expect_int(t.c_str(), hal.loss_latched() ? 1 : 0, 1);
    t = std::string(label) + ": on_loss ran once";
    expect_int(t.c_str(), g_loss_calls, 1);

    int transceives = g_fake_ch341.transceives;
    int writes = g_fake_ch341.writes_high[0] + g_fake_ch341.writes_low[0];
    hal.spiTransfer(out, sizeof(out), in);
    hal.digitalWrite(PIN_CS, 1);
    hal.check_runtime();
    t = std::string(label) + ": later calls never reach the device";
    expect_int(t.c_str(), g_fake_ch341.transceives == transceives &&
                          g_fake_ch341.writes_high[0] + g_fake_ch341.writes_low[0] == writes, 1);
    t = std::string(label) + ": a refused transfer reads zeros";
    expect_int(t.c_str(), in[0] == 0 && in[1] == 0 && in[2] == 0, 1);
    t = std::string(label) + ": on_loss still once";
    expect_int(t.c_str(), g_loss_calls, 1);
    /* RadioLib's CAD wait on DIO1 has no timeout: after the loss the
     * attached line reads HIGH so it ends; any other pin (BUSY) LOW. */
    t = std::string(label) + ": after the loss the IRQ line reads HIGH, BUSY LOW, no device access";
    int reads = g_fake_ch341.transceives;
    expect_int(t.c_str(), hal.digitalRead(6) == 1 && hal.digitalRead(4) == 0 &&
                          g_fake_ch341.transceives == reads, 1);
}

/* 1.5.0: the teardown's close reports the library's answer, once. */
static void test_close_device_now(void)
{
    Sx126xRegisterModel model;

    fake_ch341_reset(&model);
    g_fake_ch341.close_rc = -1;                 /* deinit refused */
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        DaemonHalControl *ctl = &hal;

        expect_int("close_device_now: a refused close returns -1", ctl->close_device_now(), -1);
        expect_int("close_device_now: the bus is no longer ready", hal.spi_lock_ready(), 0);
        expect_int("close_device_now: nothing open any more: 0", ctl->close_device_now(), 0);
    }
    expect_int("close_device_now: closed once, never again by the destructor", g_fake_ch341.closes, 1);

    fake_ch341_reset(&model);
    {
        Ch341Hal hal(&g_fake_ch341_api, 0x1A86, 0x5512);
        expect_int("close_device_now: a close returns 0", hal.close_device_now(), 0);
    }
    expect_int("close_device_now: closed once", g_fake_ch341.closes, 1);
}

int main(void)
{
    test_close_device_now();
    test_radio_over_ch341();
    test_startup_failures_latch();
    test_zero_length_no_loss();
    test_irq_level();
    run_operational_child("operational, SPI transfer fails", inject_failed_transfer);
    run_operational_child("operational, device lost (poll thread)", inject_lost_device);
    test_loss_wait("unplug-wait, SPI transfer fails", true);
    test_loss_wait("unplug-wait, device lost (poll thread)", false);

    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}

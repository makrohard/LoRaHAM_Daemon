/*
 * HAL GPIO failure semantics (hardware audit HW-2).
 *
 * RadioLib's PiHal logs a failed lgpio call and carries on. `digitalRead`
 * returns lgGpioRead()'s int through a uint32_t, so a negative error code
 * becomes a large POSITIVE value, which every RadioLib caller reads as a logic
 * HIGH. Three consequences, all reachable from the daemon's production paths:
 *
 *   1. SX127x::transmit() waits `while(!digitalRead(irq))`. A read error makes
 *      the condition false immediately, so the wait loop never runs once and
 *      control falls through to finishTransmit() -- which returns success AND
 *      puts the radio in standby. The daemon can cut a transmission short on
 *      air and then log the frame as sent.
 *   2. SX127x::scanChannel() has the same shape and returns CHANNEL_FREE, so a
 *      broken GPIO reports a clear channel to listen-before-talk.
 *   3. PiHal::init() stores the NEGATIVE handle when lgGpiochipOpen fails, so
 *      every later read returns LG_BAD_HANDLE -- the IRQ line reads high for
 *      the life of the process -- spiBegin() is skipped, and the guard
 *      `if(_gpioHandle != -1) return;` makes a retry believe it succeeded.
 *
 * These tests pin the CURRENT behaviour first, so the repair has something that
 * fails before it and passes after. They use the fake <lgpio.h> from
 * tests/fakes and provide every body themselves, so "the hardware" is whatever
 * the test says it is.
 */

#include "../locking_pihal.h"
#include "../sx127x_driver.h"
#include "../daemon_band.h"
#include "../daemon_ch341_runtime.h"
#include "../daemon_gpio_lock.h"
#include "../daemon_led.h"
#include "../daemon_radio_init.h"
#include "../daemon_radio_runtime.h"
#include "../ch341_loader.h"
#include "../radio_controller.h"
#include "../hardware_profile.h"

#include <chrono>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <stdlib.h>
#include <unistd.h>

/* ---- tiny assert helpers, matching the convention in tests/ -------------- */

static int g_ok = 0;
static int g_fail = 0;

static void expect(const char *name, bool cond, const char *detail)
{
    if (cond) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s: %s\n", name, detail);
    }
}

/* ---- injectable lgpio ---------------------------------------------------- */

namespace {

struct FakeGpio {
    int  chip_open_result = 7;      /* >= 0 is a handle; < 0 is a failure */
    int  read_result      = 0;      /* 0/1 normally, negative to inject */
    int  claim_input_result = 0;
    int  claim_output_result = 0;
    int  claim_alert_result = 0;
    int  write_result       = 0;
    int  free_result        = 0;
    int  set_alerts_result  = 0;
    int  failures           = -1;   /* an injected failure is gone after n calls; -1 = never */
    int  callbacks          = 0;    /* alert callbacks registered */
    int  reads              = 0;
    int  output_claims      = 0;
    int  chip_opens         = 0;
    int  chip_opens_good    = -1;   /* after n opens every further one fails; -1 = none does */
    int  spi_open_failures  = 0;    /* the next n opens fail; -1 = every one */
    int  spi_opens          = 0;
    int  spi_opens_good     = -1;   /* after n opens every further one fails; -1 = none does */
    bool spi_open_called    = false;
    char chip_id            = 0;    /* what register 0x42 (RegVersion) answers */
};

FakeGpio g;

/* The calls that met an injected failure, the one that then worked included.
 * In shared memory: a child that ends in the HAL's _exit() hands over nothing. */
int *g_failing_calls = (int *)mmap(NULL, sizeof(int), PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);

void reset_fake(void)
{
    g = FakeGpio();
    *g_failing_calls = 0;
}

int answer(int result, int once_free = 0)
{
    if (result >= 0)
        return result;
    ++*g_failing_calls;
    return g.failures < 0 || *g_failing_calls <= g.failures ? result : once_free;
}

}  /* namespace */

extern "C" {

int lgGpiochipOpen(int)
{
    g.chip_opens++;
    if (g.chip_opens_good == 0)
        return -1;
    if (g.chip_opens_good > 0)
        g.chip_opens_good--;
    return g.chip_open_result;
}
int lgGpiochipClose(int)                      { return 0; }
int lgGpioClaimInput(int, int, int)           { return answer(g.claim_input_result); }
int lgGpioClaimOutput(int, int, int, int)     { g.output_claims++; return answer(g.claim_output_result); }
int lgGpioClaimAlert(int, int, int, int, int) { return answer(g.claim_alert_result); }
int lgGpioFree(int, int)                      { return answer(g.free_result); }
int lgGpioRead(int, int)                      { g.reads++; return answer(g.read_result, 1); }
int lgGpioWrite(int, int, int)                { return answer(g.write_result); }
int lgGpioSetAlertsFunc(int, int, lgGpioAlertsFunc_t cbf, void *)
{
    if (cbf)
        g.callbacks++;
    return answer(g.set_alerts_result);
}

int lgTxPwm(int, int, float, float, int, int) { return 0; }

int lgSpiOpen(int, int, int, int)
{
    g.spi_opens++;
    g.spi_open_called = true;
    if (g.spi_opens_good == 0)
        return -1;
    if (g.spi_opens_good > 0)
        g.spi_opens_good--;
    if (g.spi_open_failures == 0)
        return 11;
    if (g.spi_open_failures > 0)
        g.spi_open_failures--;
    return -1;
}
int lgSpiClose(int)               { return 0; }
int lgSpiXfer(int, const char *tx, char *rx, int count)
{
    if (rx) memset(rx, 0, (size_t)count);
    if (rx && tx && count == 2 && tx[0] == 0x42) rx[1] = g.chip_id;
    return count;
}

/* Code-dependent, so a test can see that the failing call's own code is the
 * one named. */
const char *lguErrorText(int e)
{
    return e == LG_GPIO_BUSY ? "GPIO busy" : e == LG_BAD_EVENT_REQUEST ? "bad event request"
         : e == LG_GPIO_NOT_ALLOCATED ? "GPIO not allocated" : "fake lgpio error";
}
void        lguSleep(double)   { }
uint64_t    lguTimestamp(void)      /* ns; RadioLib ends its waits by it */
{
    return (uint64_t)std::chrono::nanoseconds(std::chrono::steady_clock::now().time_since_epoch()).count();
}

}  /* extern "C" */

/* LockingPiHal takes an injectable flock(); these tests are about GPIO, so the
 * SPI lock always succeeds. */
static int fake_flock(int, int) { return 0; }

/* ---- what lora_init() calls beside the HAL and the driver ----------------- */

RadioController radio_controller;
void setFlag(void) { }
size_t daemon_gpio_locks_held(void) { return 1; }
int daemon_led_ready(void) { return 1; }
void daemon_radio_runtime_led(RadioController *, int) { }
const LorahamCh341Api *daemon_ch341_api(void) { return NULL; }
loraham_ch341 *daemon_ch341_take_selected(void) { return NULL; }
void daemon_ch341_arm_hal(DaemonHalControl *) { }

/* ---- tests --------------------------------------------------------------- */

/*
 * A GPIO read error must never be reported as a pin level. Today it is: the
 * negative code is returned through uint32_t, so the caller sees a huge
 * positive number and treats it as HIGH. This is the root of HW-2.
 */
static void test_read_error_is_not_a_level(void)
{
    reset_fake();

    /* init() FIRST, so the handle is genuinely open and this exercises the
     * read-error path rather than the no-handle path -- both return 0, so
     * without this the test would pass for the wrong reason. */
    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    g.read_result = LG_BAD_HANDLE;   /* -5 */
    uint32_t level = hal.digitalRead(25);
    char detail[160];
    snprintf(detail, sizeof(detail),
             "lgGpioRead() returned %d and digitalRead() surfaced it as %u",
             LG_BAD_HANDLE, (unsigned)level);

    expect("the read actually reached lgpio", g.reads > 0,
           "no lgGpioRead() call was made, so this test proves nothing");
    expect("read error is not reported as a pin level",
           level == 0 || level == 1, detail);
}

/*
 * The specific consequence: a negative code read as unsigned is TRUTHY, which
 * is what makes RadioLib's `while(!digitalRead(irq))` loops exit immediately
 * and report success. Stated as its own assertion so the failure message names
 * the mechanism rather than just a number.
 */
static void test_read_error_is_not_truthy(void)
{
    reset_fake();

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    g.read_result = LG_GPIO_NOT_ALLOCATED;   /* -80 */
    uint32_t level = hal.digitalRead(25);
    char detail[200];
    snprintf(detail, sizeof(detail),
             "got %u, which is truthy; RadioLib's TX and CAD waits are "
             "`while(!digitalRead(irq))`, so this exits the wait at once and "
             "reports success", (unsigned)level);

    expect("read error is not truthy", !level, detail);
}

/*
 * A failed gpiochip open must not leave the HAL looking initialised. Today the
 * negative result is STORED as the handle, so every later read returns
 * LG_BAD_HANDLE, and because the retry guard tests `!= -1` a second init()
 * returns immediately believing it succeeded.
 */
static void test_failed_chip_open_does_not_look_initialised(void)
{
    reset_fake();
    g.chip_open_result = LG_BAD_HANDLE;

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();

    expect("failed gpiochip open does not proceed to SPI",
           !g.spi_open_called, "spiBegin() ran after the GPIO open failed");

    /* A retry must actually retry, not short-circuit on a poisoned handle. */
    int opens_before = g.chip_opens;
    hal.init();
    expect("a retry after a failed open really re-attempts",
           g.chip_opens > opens_before,
           "the `!= -1` guard treats a stored negative handle as "
           "'already initialised', so init() never retries");
}

/*
 * Positive lifecycle case, and the one a fail-closed wrapper is most likely to
 * break: the daemon's own TX path clears the packet-received callback, runs a
 * blocking transmit that READS that pin, and reinstalls the callback after
 * (daemon_tx.cpp:117 and :218). A read on a pin whose alert was detached is
 * ORDINARY, not a violation.
 */
static void test_read_after_alert_detach_is_ordinary(void)
{
    reset_fake();

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();

    hal.attachInterrupt(25, NULL, LG_RISING_EDGE);
    hal.detachInterrupt(25);

    g.read_result = 1;
    uint32_t level = hal.digitalRead(25);
    expect("a read after the alert was detached still works",
           level == 1,
           "every LoRa TX clears the callback, reads DIO0 in the blocking "
           "wait, then reinstalls it -- this must not be a violation");

    hal.attachInterrupt(25, NULL, LG_RISING_EDGE);
    expect("the alert can be re-attached after a detach",
           g.claim_alert_result == 0, "re-attach rejected");
}

/*
 * The latch is the only channel a GPIO failure has, and the daemon's exit code
 * hangs off it: lora_init() folds `!gpio_startup_ok()` into g_boot_lock_failed,
 * and daemon_io_runtime.cpp turns that into exit 4 instead of 1. Without that
 * signal a mis-wired or unpermitted box restarts every two seconds forever.
 */
static void test_startup_latch_reports_the_failure(void)
{
    reset_fake();

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    expect("a clean startup leaves the latch clear", hal.gpio_startup_ok(),
           "the latch was already set before anything failed");

    g.read_result = LG_BAD_HANDLE;
    (void)hal.digitalRead(25);
    expect("a startup GPIO failure sets the latch", !hal.gpio_startup_ok(),
           "the failure is invisible to lora_init(), so the daemon would "
           "exit 1 and systemd would restart-spin on it");
}

/*
 * The other side of the same switch. Once the radio is up, a GPIO failure is
 * no longer a configuration problem to report -- it is loss of radio I/O
 * integrity, treated exactly as a failed SPI transfer already is: exit 5, which
 * systemd MAY restart (unlike 3 and 4). Proven in a child process, because the
 * contract is that the call does not return.
 */
static void test_operational_gpio_failure_exits_five(void)
{
    reset_fake();

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
        hal.init();
        hal.gpio_mark_operational();
        g.read_result = LG_BAD_READ;
        (void)hal.digitalRead(25);
        /* Reached only if the failure was swallowed. */
        _exit(0);
    }

    int status = 0;
    bool waited = (pid > 0) && (waitpid(pid, &status, 0) == pid);
    bool exited_five = waited && WIFEXITED(status) &&
                       WEXITSTATUS(status) == LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR;
    char detail[160];
    snprintf(detail, sizeof(detail),
             "expected exit %d, got %s %d", LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR,
             waited && WIFEXITED(status) ? "exit" : "signal/none",
             waited ? (WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status))
                    : -1);
    expect("an operational GPIO failure is restartable-fatal, not a level",
           exited_five, detail);
}

/*
 * The HAL's contract is that an unexpected negative lgpio result means
 * radio-I/O integrity is gone. detachInterrupt() was the one place that broke
 * it: it called lgGpioFree() and lgGpioSetAlertsFunc() and looked at neither
 * result. A detach happens before every LoRa transmission, so a failure there
 * would have been silent on the busiest path in the daemon.
 */
static void test_a_failed_detach_is_not_swallowed(void)
{
    reset_fake();

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    hal.attachInterrupt(25, NULL, LG_RISING_EDGE);

    g.free_result = LG_GPIO_NOT_ALLOCATED;
    hal.detachInterrupt(25);

    expect("a failed lgGpioFree during detach is reported",
           !hal.gpio_startup_ok(),
           "the detach swallowed the error, so the contract that a negative "
           "lgpio result is never ignored does not hold on the TX path");
}

static void test_a_failed_alert_clear_is_not_swallowed(void)
{
    reset_fake();

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    hal.attachInterrupt(25, NULL, LG_RISING_EDGE);

    g.set_alerts_result = LG_BAD_HANDLE;
    hal.detachInterrupt(25);

    expect("a failed lgGpioSetAlertsFunc during detach is reported",
           !hal.gpio_startup_ok(), "the detach swallowed the error");
}

/*
 * A failed gpiochip open must reach the daemon's NON-restartable exit.
 *
 * Found by an upstream diff review, and the reason the earlier tests missed it
 * is worth stating: they stopped at hal.init(). RadioLib does not. init()
 * latches the failure and returns void, then Module::init() and the SX127x
 * chip detection run regardless, and the detection's register read reaches the
 * SPI guard -- which used to kill the process with the RUNTIME code 5 before
 * lora_init() could read the latch and choose the startup code 4. A
 * permanently mis-wired or unpermitted box would then restart every two
 * seconds, which is exactly what code 4 exists to prevent.
 *
 * So this runs the REAL Sx127xDriver::begin() against the REAL pinned RadioLib
 * with the GPIO open failing, in a child process, and asserts the child is
 * still alive to report a latched failure rather than having been killed.
 */
static void test_gpio_open_failure_survives_real_radio_init(void)
{
    reset_fake();

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        g.chip_open_result = LG_NOT_PERMITTED;

        LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
        Module mod(&hal, 8, 25, 5, 24);
        Sx127xDriver driver(&mod, false);

        RadioRfDefaults defaults{};
        defaults.freq_mhz = 433.775f;
        defaults.spreading_factor = 12;
        defaults.bandwidth_khz = 125.0f;
        defaults.sync_word = 0x12;
        defaults.preamble_len = 8;
        defaults.coding_rate = 5;
        defaults.crc_on = true;
        defaults.ldro = -1;
        defaults.power_dbm = 17;

        (void)driver.begin(&defaults);

        /* Reached only if begin() returned instead of the process being
         * killed. 0 means the latch was lost, which would be its own defect. */
        _exit(hal.gpio_startup_ok() ? 0 : LORAHAM_EXIT_LOCK_ERROR);
    }

    int status = 0;
    const bool waited = (pid > 0) && (waitpid(pid, &status, 0) == pid);
    const int code = (waited && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;

    char detail[200];
    snprintf(detail, sizeof(detail),
             "child exited %d; %d is the runtime radio-I/O code, which would "
             "make systemd restart-spin on a permanently broken box",
             code, LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR);

    expect("a GPIO open failure does not become a runtime fatal",
           code != LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR, detail);
    expect("real radio init leaves the startup latch set, so lora_init() can "
           "choose the non-restartable exit",
           code == LORAHAM_EXIT_LOCK_ERROR, detail);
}

/*
 * A GPIO failure names the failing call, the pin and lgpio's own error (text
 * and code): a kit log that says only "lgGpioClaim* failed" cannot tell a busy
 * line from a bad handle, nor which line it was. Every lgpio call of the HAL,
 * once operational (exit 5, message on the FATAL line) and the claim also at
 * startup (latched "[GPIO] startup error:" line, no exit).
 *
 * lgpio frees an alert line that its own thread may still poll, and the kernel
 * then calls the line busy for some milliseconds. Once operational, a call that
 * claims a line is therefore made 50 times while it answers its own code for
 * that (g_claims). Any other call, any other code and the start get one.
 */
enum FailCall { F_CLAIM_IN, F_CLAIM_OUT, F_CLAIM_ALERT, F_SET_ALERTS, F_WRITE, F_READ,
                F_FREE, F_SET_ALERTS_DETACH, F_UNKNOWN_MODE };

/* Returns what the call gave: the level of a read, 1 for a registered callback, else 0. */
static int inject_and_call(LockingPiHal &hal, FailCall c, int code)
{
    switch (c) {
    case F_CLAIM_IN:    g.claim_input_result = code;  hal.pinMode(19, PI_INPUT); break;
    case F_CLAIM_OUT:   g.claim_output_result = code; hal.pinMode(19, PI_OUTPUT); break;
    case F_CLAIM_ALERT: g.claim_alert_result = code;
                        hal.attachInterrupt(19, NULL, LG_RISING_EDGE); return g.callbacks;
    case F_SET_ALERTS:  g.set_alerts_result = code;
                        hal.attachInterrupt(19, NULL, LG_RISING_EDGE); break;
    case F_WRITE:       g.write_result = code; hal.digitalWrite(19, 1); break;
    case F_READ:        g.read_result = code;  return (int)hal.digitalRead(19);
    case F_FREE:        g.free_result = code;  hal.detachInterrupt(19); break;
    case F_SET_ALERTS_DETACH:
                        g.set_alerts_result = code; hal.detachInterrupt(19); break;
    case F_UNKNOWN_MODE: hal.pinMode(19, 99); break;   /* no lgpio call: neither input nor output */
    }
    return 0;
}

/* The three calls that claim a line, each with its own code for a line that may be busy. */
static const struct { FailCall c; int code; const char *name; } g_claims[] = {
    { F_CLAIM_IN,    LG_GPIO_BUSY,          "lgGpioClaimInput" },
    { F_CLAIM_ALERT, LG_BAD_EVENT_REQUEST,  "lgGpioClaimAlert" },
    { F_READ,        LG_GPIO_NOT_ALLOCATED, "lgGpioRead" },
};

#define NOT_LATCHED 99

/* Runs one injected failure in a child; returns the exit code (what the call
 * gave when the HAL went on, NOT_LATCHED when the start then counts as good,
 * -1 without one) and the child's stderr in err. */
static int run_failure_child(FailCall c, int code, bool operational, char *err, size_t errsz)
{
    int fds[2];
    err[0] = '\0';
    if (pipe(fds) != 0)
        return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(10);      /* a HAL that never gives up is a failure, not a hanging test */
        close(fds[0]);
        dup2(fds[1], 2);
        LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
        hal.init();
        if (operational)
            hal.gpio_mark_operational();
        int gave = inject_and_call(hal, c, code);
        if (!operational && hal.gpio_startup_ok())
            gave = NOT_LATCHED;
        fflush(NULL);
        _exit(gave);
    }
    close(fds[1]);
    size_t n = 0;
    ssize_t r;
    while (n + 1 < errsz && (r = read(fds[0], err + n, errsz - 1 - n)) > 0)
        n += (size_t)r;
    err[n] = '\0';
    close(fds[0]);
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

static void test_gpio_failure_names_call_pin_and_error(void)
{
    static const struct { FailCall c; int code; int calls; const char *text; } cases[] = {
        { F_CLAIM_IN,    LG_GPIO_BUSY,         50, "lgGpioClaimInput failed (pin 19: GPIO busy, -79)" },
        { F_CLAIM_ALERT, LG_BAD_EVENT_REQUEST, 50, "lgGpioClaimAlert failed (pin 19: bad event request, -72)" },
        { F_READ,        LG_GPIO_NOT_ALLOCATED, 50, "lgGpioRead failed (pin 19: GPIO not allocated, -80)" },
        { F_CLAIM_IN,    LG_BAD_HANDLE,         1, "lgGpioClaimInput failed (pin 19: fake lgpio error, -5)" },
        { F_CLAIM_ALERT, LG_BAD_HANDLE,         1, "lgGpioClaimAlert failed (pin 19: fake lgpio error, -5)" },
        { F_READ,        LG_BAD_HANDLE,         1, "lgGpioRead failed (pin 19: fake lgpio error, -5)" },
        { F_CLAIM_IN,    LG_GPIO_NOT_ALLOCATED, 1, "lgGpioClaimInput failed (pin 19: GPIO not allocated, -80)" },
        { F_CLAIM_IN,    LG_BAD_EVENT_REQUEST,  1, "lgGpioClaimInput failed (pin 19: bad event request, -72)" },
        { F_CLAIM_ALERT, LG_GPIO_BUSY,          1, "lgGpioClaimAlert failed (pin 19: GPIO busy, -79)" },
        { F_CLAIM_ALERT, LG_GPIO_NOT_ALLOCATED, 1, "lgGpioClaimAlert failed (pin 19: GPIO not allocated, -80)" },
        { F_READ,        LG_BAD_EVENT_REQUEST,  1, "lgGpioRead failed (pin 19: bad event request, -72)" },
        { F_READ,        LG_GPIO_BUSY,          1, "lgGpioRead failed (pin 19: GPIO busy, -79)" },
        { F_CLAIM_OUT,   LG_GPIO_BUSY,          1, "lgGpioClaimOutput failed (pin 19: GPIO busy, -79)" },
        { F_SET_ALERTS,  LG_GPIO_BUSY,          1, "lgGpioSetAlertsFunc failed (pin 19: GPIO busy, -79)" },
        { F_WRITE,       LG_GPIO_BUSY,          1, "lgGpioWrite failed (pin 19: GPIO busy, -79)" },
        { F_FREE,        LG_GPIO_BUSY,          1, "lgGpioFree failed (pin 19: GPIO busy, -79)" },
        { F_SET_ALERTS_DETACH, LG_GPIO_BUSY,    1, "lgGpioSetAlertsFunc (detach) failed (pin 19: GPIO busy, -79)" },
        { F_UNKNOWN_MODE, 0,                    0, "pinMode with an unknown mode 99 (pin 19)" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        reset_fake();
        char err[512], want[200], name[160], detail[700];
        const auto start = std::chrono::steady_clock::now();
        int rc = run_failure_child(cases[i].c, cases[i].code, true, err, sizeof(err));
        /* 2 ms between two tries, or 50 of them are over at once; a sleep never ends early. */
        const bool paused = std::chrono::steady_clock::now() - start >=
                            std::chrono::milliseconds(2 * (cases[i].calls - 1));
        snprintf(want, sizeof(want), "[RADIO] FATAL: %s - aborting", cases[i].text);
        snprintf(name, sizeof(name), "operational: \"%s\", exit 5 after %d call(s)", cases[i].text,
                 cases[i].calls);
        snprintf(detail, sizeof(detail), "exit %d after %d call(s)%s, stderr: %s", rc, *g_failing_calls,
                 paused ? "" : " without a pause", err);
        expect(name, rc == LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR && strstr(err, want) != NULL &&
               *g_failing_calls == cases[i].calls && paused, detail);
    }

    for (const auto &claim : g_claims) {
        reset_fake();
        char err[512], want[200], name[160], detail[700];
        int rc = run_failure_child(claim.c, claim.code, false, err, sizeof(err));
        snprintf(want, sizeof(want), "[GPIO] startup error: %s failed (pin 19: %s, %d)", claim.name,
                 lguErrorText(claim.code), claim.code);
        snprintf(name, sizeof(name), "startup: a failed %s is latched with call, pin and error after one call, no exit",
                 claim.name);
        snprintf(detail, sizeof(detail), "exit %d after %d call(s), stderr: %s", rc, *g_failing_calls, err);
        expect(name, rc == 0 && strstr(err, want) != NULL && *g_failing_calls == 1, detail);
    }
}

static void test_a_line_busy_for_a_moment_does_not_end_the_radio(void)
{
    for (const auto &claim : g_claims) {
        reset_fake();
        g.failures = 3;
        char err[512], name[160], detail[700];
        int rc = run_failure_child(claim.c, claim.code, true, err, sizeof(err));
        /* the read gives the level 1, and the alert has its callback */
        const int gives = claim.c == F_CLAIM_IN ? 0 : 1;
        snprintf(name, sizeof(name), "operational: %s, busy three times, works at the fourth", claim.name);
        snprintf(detail, sizeof(detail), "gave %d after %d call(s), stderr: %s", rc, *g_failing_calls, err);
        expect(name, rc == gives && *g_failing_calls == 4 && strstr(err, "FATAL") == NULL, detail);
    }
}

/* Runs body() in a child with stdout and stderr captured in out; returns the
 * exit code, -1 when the child did not exit by itself. */
static int run_captured_child(void (*body)(void), char *out, size_t outsz)
{
    int fds[2];
    out[0] = '\0';
    if (pipe(fds) != 0)
        return -1;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        body();
        fflush(NULL);
        _exit(0);
    }
    close(fds[1]);
    size_t n = 0;
    ssize_t r;
    while (n + 1 < outsz && (r = read(fds[0], out + n, outsz - 1 - n)) > 0)
        n += (size_t)r;
    out[n] = '\0';
    close(fds[0]);
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return -1;
    return WEXITSTATUS(status);
}

/*
 * At boot the SPI device may appear, or get its group, a moment after the
 * daemon started: init() tries again and the start goes on. The log has the
 * reason once, from the first failure on.
 */
static void init_with_a_late_spi_device(void)
{
    g.spi_open_failures = 2;
    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    hal.init();
    printf("opens=%d startup_ok=%d\n", g.spi_opens, hal.gpio_startup_ok());
}

static void test_spi_device_that_comes_late_is_opened(void)
{
    reset_fake();
    char out[900], detail[1000];
    int rc = run_captured_child(init_with_a_late_spi_device, out, sizeof(out));
    snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);
    expect("SPI device late: the third open is taken, no startup failure",
           rc == 0 && strstr(out, "opens=3 startup_ok=1\n"), detail);
    const char *line = strstr(out, "could not be opened");
    expect("SPI device late: the log names the failed open, once",
           line && !strstr(line + 1, "could not be opened"), detail);
}

/*
 * A Pi without a usable SPI device (SPI switched off, or no right to open it),
 * through the daemon's own lora_init(): the start tries for its five seconds,
 * then fails as a startup prerequisite (exit 4, which systemd does not
 * restart). The log names the device and the remedy and does not blame the
 * module or the wiring. On an SX1262, where RadioLib would look for the chip
 * for ten seconds more: the start ends before the first pin is claimed.
 */
static void lora_init_without_spi(void)
{
    daemon_band_resolve(RADIO_BAND_433);
    daemon_set_hardware_preset("waveshare-sx1262");
    if (!daemon_hardware_profile_resolve(433))
        printf("profile not resolved\n");
    g.spi_open_failures = -1;
    lora_init();
    printf("output claims=%d\n", g.output_claims);
    fflush(NULL);
    _exit(daemon_radio_boot_lock_failed() ? LORAHAM_EXIT_LOCK_ERROR : EXIT_FAILURE);
}

static void test_no_spi_device_is_a_startup_failure_that_names_it(void)
{
    reset_fake();
    char out[2000], detail[2200];
    const auto t0 = std::chrono::steady_clock::now();
    int rc = run_captured_child(lora_init_without_spi, out, sizeof(out));
    const auto took = std::chrono::steady_clock::now() - t0;
    snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);

    const char *open_line = strstr(out, "[SPI] /dev/spidev0.0 could not be opened (fake lgpio error)");
    const char *init_line = strstr(out, "init FAILED: a GPIO, SPI or USB call failed at the start");
    expect("no SPI device: lora_init() ends as a startup prerequisite failure (exit 4)",
           rc == LORAHAM_EXIT_LOCK_ERROR, detail);
    expect("no SPI device: it was tried for five seconds first", took >= std::chrono::seconds(5), detail);
    expect("no SPI device: the open's line names the device, lgpio's error and both remedies",
           open_line && strstr(out, "dtparam=spi=on") && strstr(out, "group spi"), detail);
    expect("no SPI device: the init line points to that line, nothing blames the module or the wiring",
           init_line && open_line && open_line < init_line && !strstr(out, "diagnosis") && !strstr(out, "FATAL"),
           detail);
    expect("no SPI device: RadioLib does not look for a chip", strstr(out, "output claims=0\n") != NULL, detail);
}

/* Once the radio is operational a lost device is no startup failure: one try,
 * and the next transfer ends the process the restartable way. */
static void transfer_without_spi_while_operational(void)
{
    uint8_t b[2] = { 0x42, 0 };
    LockingPiHal hal(1, 2000000, 0, 0, fake_flock);   /* CE1: /dev/spidev0.1 */
    hal.init();
    hal.gpio_mark_operational();
    hal.spiEnd();
    g.spi_open_failures = -1;
    hal.spiBegin();
    printf("opens=%d\n", g.spi_opens);
    fflush(NULL);
    hal.spiBeginTransaction();
    hal.spiTransfer(b, sizeof(b), b);
}

static void test_spi_open_failure_while_operational_is_fatal(void)
{
    reset_fake();
    char out[900], detail[1000];
    int rc = run_captured_child(transfer_without_spi_while_operational, out, sizeof(out));
    snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);
    expect("operational, SPI device gone: one try, then exit 5 with the device in the last line",
           rc == LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR && strstr(out, "opens=2\n") &&
           strstr(out, "[RADIO] FATAL: SPI device /dev/spidev0.1 is not open"), detail);
}

/*
 * No SX127x behind the profile's pins: begin() fails, and one diagnosis line
 * says whether nothing answers or another chip does. The diagnosis reads the
 * chip once more, and RadioLib closed the HAL when it found none: that read
 * must not count as a GPIO or SPI fault, or the daemon ends with another exit
 * code than a missing chip has.
 */
static bool g_kernel_cs;

static void begin_and_diagnose_without_sx127x(void)
{
    daemon_set_hardware_preset("loraham");
    printf("profile %d\n", daemon_hardware_profile_resolve(433));

    LockingPiHal hal(0, 2000000, 0, 0, fake_flock);
    Module mod(&hal, g_kernel_cs ? RADIOLIB_NC : 8, 25, 5, 24);
    Sx127xDriver driver(&mod, false);
    RadioRfDefaults defaults{};
    defaults.freq_mhz = 433.775f;
    defaults.spreading_factor = 12;
    defaults.bandwidth_khz = 125.0f;
    defaults.sync_word = 0x12;
    defaults.preamble_len = 8;
    defaults.coding_rate = 5;
    defaults.crc_on = true;
    defaults.ldro = -1;
    defaults.power_dbm = 17;

    int state = driver.begin(&defaults);
    sx127x_diagnose_begin_failure(&mod, &hal, "433", state);
    printf("state=%d startup_ok=%d\n", state, hal.gpio_startup_ok());
}

static void test_missing_sx127x_is_diagnosed_and_no_gpio_fault(void)
{
    static const struct {
        const char *name;
        bool kernel_cs;
        char id;
        const char *says;
    } T[] = {
        { "no chip, chip select by GPIO", false, 0x00, "no answer on CS=BCM8" },
        { "no chip, chip select by the kernel", true, 0x00, "no answer on CS=BCM8" },
        { "another chip, chip select by GPIO", false, 0x24, "chip answers with ID 0x24" },
        { "another chip, chip select by the kernel", true, 0x24, "chip answers with ID 0x24" },
    };

    for (const auto &e : T) {
        reset_fake();
        g.chip_id = e.id;
        g_kernel_cs = e.kernel_cs;
        char out[1500], detail[1700], want[60], name[120];
        int rc = run_captured_child(begin_and_diagnose_without_sx127x, out, sizeof(out));
        snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);
        snprintf(want, sizeof(want), "state=%d startup_ok=1\n", RADIOLIB_ERR_CHIP_NOT_FOUND);

        snprintf(name, sizeof(name), "%s: the diagnosis says so", e.name);
        expect(name, strstr(out, e.says) != NULL, detail);
        snprintf(name, sizeof(name), "%s: no GPIO or SPI fault", e.name);
        expect(name, rc == 0 && strstr(out, want) && !strstr(out, "startup error") && !strstr(out, "FATAL"),
               detail);
    }
}

/* The SPI device does not open again for that read: nothing was read, so
 * nothing is said about the module. */
static void test_diagnosis_without_the_spi_device_blames_no_module(void)
{
    reset_fake();
    g.spi_opens_good = 1;
    char out[1500], detail[1700];
    int rc = run_captured_child(begin_and_diagnose_without_sx127x, out, sizeof(out));
    snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);
    expect("no chip, then no SPI device: the diagnosis does not blame the module",
           rc == 0 && strstr(out, "diagnosis") && strstr(out, "could not be opened") && !strstr(out, "module missing"),
           detail);
}

/* The same when the GPIO chip does not open again. */
static void test_diagnosis_without_the_gpio_chip_blames_no_module(void)
{
    reset_fake();
    g.chip_opens_good = 1;
    char out[1500], detail[1700];
    int rc = run_captured_child(begin_and_diagnose_without_sx127x, out, sizeof(out));
    snprintf(detail, sizeof(detail), "exit %d, output: %s", rc, out);
    expect("no chip, then no GPIO chip: the diagnosis does not blame the module",
           rc == 0 && strstr(out, "diagnosis") && strstr(out, "lgGpiochipOpen failed") && !strstr(out, "module missing"),
           detail);
}

int main(void)
{
    test_read_error_is_not_a_level();
    test_read_error_is_not_truthy();
    test_failed_chip_open_does_not_look_initialised();
    test_read_after_alert_detach_is_ordinary();
    test_startup_latch_reports_the_failure();
    test_operational_gpio_failure_exits_five();
    test_a_failed_detach_is_not_swallowed();
    test_gpio_open_failure_survives_real_radio_init();
    test_a_failed_alert_clear_is_not_swallowed();
    test_gpio_failure_names_call_pin_and_error();
    test_a_line_busy_for_a_moment_does_not_end_the_radio();
    test_spi_device_that_comes_late_is_opened();
    test_no_spi_device_is_a_startup_failure_that_names_it();
    test_spi_open_failure_while_operational_is_fatal();
    test_missing_sx127x_is_diagnosed_and_no_gpio_fault();
    test_diagnosis_without_the_spi_device_blames_no_module();
    test_diagnosis_without_the_gpio_chip_blames_no_module();

    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}

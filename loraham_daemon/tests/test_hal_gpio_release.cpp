/*
 * GPIO line release on shutdown (restart race).
 *
 * A stopping daemon releases its GPIO pin locks and then its instance lock. A
 * new instance that gets both locks claims the same GPIO lines at once. The
 * lines must therefore be free before the pin locks go: if the stopping
 * process still holds them, the kernel answers the new claim with EBUSY
 * (lgpio LG_GPIO_BUSY) and the new instance aborts with "lgGpioClaim* failed".
 *
 * The fake lgpio below keeps one owner per line, like the kernel: a claim of a
 * line another open chip handle holds is LG_GPIO_BUSY, and closing a chip
 * handle frees its lines (lgpio's _lgGpiochipClose() does the same).
 *
 *   T1: a HAL destroyed the way the daemon destroys it (std::unique_ptr
 *       <RadioLibHal>::reset()) leaves no line claimed, and a second HAL --
 *       the restart -- claims the same lines without aborting.
 *   T2: through daemon_radio_shutdown_cleanup(): the chip handle is closed
 *       during the cleanup, while every GPIO pin lock is still held.
 */

#include "../locking_pihal.h"
#include "../daemon_band.h"
#include "../daemon_ch341_runtime.h"
#include "../daemon_gpio_lock.h"
#include "../daemon_high_power_boot.h"
#include "../daemon_led.h"
#include "../daemon_log.h"
#include "../daemon_ocp_boot.h"
#include "../daemon_radio_runtime.h"
#include "../daemon_tx_async_runtime.h"
#include "../hardware_profile.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <memory>

#include "test_tmpdir.h"

#ifndef LG_GPIO_BUSY
#define LG_GPIO_BUSY -79   /* lgpio.h: "GPIO busy" */
#endif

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

/* The radio's lines: two outputs, two inputs, one alert (IRQ). */
static const int k_pins[] = { 6, 7, 12, 16, 19 };
static const size_t k_npins = sizeof(k_pins) / sizeof(k_pins[0]);
#define PIN_OUT_A 6
#define PIN_OUT_B 16
#define PIN_IN_A  7
#define PIN_IN_B  12
#define PIN_IRQ   19

static char g_tmpdir[TEST_TMP_DIR_MAX + 1];

/* ---- fake lgpio with per-line ownership ---------------------------------- */

namespace {

struct FakeChip {
    int  next_handle = 7;
    bool open[64] = {};
    int  owner[64] = {};          /* 0 = free, else the chip handle */
    int  closes = 0;
    /* T2 probe: set while daemon_radio_shutdown_cleanup() runs. */
    bool probe_locks = false;
    int  closes_in_cleanup = 0;
    int  closes_with_all_locks_held = 0;
};

FakeChip g;

bool pin_lock_held_elsewhere(int pin)
{
    char path[TEST_TMP_DIR_MAX + 40];
    snprintf(path, sizeof(path), "%s/gpio%d.lock", g_tmpdir, pin);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool held = flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    close(fd);
    return held;
}

int claim(int handle, int gpio)
{
    if (gpio < 0 || gpio >= 64 || handle < 0 || handle >= 64 || !g.open[handle])
        return LG_BAD_HANDLE;
    int o = g.owner[gpio];
    if (o != 0 && o != handle && g.open[o])
        return LG_GPIO_BUSY;
    g.owner[gpio] = handle;
    return 0;
}

}  /* namespace */

extern "C" {

int lgGpiochipOpen(int)
{
    int h = g.next_handle++;
    g.open[h] = true;
    return h;
}

int lgGpiochipClose(int handle)
{
    if (handle < 0 || handle >= 64 || !g.open[handle])
        return LG_BAD_HANDLE;
    g.closes++;
    if (g.probe_locks) {
        g.closes_in_cleanup++;
        bool all = true;
        for (size_t i = 0; i < k_npins; i++)
            all = all && pin_lock_held_elsewhere(k_pins[i]);
        if (all)
            g.closes_with_all_locks_held++;
    }
    for (int i = 0; i < 64; i++)
        if (g.owner[i] == handle)
            g.owner[i] = 0;
    g.open[handle] = false;
    return 0;
}

int lgGpioClaimInput(int h, int, int gpio)          { return claim(h, gpio); }
int lgGpioClaimOutput(int h, int, int gpio, int)    { return claim(h, gpio); }
int lgGpioClaimAlert(int h, int, int, int gpio, int) { return claim(h, gpio); }
int lgGpioFree(int h, int gpio)
{
    if (gpio >= 0 && gpio < 64 && g.owner[gpio] == h)
        g.owner[gpio] = 0;
    return 0;
}
int lgGpioRead(int, int)                       { return 0; }
int lgGpioWrite(int, int, int)                 { return 0; }
int lgGpioSetAlertsFunc(int, int, lgGpioAlertsFunc_t, void *) { return 0; }

int lgTxPwm(int, int, float, float, int, int) { return 0; }

int lgSpiOpen(int, int, int, int) { return 11; }
int lgSpiClose(int)               { return 0; }
int lgSpiXfer(int, const char *, char *rx, int count)
{
    if (rx) memset(rx, 0, (size_t)count);
    return count;
}

const char *lguErrorText(int)  { return "fake lgpio error"; }
void        lguSleep(double)   { }
uint64_t    lguTimestamp(void) { return 0; }

}  /* extern "C" */

/* ---- the daemon pieces daemon_radio_runtime.cpp calls --------------------- */

DaemonHardwareProfile daemon_hw_profile;
static DaemonBandDescriptor g_band;
const DaemonBandDescriptor *daemon_band(void) { return &g_band; }
const char *daemon_instance_id(void) { return nullptr; }
bool daemon_high_power_enabled(void) { return false; }
int daemon_ocp_effective_ma(DaemonChipFamily) { return 100; }
int daemon_led_pin_configured(void) { return 0; }
void daemon_led_shutdown(void) { }
void daemon_ch341_shutdown(void) { }
void daemon_tx_async_runtime_init(void) { }
void daemon_tx_async_runtime_shutdown(void) { }
void daemon_debug_ctx(const char *, const char *, ...) { }
void daemon_debug_band(const char *, const char *, ...) { }

static int fake_flock(int, int) { return 0; }

static void reset_fake(void)
{
    g = FakeChip();
}

static int lines_claimed(void)
{
    int n = 0;
    for (size_t i = 0; i < k_npins; i++)
        if (g.owner[k_pins[i]] != 0 && g.open[g.owner[k_pins[i]]])
            n++;
    return n;
}

/* What a radio boot does to the lines: outputs, inputs, the IRQ alert. */
static void claim_radio_lines(RadioLibHal *hal)
{
    hal->init();
    dynamic_cast<DaemonHalControl *>(hal)->gpio_mark_operational();
    hal->pinMode(PIN_OUT_A, hal->GpioModeOutput);
    hal->pinMode(PIN_OUT_B, hal->GpioModeOutput);
    hal->pinMode(PIN_IN_A, hal->GpioModeInput);
    hal->pinMode(PIN_IN_B, hal->GpioModeInput);
    hal->attachInterrupt(PIN_IRQ, nullptr, hal->GpioInterruptRising);
}

/* ---- T1 ------------------------------------------------------------------ */

static void test_destroyed_hal_frees_lines_and_restart_claims(void)
{
    reset_fake();

    std::unique_ptr<RadioLibHal> a(new LockingPiHal(0, 2000000, 0, 0, fake_flock));
    claim_radio_lines(a.get());
    char detail[96];
    snprintf(detail, sizeof(detail), "%d of %zu lines claimed", lines_claimed(), k_npins);
    expect("the running HAL holds every radio line",
           lines_claimed() == (int)k_npins, detail);

    a.reset();   /* as radio_controller_shutdown() does */
    snprintf(detail, sizeof(detail), "%d line(s) still claimed after the HAL was destroyed",
             lines_claimed());
    expect("a destroyed HAL leaves no line claimed", lines_claimed() == 0, detail);

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        /* The restart: it got the locks, so it claims at once. A busy line
         * is a runtime fatal (exit 5) in the HAL. */
        std::unique_ptr<RadioLibHal> b(new LockingPiHal(0, 2000000, 0, 0, fake_flock));
        claim_radio_lines(b.get());
        fflush(NULL);
        _exit(lines_claimed() == (int)k_npins ? 0 : 1);
    }
    int status = 0;
    bool waited = (pid > 0) && (waitpid(pid, &status, 0) == pid);
    bool ok = waited && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    snprintf(detail, sizeof(detail), "restart child %s %d (5 = lgGpioClaim* fatal)",
             waited && WIFEXITED(status) ? "exit" : "signal/none",
             waited ? (WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status)) : -1);
    expect("a restart after the HAL was destroyed claims every line", ok, detail);
}

/* ---- T2 ------------------------------------------------------------------ */

static void test_shutdown_frees_lines_before_pin_locks(void)
{
    reset_fake();

    bool locked = daemon_gpio_locks_acquire(k_pins, k_npins);
    expect("pin locks acquired in the test directory", locked, "acquire failed");
    if (!locked)
        return;

    radio_controller.tag = "868";
    radio_controller.hal.reset(new LockingPiHal(0, 2000000, 0, 0, fake_flock));
    radio_controller.hal_ctl = dynamic_cast<DaemonHalControl *>(radio_controller.hal.get());
    claim_radio_lines(radio_controller.hal.get());

    g.probe_locks = true;
    daemon_radio_shutdown_cleanup();
    g.probe_locks = false;

    char detail[128];
    snprintf(detail, sizeof(detail), "chip closed %d time(s) during the cleanup",
             g.closes_in_cleanup);
    expect("the shutdown cleanup closes the GPIO chip handle",
           g.closes_in_cleanup == 1, detail);
    snprintf(detail, sizeof(detail), "%d of %d close(s) with every pin lock still held",
             g.closes_with_all_locks_held, g.closes_in_cleanup);
    expect("the lines are freed while every pin lock is still held",
           g.closes_in_cleanup > 0 &&
           g.closes_with_all_locks_held == g.closes_in_cleanup, detail);
    snprintf(detail, sizeof(detail), "%d line(s) claimed after the cleanup", lines_claimed());
    expect("no line is claimed after the shutdown cleanup", lines_claimed() == 0, detail);
    expect("the pin locks are released by the cleanup",
           daemon_gpio_locks_held() == 0, "pin locks still held");
}

int main(void)
{
    test_tmp_dir(g_tmpdir, sizeof(g_tmpdir), "loraham-gpio-release");
    mkdir(g_tmpdir, 0755);
    setenv("LORAHAM_RUNTIME_DIR", g_tmpdir, 1);

    test_destroyed_hal_frees_lines_and_restart_claims();
    test_shutdown_frees_lines_before_pin_locks();

    for (size_t i = 0; i < k_npins; i++) {
        char path[TEST_TMP_DIR_MAX + 40];
        snprintf(path, sizeof(path), "%s/gpio%d.lock", g_tmpdir, k_pins[i]);
        unlink(path);
    }
    char spi[TEST_TMP_DIR_MAX + 20];
    snprintf(spi, sizeof(spi), "%s/spi0.lock", g_tmpdir);
    unlink(spi);
    rmdir(g_tmpdir);

    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail == 0 ? 0 : 1;
}

#ifndef LORAHAM_LOCKING_PIHAL_H
#define LORAHAM_LOCKING_PIHAL_H

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hal/RPi/PiHal.h"
#include "daemon_hal_control.h"
#include "loraham_runtime.h"

/*
 * PiHal that serializes every SPI transaction across processes (and across
 * bands within one process) using a process-shared advisory flock.
 *
 * Why this is the correct interception point:
 *   RadioLib's Module brackets each transfer as
 *       spiBeginTransaction(); CS-low; spiTransfer(); CS-high; spiEndTransaction();
 *   (RadioLib/src/Module.cpp). Taking the lock in spiBeginTransaction() and
 *   releasing it in spiEndTransaction() protects exactly one complete SPI
 *   transaction -- never the whole daemon lifetime. The bus is free between
 *   transactions, so complete transactions to the two radios (each on its own
 *   CS line) may interleave, which is what a shared SPI bus permits.
 *
 * Why per-instance descriptors:
 *   Each radio constructs its own LockingPiHal with its own open descriptor on
 *   the same lock file; flock() on distinct open file descriptions is mutually
 *   exclusive, giving correct serialization between two separate per-band
 *   daemons sharing /dev/spidev0.0.
 *
 * FAIL CLOSED (production invariant):
 *   No SPI transfer may proceed unless the process-shared lock is confirmed
 *   held. If the trusted lock directory/file cannot be opened, spi_lock_ready()
 *   returns false and the daemon refuses to start that radio. There is no /tmp
 *   fallback. A hard (non-EINTR) flock() failure, or any attempt to transfer
 *   without the lock held, triggers a controlled fatal exit rather than an
 *   unsynchronized bus access.
 *
 * Lock ordering: callers hold the per-band radio_mutex before any SPI call, and
 * this flock is the lowest-level lock taken last -- no inverse path, no deadlock.
 */
/* SPI transactions are µs–ms; 2 s of contention on the shared bus lock can
 * only mean a wedged peer process. */
#define LORAHAM_SPI_LOCK_TIMEOUT_MS 2000L

/* How long the start tries to open the SPI device, and the pause between two
 * tries: at boot udev may create /dev/spidev0.N, or give it its group, a moment
 * after the daemon started. An engineering choice, not a measured time. */
#define LORAHAM_SPI_OPEN_WAIT_MS 5000L
#define LORAHAM_SPI_OPEN_PAUSE_MS 200L

/* How often a GPIO line that is busy is claimed, and the pause between two
 * tries. lgpio closes an alert line that its own thread may still poll, and the
 * kernel keeps such a line until that poll returns: on a loaded computer the
 * next claim can come too early. lgpio itself does not try again; this daemon
 * does. An engineering choice: about ten times the longest wait measured. */
#define LORAHAM_GPIO_BUSY_TRIES 50
#define LORAHAM_GPIO_BUSY_PAUSE_MS 2L

class LockingPiHal : public PiHal, public DaemonHalControl {
  public:
    /* flock_fn is injectable for tests; production uses the real flock(). */
    LockingPiHal(uint8_t spiChannel, uint32_t spiSpeed = 2000000,
                 uint8_t spiDevice = 0, uint8_t gpioDevice = 0,
                 loraham_flock_fn flock_fn = flock)
      : PiHal(spiChannel, spiSpeed, spiDevice, gpioDevice),
        _ownSpiDevice(spiDevice), _ownSpiChannel(spiChannel),
        _ownSpiSpeed(spiSpeed), _ownGpioDevice(gpioDevice), _flock(flock_fn) {
        open_lock();
    }

    ~LockingPiHal() override {
        /* Release this HAL's GPIO claims before the daemon releases its pin and
         * instance locks. */
        LockingPiHal::term();
        if (_lockFd >= 0) {
            /* Best-effort at teardown; the kernel releases the lock on close. */
            _flock(_lockFd, LOCK_UN);
            close(_lockFd);
            _lockFd = -1;
        }
    }

    LockingPiHal(const LockingPiHal &) = delete;
    LockingPiHal &operator=(const LockingPiHal &) = delete;

    /* True only if the process-shared SPI lock file was established. The daemon
     * must refuse to start a radio whose HAL is not lock-ready (fail closed). */
    bool spi_lock_ready() const override { return _lockFd >= 0; }

    void spiBeginTransaction() override {
        /* Recursion guard: RadioLib does not nest transactions, but a depth
         * counter keeps a (hypothetical) nested begin/end pair from releasing
         * the lock early. Per-band SPI is serialized by radio_mutex, so the
         * counter is only ever touched by one thread per instance. */
        if (_depth++ == 0) {
            if (_lockFd < 0)
                fatal("SPI lock unavailable (fail-closed)");

            /* Bounded: a live-but-wedged peer must not block
             * this daemon forever. Expiry is fatal — systemd restarts a
             * dead process; it cannot see a silently hung one. */
            if (loraham_flock_acquire_ex_deadline(_lockFd, _flock,
                    LORAHAM_SPI_LOCK_TIMEOUT_MS) != 0) {
                if (errno == ETIMEDOUT)
                    fatal("SPI lock not acquired within the deadline "
                          "(peer wedged?)");
                fatal("flock(LOCK_EX) failed hard");
            }

            _held = true;
        }
    }

    /* SPI ownership: the base PiHal prints and SWALLOWS
     * lgSpiXfer/lgSpiOpen errors, so a RadioLib setter can report success
     * after the bus transfer failed. This HAL owns the SPI handle itself and
     * fails closed: a device that cannot be opened at the start is a startup
     * failure like a GPIO chip that cannot (latched, see spiTransfer()), a
     * transfer failure is fatal — silent register corruption is never an
     * option. */
    int16_t spiBegin() override {
        if (_ownSpiHandle >= 0)
            return RADIOLIB_ERR_NONE;

        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(LORAHAM_SPI_OPEN_WAIT_MS);

        bool told = false;
        while ((_ownSpiHandle = lgSpiOpen(_ownSpiDevice, _ownSpiChannel,
                                          _ownSpiSpeed, 0)) < 0) {
            /* At the first failure, not after the wait: whoever looks into
             * the log meanwhile finds the reason. */
            if (!told)
                fprintf(stderr, "[SPI] /dev/spidev%u.%u could not be opened (%s): "
                        "switch SPI on (dtparam=spi=on in config.txt, then "
                        "reboot) or let this user use it (group spi)%s\n",
                        (unsigned)_ownSpiDevice, (unsigned)_ownSpiChannel,
                        lguErrorText(_ownSpiHandle),
                        _gpioOperational ? "" : "; trying again for a few seconds");
            told = true;

            if (_gpioOperational || std::chrono::steady_clock::now() >= deadline) {
                _startupFailed = true;
                return RADIOLIB_ERR_SPI_CMD_FAILED;
            }
            std::this_thread::sleep_for(
                std::chrono::milliseconds(LORAHAM_SPI_OPEN_PAUSE_MS));
        }
        return RADIOLIB_ERR_NONE;
    }

    int16_t spiEnd() override {
        if (_ownSpiHandle >= 0) {
            lgSpiClose(_ownSpiHandle);
            _ownSpiHandle = -1;
        }
        return RADIOLIB_ERR_NONE;
    }

    int16_t spiTransfer(uint8_t *out, size_t len, uint8_t *in) override {
        /*
         * A GPIO or SPI open that already failed during startup must not be
         * turned into a RUNTIME fatal here.
         *
         * For the GPIO chip init() latches the failure and returns
         * RADIOLIB_ERR_NONE, so RadioLib carries on: Module::init() and the
         * SX127x chip detection run regardless, and the detection's register
         * read arrives at this guard. Exiting 5 from here
         * killed the process before lora_init() could inspect the latch and
         * choose exit 4, which systemd does not restart -- so a permanently
         * mis-wired or unpermitted box restarted every two seconds, which is
         * precisely what exit 4 exists to prevent.
         *
         * The transfer is still refused. It simply fails the initialisation
         * rather than the process, and the startup path decides the exit code.
         */
        if (_startupFailed && !_gpioOperational) {
            if (in)
                memset(in, 0, len);
            return RADIOLIB_ERR_NONE;
        }

        /* Hard invariant: never touch the shared SPI bus without the lock. */
        if (!_held)
            fatal("SPI transfer without the lock held");

        if (_ownSpiHandle < 0) {
            /* The last line of the log: it names the device, not a bus fault. */
            char why[96];
            snprintf(why, sizeof(why), "SPI device /dev/spidev%u.%u is not open "
                     "(see the [SPI] line above)",
                     (unsigned)_ownSpiDevice, (unsigned)_ownSpiChannel);
            fatal(why);
        }

        int result = lgSpiXfer(_ownSpiHandle, (char *)out, (char *)in, len);
        if (result < 0) {
            fprintf(stderr, "[SPI] lgSpiXfer failed: %s\n",
                    lguErrorText(result));
            fatal("SPI transfer failed (bus error)");
        }
        return RADIOLIB_ERR_NONE;
    }

    void spiEndTransaction() override {
        if (_depth > 0 && --_depth == 0) {
            /* Bookkeeping first so state stays consistent on the fatal path. */
            _held = false;
            if (_lockFd >= 0 &&
                loraham_flock_release(_lockFd, _flock) != 0) {
                /* A failed unlock would leave the kernel lock held while we
                 * believe it released -- that could wedge the peer band. Treat
                 * it as fatal: exit via the lock-error path so process teardown
                 * closes the fd and the kernel releases the lock. */
                fatal("flock(LOCK_UN) failed hard");
            }
        }
    }

    /* ---- GPIO ownership ------------------------------------------------
     * Same reasoning as the SPI ownership above, and the same failure. The
     * base PiHal logs a failed lgpio call and carries on, and its digitalRead
     * returns lgGpioRead()'s int through a uint32_t -- so a negative error
     * code (LG_BAD_HANDLE is -5) comes back as 4294967291, which every
     * RadioLib caller reads as a logic HIGH. That is not a cosmetic wart:
     *
     *   SX127x::transmit() waits `while(!digitalRead(irq))`. A truthy error
     *   makes the condition false, the wait loop never runs once, and control
     *   falls through to finishTransmit() -- which returns SUCCESS and puts
     *   the radio in standby. The transmission is cut short on air and the
     *   daemon logs the frame as sent. scanChannel() has the same shape and
     *   returns CHANNEL_FREE, so a broken GPIO tells listen-before-talk the
     *   channel is clear.
     *
     * Worse, the base init() STORES the negative result as the handle, so
     * every later read fails the same way for the life of the process, and
     * its `if(_gpioHandle != -1) return;` guard then treats that poisoned
     * handle as "already initialised" and refuses to retry.
     *
     * So this HAL owns the GPIO handle exactly as it owns the SPI handle. A
     * negative lgpio result is never an electrical level. Before the radio is
     * operational it latches a startup failure (the daemon must then refuse
     * READY and exit non-restartable, rather than restart-loop on a box whose
     * wiring is wrong); after it, radio I/O integrity is lost and we exit the
     * restartable way, as the SPI path already does.
     *
     * NOTE on pull-up flags: PiHal keeps `pinFlags` private and only
     * pullUpDown() ever writes it. Nothing in this daemon or in the SX127x
     * path calls pullUpDown, so the flags are always 0 -- which is what is
     * passed below. If a profile ever needs pulls, this is the place.
     *
     * RadioLib 8 gives the HAL methods a status return. They return
     * RADIOLIB_ERR_NONE, because the failures are handled above (latched,
     * fatal or zero-filled); the exception is an SPI device that cannot be
     * opened. Module::init() stops at that error, so RadioLib does not look for
     * a chip, which takes ten seconds and more on an SX1262. */

    int16_t init() override {
        if (_ownGpioHandle >= 0)
            return RADIOLIB_ERR_NONE;

        int handle = lgGpiochipOpen(_ownGpioDevice);
        if (handle < 0) {
            fprintf(stderr, "[GPIO] lgGpiochipOpen failed: %s\n",
                    lguErrorText(handle));
            /* Deliberately do NOT store the negative result: a later init()
             * must really retry, and no read may ever run against it. */
            _startupFailed = true;
            return RADIOLIB_ERR_NONE;
        }

        _ownGpioHandle = handle;
        return spiBegin();
    }

    int16_t term() override {
        /* The base term() closes PiHal's own private handle, which this class
         * never opens -- it would close -1 and leave ours dangling. */
        spiEnd();
        if (_ownGpioHandle >= 0) {
            lgGpiochipClose(_ownGpioHandle);
            _ownGpioHandle = -1;
        }
        return RADIOLIB_ERR_NONE;
    }

    void pinMode(uint32_t pin, uint32_t mode) override {
        if (pin == RADIOLIB_NC)
            return;
        if (!gpio_ready("pinMode"))
            return;

        int result;
        switch (mode) {
            case PI_INPUT:
                result = claim_line(LG_GPIO_BUSY, [&] {
                    return lgGpioClaimInput(_ownGpioHandle, 0, (int)pin);
                });
                break;
            case PI_OUTPUT:
                result = lgGpioClaimOutput(_ownGpioHandle, 0, (int)pin, LG_HIGH);
                break;
            default: {
                char why[96];
                snprintf(why, sizeof(why), "pinMode with an unknown mode %u (pin %u)",
                         (unsigned)mode, (unsigned)pin);
                gpio_failure(why);
                return;
            }
        }

        if (result < 0)
            gpio_call_failed(mode == PI_INPUT ? "lgGpioClaimInput" : "lgGpioClaimOutput",
                             pin, result);
    }

    void digitalWrite(uint32_t pin, uint32_t value) override {
        if (pin == RADIOLIB_NC)
            return;
        if (!gpio_ready("digitalWrite"))
            return;

        int result = lgGpioWrite(_ownGpioHandle, (int)pin, (int)value);
        if (result < 0)
            gpio_call_failed("lgGpioWrite", pin, result);
    }

    uint32_t digitalRead(uint32_t pin) override {
        if (pin == RADIOLIB_NC)
            return 0;
        if (!gpio_ready("digitalRead"))
            return 0;

        int result = claim_line(LG_GPIO_NOT_ALLOCATED, [&] {
            return lgGpioRead(_ownGpioHandle, (int)pin);
        });
        if (result < 0) {
            gpio_call_failed("lgGpioRead", pin, result);
            /* Startup path only (gpio_failure() does not return once
             * operational). LOW is the safe answer: it lets a bounded wait
             * time out, whereas HIGH manufactures a finished TX or a free
             * channel. */
            return 0;
        }

        return (uint32_t)result;
    }

    void attachInterrupt(uint32_t interruptNum, void (*interruptCb)(void),
                         uint32_t mode) override {
        if ((interruptNum == RADIOLIB_NC) || (interruptNum > PI_MAX_USER_GPIO))
            return;
        if (!gpio_ready("attachInterrupt"))
            return;

        int result = claim_line(LG_BAD_EVENT_REQUEST, [&] {
            return lgGpioClaimAlert(_ownGpioHandle, 0, (int)mode,
                                    (int)interruptNum, -1);
        });
        if (result < 0) {
            /* An unregistered RX callback is silent deafness: the radio
             * reports READY and no packet ever arrives. The base class only
             * printed here. */
            gpio_call_failed("lgGpioClaimAlert", interruptNum, result);
            return;
        }

        interruptEnabled[interruptNum] = true;
        interruptCallbacks[interruptNum] = interruptCb;
        interruptModes[interruptNum] =
            (mode == this->GpioInterruptFalling) ? LG_LOW : LG_HIGH;

        result = lgGpioSetAlertsFunc(_ownGpioHandle, (int)interruptNum,
                                     lgpioAlertHandler, (void *)this);
        if (result < 0)
            gpio_call_failed("lgGpioSetAlertsFunc", interruptNum, result);
    }

    void detachInterrupt(uint32_t interruptNum) override {
        if ((interruptNum == RADIOLIB_NC) || (interruptNum > PI_MAX_USER_GPIO))
            return;
        if (!gpio_ready("detachInterrupt"))
            return;

        interruptEnabled[interruptNum] = false;
        interruptModes[interruptNum] = 0;
        interruptCallbacks[interruptNum] = NULL;

        /* Freeing the alert leaves the line unclaimed. A later digitalRead on
         * it is ORDINARY, not a violation: every LoRa TX clears the packet
         * callback, reads DIO0 in the blocking wait, and reinstalls it
         * afterwards. lgGpioRead() claims an unallocated line as input before
         * reading, and lgpio's same-mode claim is idempotent, so the
         * attach -> detach -> blocking read -> re-attach lifecycle is valid.
         * The claim that follows may find the line busy for a moment, see
         * claim_line().
         *
         * Both results are checked. The contract of this HAL is that an
         * unexpected negative lgpio result means radio-I/O integrity is gone;
         * swallowing it here would have been the one place that quietly broke
         * that rule. */
        int result = lgGpioFree(_ownGpioHandle, (int)interruptNum);
        if (result < 0)
            gpio_call_failed("lgGpioFree", interruptNum, result);

        result = lgGpioSetAlertsFunc(_ownGpioHandle, (int)interruptNum, NULL, NULL);
        if (result < 0)
            gpio_call_failed("lgGpioSetAlertsFunc (detach)", interruptNum, result);
    }

    /* True until a GPIO operation or the SPI open failed during startup. The daemon checks
     * this after begin(), after installing the RX alert and before READY. */
    bool gpio_startup_ok() const override { return !_startupFailed; }

    /* Called once the radio is fully up (begin + IRQ installed + RX armed).
     * From here a GPIO failure is loss of radio I/O integrity, not a
     * configuration problem, and is fatal the restartable way. */
    void gpio_mark_operational() override { _gpioOperational = true; }
    [[noreturn]] void runtime_fatal(const char *why) override { fatal(why); }

  private:
    bool gpio_ready(const char *what) {
        if (_ownGpioHandle >= 0)
            return true;
        char why[96];
        snprintf(why, sizeof(why), "%s without an open GPIO handle", what);
        gpio_failure(why);
        return false;
    }

    /* Makes a call that claims a line, again while it answers `busy`
     * (LORAHAM_GPIO_BUSY_TRIES). `busy` is what this call answers when the
     * line may be busy: lgGpioClaimInput LG_GPIO_BUSY, lgGpioClaimAlert
     * LG_BAD_EVENT_REQUEST, lgGpioRead (it claims a free line by itself)
     * LG_GPIO_NOT_ALLOCATED. The last two can mean another failure as well,
     * which then counts after the last try. Only once operational: the start
     * frees no alert, so waiting would not help there. */
    template <typename Claim>
    int claim_line(int busy, Claim claim) {
        int result = claim();
        for (int tries = 1; result == busy && _gpioOperational &&
                            tries < LORAHAM_GPIO_BUSY_TRIES; tries++) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(LORAHAM_GPIO_BUSY_PAUSE_MS));
            result = claim();
        }
        return result;
    }

    /* A failed lgpio call on one line: the call, the pin and lgpio's own
     * error (text and code) go into the message, so a log names what failed
     * and why -- "busy" and "bad handle" call for different actions. */
    void gpio_call_failed(const char *call, uint32_t pin, int code) {
        char why[160];
        snprintf(why, sizeof(why), "%s failed (pin %u: %s, %d)",
                 call, (unsigned)pin, lguErrorText(code), code);
        gpio_failure(why);
    }

    /* Startup: latch and return, so initialisation fails cleanly and the
     * daemon can exit non-restartable instead of looping every two seconds.
     * Operational: identical treatment to a failed SPI transfer. */
    void gpio_failure(const char *why) {
        if (_gpioOperational)
            fatal(why);
        fprintf(stderr, "[GPIO] startup error: %s\n", why);
        _startupFailed = true;
    }

    /* Radio-I/O fatal: a transfer without the lock or without a handle, a bus
     * error, a wedged-peer timeout or a hard un/lock failure, at the start too,
     * or a GPIO call that failed once the radio was live. Exit 5 — distinct
     * from the startup prerequisite code 4 — so systemd's Restart=on-failure
     * may restart it, which it does not after codes 3 and 4.
     *
     * The tag says RADIO and not SPI: GPIO failures come through here too, and
     * labelling those "[SPI] FATAL" sent operators looking at the wrong bus. */
    [[noreturn]] static void fatal(const char *why) {
        fprintf(stderr,
                "[RADIO] FATAL: %s - aborting to prevent unsynchronised "
                "radio I/O\n", why);
        fflush(stderr);
        _exit(LORAHAM_EXIT_RUNTIME_RADIO_IO_ERROR);
    }

    int _ownSpiHandle = -1;
    uint8_t _ownSpiDevice;
    uint8_t _ownSpiChannel;
    uint32_t _ownSpiSpeed;

    int _ownGpioHandle = -1;
    uint8_t _ownGpioDevice;
    bool _startupFailed = false;
    bool _gpioOperational = false;

    void open_lock() {
        /* Validate the trusted lock directory, then create spi0.lock relative to
         * it. No insecure /tmp fallback and no silent creation of an untrusted
         * production directory: if the trusted path cannot be used we fail closed
         * (spi_lock_ready() stays false). */
        int dirfd = loraham_open_runtime_dir();
        if (dirfd < 0)
            return;

        _lockFd = loraham_open_lock_file_at(dirfd, "spi0.lock");
        close(dirfd);

        if (_lockFd >= 0)
            fprintf(stderr, "[SPI] SPI lock file: %s/spi0.lock\n",
                    loraham_runtime_dir());
    }

    loraham_flock_fn _flock;
    int _lockFd = -1;
    int _depth = 0;
    bool _held = false;
};

#endif

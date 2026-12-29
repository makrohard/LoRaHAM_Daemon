/*
 * The receive drain (daemon_process_radio()) with the real driver and the pinned RadioLib on the
 * register model: what one main-loop turn reads from the radio and what it delivers.
 */

#include "../daemon_band.h"
#include "../daemon_hal_control.h"
#include "../daemon_rflog.h"
#include "../daemon_rx.h"
#include "../daemon_timing.h"
#include "../radio_channel.h"
#include "../radio_controller.h"
#include "../sx1262_driver.h"
#include "fakes/sx126x_register_model.h"

#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

RadioController radio_controller;
RadioChannelIo channel;

typedef std::vector<uint8_t> Bytes;

static int g_ok = 0;
static int g_fail = 0;
static std::vector<Bytes> g_delivered;

/* daemon_rx.cpp logs each frame here, right where it hands it to the clients. */
void daemon_rflog_rx(const char *, int16_t, int16_t, const uint8_t *buf, size_t len)
{
    g_delivered.push_back(Bytes(buf, buf + len));
}

static void set_flag(void) { radio_controller.received.store(true); }

static void expect(const char *name, bool ok)
{
    ok ? g_ok++ : g_fail++;
    printf("[%s] %s\n", ok ? " OK " : "FAIL", name);
}

static void expect_int(const char *name, long got, long want)
{
    expect(name, got == want);
    if (got != want)
        printf("       expected %ld, got %ld\n", want, got);
}

/* --- The rig --------------------------------------------------------------- */

static const uint8_t CMD_CLEAR = RADIOLIB_SX126X_CMD_CLEAR_IRQ_STATUS;
static const uint8_t CMD_FLAGS = RADIOLIB_SX126X_CMD_GET_IRQ_STATUS;
static const uint8_t CMD_LENGTH = RADIOLIB_SX126X_CMD_GET_RX_BUFFER_STATUS;
static const uint8_t CMD_DATA = RADIOLIB_SX126X_CMD_READ_BUFFER;
static const uint8_t CMD_SET_RX = RADIOLIB_SX126X_CMD_SET_RX;
static const uint8_t CMD_STANDBY = RADIOLIB_SX126X_CMD_SET_STANDBY;
static const uint16_t RX_DONE = RADIOLIB_SX126X_IRQ_RX_DONE;
static const uint16_t CRC_ERR = RADIOLIB_SX126X_IRQ_CRC_ERR;
static const uint16_t FRAME_FLAGS =
    RX_DONE | RADIOLIB_SX126X_IRQ_HEADER_VALID | RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED;

/* A USB stick's HAL (by_level) or the Pi's. */
struct FakeHal : public DaemonHalControl {
    const Sx126xRegisterModel *model = nullptr;
    bool by_level = false;
    bool reads_low = false;
    int level_reads = 0;

    bool spi_lock_ready() const override { return true; }
    bool gpio_startup_ok() const override { return true; }
    void gpio_mark_operational() override { }
    [[noreturn]] void runtime_fatal(const char *) override { abort(); }
    bool irq_by_level() const override { return by_level; }
    bool irq_level() override
    {
        level_reads++;
        return !reads_low && (model->irq_status & RX_DONE) != 0;
    }
};

static Bytes frame(uint8_t id, size_t len)
{
    Bytes b(len);
    for (size_t i = 0; i < len; i++)
        b[i] = (uint8_t)(id * 97 + i * 7 + 13);
    return b;
}

static void controller_reset(DaemonHalControl *hal)
{
    radio_controller_init(&radio_controller, RADIO_BAND_868, "868", true, set_flag, 13);
    radio_controller.hal_ctl = hal;
    radio_controller.health = RADIO_HEALTH_READY;
    g_delivered.clear();
}

/* An SX1262 in continuous reception, as after boot. */
struct Rig {
    enum Board { STICK, PI };
    Sx126xRegisterModel model;
    Module mod;
    FakeHal hal;

    explicit Rig(Board board, bool fsk = false) : mod(&model, 21, 16, 18, 20)
    {
        model.live = true;
        hal.model = &model;
        hal.by_level = board == STICK;
        controller_reset(&hal);
        radio_controller.driver.reset(new Sx1262Driver(&mod, 1.8f, -1, 100, false));
        const RadioRfDefaults *def = daemon_band()->rf_defaults;
        expect("boot", radio_controller.driver->begin(def) == RADIOLIB_ERR_NONE);
        if (fsk) {
            radio_controller.driver->switchMode(RADIO_MODE_FSK, def);
            radio_controller.mode = RADIO_MODE_FSK;
        }
        radio_controller.driver->setPacketReceivedAction(set_flag);
        radio_controller.driver->startReceive();
        model.forget_ops();
    }

    ~Rig() { radio_controller.driver.reset(); }

    /* The chip has just finished this frame. */
    void frame_ends(const Bytes &b, uint8_t start, uint16_t flags = FRAME_FLAGS)
    {
        for (size_t i = 0; i < b.size(); i++)
            model.rx_buf[(uint8_t)(start + i)] = b[i];
        model.rx_len = (uint8_t)b.size();
        model.rx_start = start;
        model.irq_status |= flags;
    }

    /* The frame ends right after the n-th `op` from now on. */
    void frame_ends_after(uint8_t op, int n, const Bytes &b, uint8_t start,
                          uint16_t flags = FRAME_FLAGS)
    {
        model.after_op = [=, this](uint8_t sent) mutable {
            if (sent == op && --n == 0)
                frame_ends(b, start, flags);
        };
    }

    int sent(uint8_t op) const
    {
        int n = 0;
        for (char c : model.ops)
            n += (uint8_t)c == op;
        return n;
    }
};

static void turn(void)
{
    static uint8_t buf[buf_SIZE];
    daemon_process_radio(buf);
}

static bool delivered(const std::vector<Bytes> &want) { return g_delivered == want; }

/* --- A USB stick: the pin's level decides ----------------------------------- */

static void test_level_delivers_in_the_same_turn(void)
{
    Rig r(Rig::STICK);

    turn();
    expect_int("stick, quiet: one pin read per turn", r.hal.level_reads, 1);
    expect("stick, quiet: no radio command", r.model.ops.empty());

    r.frame_ends(frame(1, 40), 0);   /* no callback */
    turn();
    expect("stick: a waiting packet is delivered in the next turn, without a callback",
           delivered({ frame(1, 40) }));
    expect_int("stick: that turn read the pin once", r.hal.level_reads, 2);
    expect("an idle main loop waits at most 10 ms", DAEMON_EVENT_LOOP_TIMEOUT_USEC <= 10000);
}

static void test_pin_not_read(void)
{
    {
        Rig r(Rig::STICK);
        r.frame_ends(frame(1, 40), 0);
        radio_controller.tx_busy.store(true);
        turn();
        expect_int("stick, a send runs: the pin is not read", r.hal.level_reads, 0);
    }
    {
        Rig r(Rig::STICK);
        radio_controller.rx_rearm_pending.store(true);
        radio_controller.rx_rearm_next_retry_ms = INT64_MAX;
        turn();
        expect_int("stick, a failed re-arm waits: the pin is not read", r.hal.level_reads, 0);
    }
    {
        Rig r(Rig::PI);
        r.frame_ends(frame(1, 40), 0);
        turn();
        expect_int("Pi: the pin is never read by the loop", r.hal.level_reads, 0);
        expect("Pi: without its callback nothing is read", delivered({}));
        set_flag();
        turn();
        expect("Pi: the callback alone decides", delivered({ frame(1, 40) }));
        expect_int("Pi: still no pin read", r.hal.level_reads, 0);
    }
}

/* The TX worker holds the radio lock: the turn must come back without it. */
static void test_radio_lock_held(void)
{
    Rig r(Rig::STICK);
    std::mutex m;
    std::condition_variable cv;
    bool held = false, turn_done = false, in_time = false;

    std::thread worker([&] {
        std::lock_guard<std::recursive_mutex> radio(radio_controller.radio_mutex);
        std::unique_lock<std::mutex> lk(m);
        held = true;
        cv.notify_all();
        /* A turn that waits for the radio lock ends only when this gives up. */
        in_time = cv.wait_for(lk, std::chrono::seconds(5), [&] { return turn_done; });
    });
    {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return held; });
    }
    turn();
    {
        std::lock_guard<std::mutex> lk(m);
        turn_done = true;
    }
    cv.notify_all();
    worker.join();
    expect("stick, the radio lock is held: the turn does not wait for it", in_time);
    expect_int("stick, the radio lock is held: the pin is not read", r.hal.level_reads, 0);
}

/* The channel check stopped reception, found a finished packet in the chip and set the flag. Its
 * word stands, whatever the pin says: nobody else brings the packet out or restarts reception. */
static void test_flag_from_the_channel_check(void)
{
    Rig r(Rig::STICK);

    radio_controller.driver->standby();
    r.frame_ends(frame(1, 40), 0);
    r.hal.reads_low = true;
    radio_controller.received.store(true);
    r.model.forget_ops();
    turn();
    expect("stick, the channel check found a packet, the pin reads low: delivered",
           delivered({ frame(1, 40) }));
    expect("stick, the channel check found a packet, the pin reads low: reception is set up again",
           r.sent(CMD_SET_RX) == 1);
}

int main(void)
{
    daemon_band_resolve(RADIO_BAND_868);

    test_level_delivers_in_the_same_turn();
    test_pin_not_read();
    test_radio_lock_held();
    test_flag_from_the_channel_check();

    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}

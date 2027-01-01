/*
 * The receive drain (daemon_process_radio()) with the real drivers and the pinned RadioLib on the
 * register models: what one main-loop turn reads from the radio, what it delivers, and whether it
 * leaves the receiver running.
 *
 * Two frames right behind each other are the case that matters: the second one ends while the first
 * is being read. The model's after_op hook lets it end after a chosen radio command.
 */

#include "../daemon_band.h"
#include "../daemon_hal_control.h"
#include "../daemon_rflog.h"
#include "../daemon_rx.h"
#include "../daemon_timing.h"
#include "../radio_channel.h"
#include "../radio_controller.h"
#include "../sx1262_driver.h"
#include "../sx127x_driver.h"
#include "fakes/sx126x_register_model.h"
#include "fakes/sx127x_register_model.h"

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
static const uint16_t BAD_HEADER = RX_DONE | RADIOLIB_SX126X_IRQ_HEADER_ERR;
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

static void test_flag_without_level(void)
{
    Rig r(Rig::STICK);

    r.frame_ends(frame(1, 40), 0, 0);   /* an old packet in the buffer, no RxDone */
    radio_controller.received.store(true);
    turn();
    expect("stick: a flag without a packet delivers nothing", delivered({}));
    expect("stick: and the flag is gone", !radio_controller.received.load());
    expect("stick: and reception is not restarted", r.sent(CMD_SET_RX) == 0);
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
        /* FAILED: read all the same, a pulled stick shows in no other call. */
        Rig r(Rig::STICK);
        r.frame_ends(frame(1, 40), 0);
        radio_controller.health = RADIO_HEALTH_FAILED;
        radio_controller.rx_rearm_pending.store(true);
        radio_controller.rx_rearm_next_retry_ms = INT64_MAX;
        turn();
        expect_int("stick, FAILED: the pin is read", r.hal.level_reads, 1);
        expect("stick, FAILED: a high pin counts as no packet", !radio_controller.received.load());
    }
    {
        /* A packet noted just before the radio went to FAILED stays in the chip. */
        Rig r(Rig::STICK);
        r.frame_ends(frame(1, 40), 0);
        radio_controller.received.store(true);
        radio_controller.health = RADIO_HEALTH_FAILED;
        turn();
        expect("stick, FAILED, flag set before: nothing is delivered", delivered({}));
        expect("stick, FAILED, flag set before: no radio command", r.model.ops.empty());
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

/* --- SX1262: reception goes on ---------------------------------------------- */

static void test_reception_goes_on(void)
{
    Rig r(Rig::STICK);
    ClientSlot data[MAX_CLIENTS], framed[MAX_CLIENTS];
    int fds[2];
    uint8_t got[600];

    client_slot_init_all(data, MAX_CLIENTS);
    client_slot_init_all(framed, MAX_CLIENTS);
    expect("socketpair", socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds) == 0);
    client_slot_set_fd(&data[0], fds[0]);
    channel.data_slots = data;
    channel.framed_data_slots = framed;

    r.frame_ends(frame(1, 200), 100);   /* across the buffer's end */
    radio_controller.cad_rx_seen.store(true);   /* the channel check saw this frame arrive */
    turn();
    expect("good packet: the channel check starts anew with the next frame",
           !radio_controller.cad_rx_seen.load());
    client_slot_flush_output(&data[0]);
    ssize_t n = read(fds[1], got, sizeof(got));
    expect("good packet: the client gets it once",
           n == 200 && Bytes(got, got + n) == frame(1, 200));
    expect("good packet: no standby", r.sent(CMD_STANDBY) == 0);
    expect("good packet: reception is not set up again", r.sent(CMD_SET_RX) == 0);

    channel.data_slots = nullptr;
    channel.framed_data_slots = nullptr;
    client_slot_close(&data[0]);
    close(fds[1]);
}

/* How early the data is read decides whether a long packet is still whole: the next frame soon
 * overwrites its first bytes. */
static void test_commands_before_the_data(void)
{
    Rig r(Rig::STICK);

    r.frame_ends(frame(1, 255), 0);
    turn();
    const size_t at = r.model.ops.find((char)CMD_DATA);
    const char want[] = { (char)CMD_FLAGS, (char)CMD_CLEAR, (char)CMD_LENGTH, (char)CMD_FLAGS };
    expect("commands before the data: flags, clear, length and start, flags",
           at != std::string::npos && r.model.ops.substr(0, at) == std::string(want, sizeof(want)));
}

static void test_second_frame_ends_meanwhile(void)
{
    const Bytes one = frame(1, 60), two = frame(2, 5);
    {
        Rig r(Rig::STICK);
        r.frame_ends(one, 0);
        r.frame_ends_after(CMD_DATA, 1, two, 60);
        turn();
        turn();
        turn();
        expect("second frame ends during the data read: both, each once", delivered({ one, two }));
    }
    {
        Rig r(Rig::STICK);
        r.frame_ends(one, 0);
        r.frame_ends_after(CMD_FLAGS, 2, two, 60);
        turn();
        turn();
        turn();
        expect("second frame ends after the second look: the first keeps its own length and data",
               delivered({ one, two }));
    }
    {
        Rig r(Rig::STICK);
        r.frame_ends(one, 0);
        r.frame_ends_after(CMD_CLEAR, 1, two, 60);
        turn();
        turn();
        turn();
        expect("second frame ends between clear and length: delivered once, not mixed",
               delivered({ two }));
    }
    {
        Rig r(Rig::STICK);
        r.frame_ends(one, 0);
        r.frame_ends_after(CMD_FLAGS, 1, two, 60, FRAME_FLAGS | CRC_ERR);
        turn();
        turn();
        expect("second frame with a bad CRC ends right after the first look: dropped",
               delivered({}));
        expect_int("second frame with a bad CRC ends right after the first look: counted",
                   (long)radio_controller.stats.rx_drops, 1);
    }
}

/* Pi: the second frame's edge comes after the drain has cleared the flag, but the drain takes that
 * frame already. The next turn finds nothing, and must not cut a third frame that is coming in. */
static void test_edge_of_a_packet_already_taken(void)
{
    Rig r(Rig::PI);
    const Bytes one = frame(1, 60), two = frame(2, 5), three = frame(3, 30);

    r.frame_ends(one, 0);
    set_flag();
    r.model.after_op = [&, n = 1](uint8_t sent) mutable {
        if (sent == CMD_CLEAR && --n == 0) {
            r.frame_ends(two, 60);
            set_flag();
        }
    };
    turn();
    expect("Pi, edge of a packet already taken: the flag is still set",
           radio_controller.received.load());
    turn();
    expect("Pi, edge of a packet already taken: nothing is delivered twice", delivered({ two }));
    expect("Pi, edge of a packet already taken: reception goes on",
           r.sent(CMD_SET_RX) == 0 && r.sent(CMD_STANDBY) == 0);

    /* The third frame ends while a turn looks at such an empty notice. */
    set_flag();
    r.model.after_op = [&, n = 1](uint8_t sent) mutable {
        if (sent == CMD_FLAGS && --n == 0) {
            r.frame_ends(three, 65);
            set_flag();
        }
    };
    turn();
    turn();
    expect("Pi, a frame ends during an empty notice: delivered", delivered({ two, three }));
}

/* A header error without RxDone belongs to no packet: the chip goes on searching by itself. */
static void test_header_error_alone(void)
{
    for (Rig::Board board : { Rig::STICK, Rig::PI }) {
        const std::string on = board == Rig::PI ? "Pi, " : "stick, ";
        Rig r(board);
        const auto header_error = [&r](uint8_t sent) {
            if (sent == CMD_CLEAR)
                r.model.irq_status |= RADIOLIB_SX126X_IRQ_HEADER_ERR;
        };
        r.model.after_op = header_error;
        r.frame_ends(frame(1, 40), 0);
        set_flag();
        turn();
        expect((on + "a header error alone behind a good packet: the packet is delivered").c_str(),
               delivered({ frame(1, 40) }));
        set_flag();
        turn();   /* an empty notice with the error still latched */
        expect((on + "a header error alone: reception goes on").c_str(),
               r.sent(CMD_SET_RX) == 0 && r.sent(CMD_STANDBY) == 0);
        expect_int((on + "a header error alone: RXDROPS").c_str(),
                   (long)radio_controller.stats.rx_drops, 0);
        r.frame_ends(frame(2, 40), 40);
        set_flag();
        turn();
        expect((on + "a header error alone: the next packet is delivered").c_str(),
               delivered({ frame(1, 40), frame(2, 40) }));
    }
}

/* --- Reception is set up again ---------------------------------------------- */

static void expect_restart(const char *what, const Rig &r, long drops, bool packet)
{
    char name[128];

    snprintf(name, sizeof(name), "%s: reception is set up again", what);
    expect(name, r.sent(CMD_SET_RX) == 1);
    snprintf(name, sizeof(name), "%s: RXDROPS", what);
    expect_int(name, (long)radio_controller.stats.rx_drops, drops);
    snprintf(name, sizeof(name), "%s: %s", what, packet ? "delivered" : "not delivered");
    expect(name, g_delivered.size() == (packet ? 1u : 0u));
}

/* A take that is counted once and delivers nothing; the packet after it arrives. */
static void test_dropped_takes(void)
{
    for (Rig::Board board : { Rig::STICK, Rig::PI }) {
        const auto check = [board](Rig &r, const char *what) {
            const std::string name = std::string(board == Rig::PI ? "Pi, " : "stick, ") + what;
            set_flag();
            turn();
            expect((name + ": at most two rounds").c_str(), r.sent(CMD_LENGTH) <= 2);
            expect_restart(name.c_str(), r, 1, false);
            r.model.after_op = nullptr;
            turn();   /* a Pi's flag can still be set */
            turn();
            expect((name + ": nothing comes later").c_str(), delivered({}));
            expect_int((name + ": counted once").c_str(), (long)radio_controller.stats.rx_drops, 1);
            r.frame_ends(frame(9, 40), 0);
            set_flag();
            turn();
            expect((name + ": the next packet is delivered").c_str(), delivered({ frame(9, 40) }));
        };
        {
            Rig r(board);
            r.frame_ends(frame(1, 60), 0);
            r.model.after_op = [&r, clears = 0](uint8_t sent) mutable {
                if (sent != CMD_CLEAR || ++clears > 2)
                    return;
                r.frame_ends(frame((uint8_t)(clears + 1), 5), (uint8_t)(55 + 5 * clears));
                set_flag();
            };
            check(r, "a third frame ends in the second round");
        }
        {
            Rig r(board);
            r.frame_ends(frame(1, 40), 0);
            r.model.live = false;   /* no clear works until the restart's standby */
            r.model.after_op = [&r](uint8_t sent) { r.model.live |= sent == CMD_STANDBY; };
            check(r, "the clear reports success and does nothing");
        }
        {
            Rig r(board);
            r.frame_ends(frame(1, 60), 0, FRAME_FLAGS | CRC_ERR);
            r.frame_ends_after(CMD_CLEAR, 1, frame(2, 5), 60);
            check(r, "a good frame ends while a bad one is taken");
        }
        {
            Rig r(board);
            r.frame_ends(frame(1, 60), 0, BAD_HEADER);
            r.frame_ends_after(CMD_CLEAR, 1, frame(2, 5), 60);
            check(r, "a good frame ends while one with a bad header is taken");
        }
        {
            Rig r(board);
            r.frame_ends(frame(1, 60), 0);
            r.frame_ends_after(CMD_CLEAR, 1, frame(2, 5), 60, BAD_HEADER);
            check(r, "a frame with a bad header ends while a good one is taken");
        }
        {
            Rig r(board);
            r.frame_ends(frame(1, 40), 0, CRC_ERR);
            check(r, "a CRC error without RxDone");
        }
        {
            Rig r(board);
            r.frame_ends(Bytes(), 0, FRAME_FLAGS | CRC_ERR);
            check(r, "length 0 with a bad CRC");
        }
        {
            Rig r(board);
            r.frame_ends(Bytes(), 0, BAD_HEADER);
            check(r, "length 0 with a bad header");
        }
    }
}

static void test_restarts(void)
{
    {
        /* The CAD probe stops reception and leaves a finished packet to the drain. */
        Rig r(Rig::STICK);
        radio_controller.driver->standby();
        r.frame_ends(frame(1, 40), 0);
        turn();
        expect_restart("chip in standby", r, 0, true);
    }
    {
        Rig r(Rig::STICK);
        r.frame_ends(frame(1, 40), 0, FRAME_FLAGS | CRC_ERR);
        turn();
        expect_restart("CRC error", r, 1, false);
    }
    {
        Rig r(Rig::STICK);
        r.frame_ends(Bytes(), 0);
        radio_controller.driver->standby();
        r.model.forget_ops();
        turn();
        expect_restart("length 0, chip in standby", r, 0, false);
    }
    {
        Rig r(Rig::PI);
        radio_controller.driver->standby();
        r.frame_ends(frame(1, 40), 0, 0);   /* an old packet in the buffer */
        r.model.forget_ops();
        set_flag();
        turn();
        expect_restart("Pi, callback without RxDone, chip in standby", r, 0, false);
    }
    {
        Rig r(Rig::STICK);
        radio_controller.driver->standby();
        r.frame_ends(frame(1, 40), 0, 0);
        r.model.forget_ops();
        radio_controller.received.store(true);
        turn();
        expect_restart("stick, flag without RxDone, chip in standby", r, 0, false);
    }
    {
        Rig r(Rig::PI);
        set_flag();
        radio_controller.rx_rearm_pending.store(true);
        turn();
        expect_restart("failed re-arm waiting, callback without RxDone", r, 0, false);
    }
    {
        Rig r(Rig::PI);
        r.frame_ends(frame(1, 40), 0);
        set_flag();
        radio_controller.rx_rearm_pending.store(true);
        turn();
        expect_restart("failed re-arm waiting", r, 0, true);
        expect("failed re-arm waiting: over after that", !radio_controller.rx_rearm_pending.load());
    }
    {
        Rig r(Rig::STICK, true);
        r.frame_ends(frame(1, 40), 0, RX_DONE);
        turn();
        expect_restart("FSK", r, 0, true);
    }
}

/* Reception goes on only when every step of reading the packet worked. On a Pi the pin's edge
 * comes once per packet: flags that stay set would leave the radio deaf. */
static void test_failed_steps(void)
{
    struct { const char *what; uint8_t op; int nth; int times; size_t len; } const cases[] = {
        { "the flags cannot be read", CMD_FLAGS, 1, 1, 40 },
        { "the flags cannot be read twice", CMD_FLAGS, 1, 2, 40 },
        { "the clear fails, the next one would work", CMD_CLEAR, 1, 1, 40 },
        { "the clear fails, length 0", CMD_CLEAR, 1, 1, 0 },
        { "length and start cannot be read", CMD_LENGTH, 1, 1, 40 },
        { "the second look at the flags fails", CMD_FLAGS, 2, 1, 40 },
        { "the data cannot be read", CMD_DATA, 1, 1, 40 },
    };
    for (Rig::Board board : { Rig::STICK, Rig::PI })
        for (const auto &c : cases) {
            Rig r(board);
            r.frame_ends(frame(1, c.len), 0);
            set_flag();
            r.model.fail(c.op, c.nth, c.times);
            turn();
            r.model.fail_op = -1;
            const std::string what = std::string(board == Rig::PI ? "Pi, " : "stick, ") + c.what;
            expect_restart(what.c_str(), r, 1, false);
            r.frame_ends(frame(2, 40), 0);
            set_flag();
            turn();
            expect((what + ": the next packet is delivered").c_str(), delivered({ frame(2, 40) }));
        }
}

struct CountingSx127x : public Sx127xDriver {
    using Sx127xDriver::Sx127xDriver;
    int starts = 0;
    int16_t startReceive() override
    {
        starts++;
        return Sx127xDriver::startReceive();
    }
};

static void test_sx127x_restarts(void)
{
    Sx127xRegisterModel model;
    FakeHal hal;   /* the Pi's */
    Module mod(&model, 21, 16, 18, 20);

    controller_reset(&hal);
    CountingSx127x *drv = new CountingSx127x(&mod, true);
    radio_controller.driver.reset(drv);
    expect("SX127x: boot", drv->begin(daemon_band()->rf_defaults) == RADIOLIB_ERR_NONE);
    drv->startReceive();
    drv->starts = 0;

    const Bytes b = frame(1, 40);
    model.poke(RADIOLIB_SX127X_REG_RX_NB_BYTES, (uint8_t)b.size());
    model.poke(RADIOLIB_SX127X_REG_HOP_CHANNEL, 0x40);
    model.poke(RADIOLIB_SX127X_REG_IRQ_FLAGS, 0x50);
    model.load_rx_fifo(b.data(), b.size());
    set_flag();
    turn();
    expect("SX127x: delivered", delivered({ b }));
    expect_int("SX127x: reception is set up again after a good packet", drv->starts, 1);
    radio_controller.driver.reset();
}

int main(void)
{
    daemon_band_resolve(RADIO_BAND_868);

    test_level_delivers_in_the_same_turn();
    test_flag_without_level();
    test_pin_not_read();
    test_radio_lock_held();
    test_flag_from_the_channel_check();
    test_reception_goes_on();
    test_commands_before_the_data();
    test_second_frame_ends_meanwhile();
    test_edge_of_a_packet_already_taken();
    test_header_error_alone();
    test_dropped_takes();
    test_restarts();
    test_failed_steps();
    test_sx127x_restarts();

    printf("\nSummary: ok=%d fail=%d\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}

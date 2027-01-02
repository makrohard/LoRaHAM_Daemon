#include "sx1262_driver.h"

#include <stdio.h>

#include <chrono>
#include <thread>

#include "config_policy.h"
#include "driver_config_print.h"
#include "config_value.h"
#include "hardware_profile.h"
#include "radio_units.h"

/* --- Construction ---------------------------------------------------------- */

Sx1262Driver::Sx1262Driver(Module *mod, float tcxo_voltage, int txen_pin,
                           int ocp_ma, bool high_power)
    : RadioDriver(nullptr),
      mod_(mod),
      radio_(new SX1262(mod)),
      tcxo_voltage_(tcxo_voltage),
      txen_pin_(txen_pin),
      ocp_ma_(ocp_ma),
      high_power_(high_power)
{
    phy_ = radio_.get();
}

RadioDriver *sx1262_driver_create(Module *mod, float tcxo_voltage,
                                  int txen_pin, int ocp_ma, bool high_power)
{
    return new Sx1262Driver(mod, tcxo_voltage, txen_pin, ocp_ma, high_power);
}

const char *Sx1262Driver::chipName() const
{
    return "SX1262";
}



/* --- RF switch wiring, applied after begin()/beginFSK() -------------------- */

static int16_t sx1262_apply_rf_switch(SX1262 *radio, Module *mod, int txen_pin)
{
    /* The HAT switches TX internally through DIO2. The GPIO line labelled
     * "TXEN" (BCM 6) must be LOW in TX and HIGH in RX according to the
     * Waveshare reference driver (LoRaRF SX126x.py) -- the inverse of its
     * label. Registered as rxEn, RadioLib drives exactly that pattern;
     * registered as txEn, the line blocks the antenna path while
     * transmitting (bench-verified: TX_RESULT OK, but nothing radiated).
     *
     * Checked: a failed DIO2 switch command means TX_RESULT OK
     * with zero radiated RF — that must fail the boot/mode-switch closed,
     * not be discarded. (setRfSwitchPins is void in RadioLib — nothing to
     * check there.) */
    int16_t state = radio->setDio2AsRfSwitch(true);
    if (state != RADIOLIB_ERR_NONE) {
        printf("[sx1262] RF switch (DIO2) failed: %d\n", (int)state);
        fflush(stdout);
        return state;
    }

    if (mod && txen_pin >= 0)
        mod->setRfSwitchPins((uint32_t)txen_pin, RADIOLIB_NC);

    return RADIOLIB_ERR_NONE;
}

/* --- Above +20 dBm ----------------------------------------------------------- */
/* Only a preset that raised the ceiling, under --high-power (config_policy.h),
 * gets here: one line
 * per accepted apply, as SX127x prints for its +20 dBm mode. */
static void sx1262_warn_above_20(int power_dbm, int state)
{
    if (power_dbm > 20 && state == RADIOLIB_ERR_NONE)
        printf("\n[sx1262] WARNING POWER=%d above +20 dBm: regulatory limits "
               "apply, operator responsible", power_dbm);
}

/* --- PA over-current limit, applied after begin()/beginFSK() --------------- */
/*
 * RadioLib sets the OCP to 60 mA inside begin() and beginFSK() (SX126x.cpp, both
 * paths) and setOutputPower() preserves whatever is there, so without this the
 * chip ran every later SET POWER on 60 mA. The value is the process's --ocp or
 * the daemon's 100 mA default (daemon_ocp_boot.h); RadioLib accepts 0..140.
 * Written after both init paths, which are the only
 * places RadioLib resets it. The caller returns setCurrentLimit()'s result: an
 * out-of-range value, or a write the chip answers with an error, fails the boot
 * or the mode change.
 */
static int16_t sx1262_apply_ocp(SX1262 *radio, int ocp_ma)
{
    int16_t state = radio->setCurrentLimit((float)ocp_ma);
    if (state != RADIOLIB_ERR_NONE) {
        printf("[sx1262] boot setter OCP failed: %d\n", (int)state);
        fflush(stdout);
    }
    return state;
}

/* --- Boot init with the RF defaults ---------------------------------------- */
// begin() applies frequency, SF, BW, CR, sync word, power, preamble and the
// TCXO voltage (DIO3) in one call; the RF switch, CRC and LDRO follow
// explicitly, as in the SX127x driver, so that the effective configuration is
// deterministic in the same way.
//
// RadioLib 8 takes the radio settings as one struct in Hz, and the TCXO
// voltage and regulator as members read by begin()/beginFSK(): both are set
// on every call, exactly as the RadioLib 7 arguments were.

/* The TCXO voltage and the DC-DC regulator for the next begin()/beginFSK();
 * false = a profile voltage the SX126x does not offer. */
static bool sx1262_set_oscillator(SX1262 *radio, float tcxo_voltage)
{
    RadioLibTCXOVoltage_t tcxo;
    if (!radio_tcxo_voltage(tcxo_voltage, &tcxo))
        return false;
    radio->tcxoVoltage = tcxo;
    radio->useRegulatorLDO = false;
    return true;
}

int16_t Sx1262Driver::begin(const RadioRfDefaults *defaults)
{
    /* Fail closed: begin() without band defaults would leave the chip on
     * its register defaults (deaf on-band for an 868 process). */
    if (!defaults)
        return RADIOLIB_ERR_NULL_POINTER;

    if (!sx1262_set_oscillator(radio_.get(), tcxo_voltage_))
        return RADIOLIB_ERR_INVALID_TCXO_VOLTAGE;

    ConfigLoRa_t cfg;
    cfg.frequency = radio_hz_from_mhz(defaults->freq_mhz);
    cfg.bandwidth = radio_hz_from_khz(defaults->bandwidth_khz);
    cfg.spreadingFactor = (uint8_t)defaults->spreading_factor;
    cfg.codingRate = (uint8_t)defaults->coding_rate;
    cfg.syncWord = defaults->sync_word;
    cfg.power = (int8_t)defaults->power_dbm;
    cfg.preambleLength = (uint16_t)defaults->preamble_len;
    int16_t state = radio_->begin(cfg);

    if (state != RADIOLIB_ERR_NONE)
        return state;

    state = sx1262_apply_ocp(radio_.get(), ocp_ma_);
    if (state != RADIOLIB_ERR_NONE)
        return state;

    state = sx1262_apply_rf_switch(radio_.get(), mod_, txen_pin_);
    if (state != RADIOLIB_ERR_NONE)
        return state;

    /* Fail closed: the post-begin() steps are part of the
     * mandatory boot configuration — check them like begin() itself. */
    state = radio_->setCRC(defaults->crc_on ? 2 : 0);
    if (state != RADIOLIB_ERR_NONE) {
        printf("[sx1262] boot setter CRC failed: %d\n", (int)state);
        fflush(stdout);
        return state;
    }

    state = radio_->autoLDRO();
    if (state == RADIOLIB_ERR_NONE && defaults->ldro >= 0)
        state = radio_->forceLDRO(defaults->ldro != 0);
    if (state != RADIOLIB_ERR_NONE) {
        printf("[sx1262] boot setter LDRO failed: %d\n", (int)state);
        fflush(stdout);
        return state;
    }

    sf_.store(defaults->spreading_factor);
    bw_khz_.store(defaults->bandwidth_khz);
    return RADIOLIB_ERR_NONE;
}

/* --- LoRa <-> FSK modem switch --------------------------------------------- */

int16_t Sx1262Driver::switchMode(RadioMode_t mode,
                                 const RadioRfDefaults *defaults)
{
    int16_t state;

    /* Fail closed: mode switches without band defaults would park the chip
     * on its register defaults (deaf on-band for an 868 process). */
    if (!defaults)
        return RADIOLIB_ERR_NULL_POINTER;

    if (mode == RADIO_MODE_FSK) {
        sf_.store(0);   /* no LoRa CAD in FSK */
        /* FSK modem params are fixed (4.8 kbps,
         * 5 kHz deviation, 156.2 kHz RX bandwidth, 10 dBm, 16 preamble bits);
         * only the frequency comes from the band. TCXO always applied. */
        if (!sx1262_set_oscillator(radio_.get(), tcxo_voltage_))
            return RADIOLIB_ERR_INVALID_TCXO_VOLTAGE;
        ConfigFSK_t cfg;
        cfg.frequency = radio_hz_from_mhz(defaults->freq_mhz);
        cfg.bitRate = 4800;
        cfg.frequencyDeviation = 5000;
        cfg.receiverBandwidth = 156200;
        cfg.power = 10;
        cfg.preambleLength = 16;
        state = radio_->beginFSK(cfg);
        if (state == RADIOLIB_ERR_NONE)
            state = sx1262_apply_ocp(radio_.get(), ocp_ma_);
        if (state == RADIOLIB_ERR_NONE)
            state = sx1262_apply_rf_switch(radio_.get(), mod_, txen_pin_);
        return state;
    }

    /* LoRa: land on the band boot defaults via the boot path (TCXO, RF
     * switch, CRC, LDRO all re-applied exactly like at startup). */
    return begin(defaults);
}

/* --- LoRa CONFIG apply ------------------------------------------------------ */

int16_t Sx1262Driver::applyLoraParam(const char *tag,
                                  const std::string &key,
                                  const std::string &val)
{
    SX1262 &radio = *radio_;
    (void)tag;
    int state = 0;

    if (key == "SF") {
        int sf = 0;
        if (config_value_parse_int_exact(val, &sf) && config_policy_lora_sf_valid(sf)) {
            state = radio.setSpreadingFactor(sf);
            driver_config_print_state_int("SF", sf, state);
            if (state == RADIOLIB_ERR_NONE)
                sf_.store(sf);
        } else {
            driver_config_print_rejected("SF", val);
        }
    }

    if (key == "BW") {
        float bw = 0.0f;
        if (config_value_parse_float_exact(val, &bw) && config_policy_lora_bandwidth_valid(bw)) {
            state = radio.setBandwidth(radio_hz_from_khz(bw));
            driver_config_print_state_float("BW", bw, state);
            if (state == RADIOLIB_ERR_NONE)
                bw_khz_.store(bw);
        } else {
            driver_config_print_rejected("BW", val);
        }
    }

    if (key == "FREQ") {
        float f = 0.0f;
        if (config_value_parse_float_exact(val, &f) && f > 0.0f) {
            state = radio.setFrequency(radio_hz_from_mhz(f));
            if (state == RADIOLIB_ERR_NONE)
                printf(" FREQ=\033[92m%.6f\033[0m", f);
            else
                printf(" FREQ=\033[91;5m%.6f\033[0m", f);
        } else {
            driver_config_print_rejected("FREQ", val);
        }
    }

    if (key == "CR") {
        int cr = 0;
        if (config_value_parse_int_exact(val, &cr) && config_policy_lora_cr_valid(cr)) {
            state = radio.setCodingRate(cr);
            driver_config_print_state_int("CR", cr, state);
        } else {
            driver_config_print_rejected("CR", val);
        }
    }

    if (key == "CRC") {
        int crc = 0;
        if (config_value_parse_bool01_exact(val, &crc)) {
            /* SX126x: CRC length in bytes; on == 2 (CCITT, as the LoRa
             * standard uses). */
            state = radio.setCRC(crc != 0 ? 2 : 0);
            driver_config_print_state_int("CRC", crc, state);
        } else {
            driver_config_print_rejected("CRC", val);
        }
    }

    if (key == "PREAMBLE") {
        int pre = 0;
        if (config_value_parse_int_exact(val, &pre) && config_policy_lora_preamble_valid(pre)) {
            state = radio.setPreambleLength(pre);
            driver_config_print_state_int("PREAMBLE", pre, state);
        } else {
            driver_config_print_rejected("PREAMBLE", val);
        }
    }

    if (key == "SYNC") {
        uint32_t sw = 0;
        if (config_value_parse_hex_or_dec_u32_exact(val, &sw) && config_policy_lora_sync_valid(sw)) {
            /* RadioLib maps the SX127x compatibility byte (control bits
             * 0x44); on-air compatibility is a bench item. */
            state = radio.setSyncWord((uint8_t)sw);
            if (state == RADIOLIB_ERR_NONE)
                printf(" SYNC=\033[92m0x%02X\033[0m", (unsigned)sw);
            else
                printf(" SYNC=\033[91;5m0x%02X\033[0m", (unsigned)sw);
        } else {
            driver_config_print_rejected("SYNC", val);
        }
    }

    if (key == "LDRO") {
        std::string norm = config_value_lower_ascii(config_value_trim_ascii(val));

        if (norm == "auto") {
            /* The bit for the current SF and BW goes to the chip with the SF, now and at every later change. */
            state = radio.autoLDRO();
            if (state == RADIOLIB_ERR_NONE)
                state = radio.setSpreadingFactor((uint8_t)sf_.load());
            if (state == RADIOLIB_ERR_NONE)
                printf(" LDRO=\033[92mAUTO\033[0m");
            else
                printf(" LDRO=\033[91;5mAUTO\033[0m");
        } else {
            int ldro = 0;
            if (config_value_parse_bool01_exact(val, &ldro)) {
                state = radio.forceLDRO(ldro != 0);
                driver_config_print_state_int("LDRO", ldro, state);
            } else {
                driver_config_print_rejected("LDRO", val);
            }
        }
    }

    if (key == "POWER") {
        int p = 0;
        if (config_value_parse_int_exact(val, &p) &&
            config_policy_power_valid_family(p, DAEMON_CHIP_FAMILY_SX1262,
                                             high_power_)) {
            /* Chip range -9..+22 dBm; the CONF policy (0..20, or with
             * --high-power the preset's ceiling) lies inside it, and
             * RadioLib validates on top. */
            state = radio.setOutputPower((int8_t)p);
            driver_config_print_state_int("POWER", p, state);
            sx1262_warn_above_20(p, state);
        } else {
            driver_config_print_rejected("POWER", val);
        }
    }

    fflush(stdout);
    return (int16_t)state;
}

/* --- FSK CONFIG apply -------------------------------------------------------- */

int16_t Sx1262Driver::applyFskParam(const char *tag,
                                 const std::string &key,
                                 const std::string &val)
{
    SX1262 &radio = *radio_;
    (void)tag;
    int state = 0;

    if (key == "FREQ") {
        float f = 0.0f;
        if (config_value_parse_float_exact(val, &f) && f > 0.0f) {
            state = radio.setFrequency(radio_hz_from_mhz(f));
            if (state == RADIOLIB_ERR_NONE)
                printf(" FREQ=\033[92m%.6f\033[0m", f);
            else
                printf(" FREQ=\033[91;5m%.6f\033[0m", f);
        } else {
            driver_config_print_rejected("FREQ", val);
        }
    }

    if (key == "POWER") {
        int p = 0;
        if (config_value_parse_int_exact(val, &p) &&
            config_policy_power_valid_family(p, DAEMON_CHIP_FAMILY_SX1262,
                                             high_power_)) {
            state = radio.setOutputPower((int8_t)p);
            driver_config_print_state_int("POWER", p, state);
            sx1262_warn_above_20(p, state);
        } else {
            driver_config_print_rejected("POWER", val);
        }
    }

    if (key == "BR") {
        float br = 0.0f;
        if (config_value_parse_float_exact(val, &br) && config_policy_fsk_bitrate_valid(br)) {
            state = radio.setBitRate(radio_bps_from_kbps(br));
            driver_config_print_state_float("BR", br, state);
        } else {
            driver_config_print_rejected("BR", val);
        }
    }

    if (key == "FREQDEV") {
        float fd = 0.0f;
        if (config_value_parse_float_exact(val, &fd) && config_policy_fsk_freqdev_valid(fd)) {
            state = radio.setFrequencyDeviation(radio_hz_from_khz(fd));
            driver_config_print_state_float("FREQDEV", fd, state);
        } else {
            driver_config_print_rejected("FREQDEV", val);
        }
    }

    if (key == "RXBW") {
        float bw = 0.0f;
        /* The SX126x RXBW raster differs from the SX127x; RadioLib
         * validates the chip's own raster and returns an error for foreign
         * values (a red state rather than a silent acceptance). */
        if (config_value_parse_float_exact(val, &bw) && bw > 0.0f) {
            state = radio.setRxBandwidth(radio_hz_from_khz(bw));
            driver_config_print_state_float("RXBW", bw, state);
        } else {
            driver_config_print_rejected("RXBW", val);
        }
    }

    if (key == "OOK") {
        /* The SX126x has no OOK modulator: fail closed, rejected visibly.
         * Non-success state: prevalidation blocks every OOK
         * key for this family, but a direct driver call must never report
         * success for a missing capability. */
        driver_config_print_rejected("OOK", val);
        printf(" (SX1262: OOK unavailable)");
        state = RADIOLIB_ERR_INVALID_MODULATION;
    }

    if (key == "SHAPING") {
        uint8_t sh = 0;
        const char *sh_label = NULL;
        if (driver_parse_fsk_shaping(val, &sh, &sh_label)) {
            state = radio.setDataShaping(sh);
            if (state == RADIOLIB_ERR_NONE)
                printf(" SHAPING=\033[92m%s\033[0m", sh_label);
            else
                printf(" SHAPING=\033[91;5m%s\033[0m", sh_label);
        } else {
            driver_config_print_rejected("SHAPING", val);
        }
    }

    if (key == "ENCODING") {
        int enc = 0;
        if (config_value_parse_int_exact(val, &enc) && enc >= 0 && enc <= 2) {
            state = radio.setEncoding((uint8_t)enc);
            driver_config_print_state_int("ENCODING", enc, state);
        } else {
            driver_config_print_rejected("ENCODING", val);
        }
    }

    if (key == "PREAMBLE") {
        int pre = 0;
        if (config_value_parse_int_exact(val, &pre) && config_policy_fsk_preamble_valid(pre)) {
            state = radio.setPreambleLength(pre);
            driver_config_print_state_int("PREAMBLE", pre, state);
        } else {
            driver_config_print_rejected("PREAMBLE", val);
        }
    }

    if (key == "SYNC") {
        uint32_t raw = 0;
        if (config_value_parse_hex_or_dec_u32_exact(val, &raw) && config_policy_fsk_sync_valid(raw)) {
            if (raw <= 0xFF) {
                uint8_t sw[1] = { (uint8_t)raw };
                state = radio.setSyncWord(sw, 1);
                if (state == RADIOLIB_ERR_NONE)
                    printf(" SYNC=\033[92m0x%02X\033[0m", (unsigned)sw[0]);
                else
                    printf(" SYNC=\033[91;5m0x%02X\033[0m", (unsigned)sw[0]);
            } else {
                uint8_t sw[2] = { (uint8_t)(raw >> 8), (uint8_t)(raw & 0xFF) };
                state = radio.setSyncWord(sw, 2);
                if (state == RADIOLIB_ERR_NONE)
                    printf(" SYNC=\033[92m0x%04X\033[0m", (unsigned)raw);
                else
                    printf(" SYNC=\033[91;5m0x%04X\033[0m", (unsigned)raw);
            }
        } else {
            driver_config_print_rejected("SYNC", val);
        }
    }

    fflush(stdout);
    return (int16_t)state;
}

/* --- Live RSSI (the GetRssiInst command) ----------------------------------- */
// SX126x: instantaneous channel RSSI through the RadioLib command, never
// through SX127x register addresses. Mode-independent, and is_hf is irrelevant
// here (there is no offset split as on the SX127x).

float Sx1262Driver::readLiveRssi(RadioMode_t mode, bool is_hf)
{
    (void)mode;
    (void)is_hf;

    return radio_->getRSSI(false);
}

/* --- Non-destructive instant-RSSI probe ------------------------------------- */

float Sx1262Driver::rssiProbe()
{
    return radio_->getRSSI(false);
}

/* --- Pending-RX, asked of the chip ----------------------------------------- */

/*
 * The SX126x latches RxDone in its IRQ status the moment a packet finishes
 * arriving, so it answers even when the alert thread has not run. The bit is
 * the same in LoRa and FSK on this chip, so no modem check is needed.
 */
bool Sx1262Driver::rxDonePending()
{
    return (radio_->getIrqFlags() & RADIOLIB_SX126X_IRQ_RX_DONE) != 0;
}

/* --- A packet while reception goes on --------------------------------------- */

bool Sx1262Driver::receiving()
{
    RadioModeType_t mode = RADIOLIB_RADIO_MODE_NONE;

    return sf_.load() != 0 && radio_->getMode(&mode) == RADIOLIB_ERR_NONE &&
           mode == RADIOLIB_RADIO_MODE_RX;
}

/*
 * Flags, clear, then length and start (datasheet 14.3, steps 11 to 13). RadioLib's readData()
 * clears every flag after the data, and with them the RxDone of a short frame that ended
 * meanwhile. Only the flags just read are cleared. The second look is for a frame that ended
 * before length and start were read: they are that frame's, so its flags are taken too.
 *
 * Reception goes on after this, so every step must have worked and no RxDone may be left.
 * RadioLib's getIrqFlags() and getPacketLength() hide a failed read; the reads here do not.
 */
size_t Sx1262Driver::getPacketLength()
{
    if (sf_.load() == 0)
        return radio_->getPacketLength();   /* not LoRa */

    const auto read2 = [this](uint16_t cmd, uint8_t *two) {
        packet_.state = mod_->SPIreadStream(cmd, two, 2);
        return packet_.state == RADIOLIB_ERR_NONE;
    };
    uint8_t flags[2] = {}, where[2] = {};
    bool bad = false;

    packet_ = {};
    bool ok = read2(RADIOLIB_SX126X_CMD_GET_IRQ_STATUS, flags);
    for (int look = 0; ok && look < 2 && (flags[1] & RADIOLIB_SX126X_IRQ_RX_DONE); look++) {
        const uint32_t irq = ((uint32_t)flags[0] << 8) | flags[1];
        /* RadioLib's verdict (SX126x::readData()); once bad, the take stays bad. */
        bad = bad || (irq & RADIOLIB_SX126X_IRQ_CRC_ERR) ||
              ((irq & RADIOLIB_SX126X_IRQ_HEADER_ERR) && !(irq & RADIOLIB_SX126X_IRQ_HEADER_VALID));
        packet_.state = radio_->clearIrqFlags(irq);
        ok = packet_.state == RADIOLIB_ERR_NONE &&
             read2(RADIOLIB_SX126X_CMD_GET_RX_BUFFER_STATUS, where) &&
             read2(RADIOLIB_SX126X_CMD_GET_IRQ_STATUS, flags);
    }
    if (!ok)
        return 1;

    /* An RxDone still there: it cannot be told whose length was read. A CRC error still there:
     * the clear above took its RxDone along. A header error alone is another frame's: the chip
     * goes on searching (datasheet 9.6). */
    if (bad || (flags[1] & (RADIOLIB_SX126X_IRQ_RX_DONE | RADIOLIB_SX126X_IRQ_CRC_ERR))) {
        packet_.state = RADIOLIB_ERR_CRC_MISMATCH;
        return 1;
    }
    packet_.len = where[0];
    packet_.start = where[1];
    return packet_.len;
}

int16_t Sx1262Driver::readData(uint8_t *data, size_t len)
{
    if (sf_.load() == 0)
        return radio_->readData(data, len);   /* not LoRa */

    if (packet_.state != RADIOLIB_ERR_NONE)
        return packet_.state;

    const uint8_t cmd[] = { RADIOLIB_SX126X_CMD_READ_BUFFER, packet_.start };
    return mod_->SPIreadStream(cmd, sizeof(cmd), data, len < packet_.len ? len : packet_.len);
}

/* --- A frame still arriving -------------------------------------------------- */

/*
 * Every restart of reception goes through driver->startReceive(), so this is
 * the one place that decides which IRQs the chip latches during reception.
 * RadioLib's default set already has HEADER_VALID, but HEADER_VALID comes
 * (preamble + 4.25 + 8) symbols into a frame, ~41 ms at SF8 with an 8-symbol
 * preamble: a CAD probe every 50 ms would land before it most of the time.
 * PREAMBLE_DETECTED comes a few symbols in. The DIO1 mask is unchanged, so the
 * RX callback still fires on RxDone only. The CAD probe is LoRa-only, so FSK
 * keeps RadioLib's own no-argument call.
 */
int16_t Sx1262Driver::startReceive()
{
    if (sf_.load() == 0)
        return radio_->startReceive();   /* not LoRa */

    return radio_->startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF,
                                RADIOLIB_IRQ_RX_DEFAULT_FLAGS |
                                    (1UL << RADIOLIB_IRQ_PREAMBLE_DETECTED),
                                RADIOLIB_IRQ_RX_DEFAULT_MASK, 0);
}

/*
 * The IRQ status is latched: every bit stays set until it is cleared. A
 * re-arm clears them all; the drain clears those it read with the packet.
 * RX_DONE next to a preamble/header bit means a frame is complete, and it goes
 * to the drain.
 *
 * HEADER_ERR does not end anything: it raises no DIO1 interrupt, so no drain
 * or re-arm follows and it stays latched while the receiver goes on
 * searching. A later frame's PREAMBLE_DETECTED latches next to it, and only
 * the bits say nothing about which came first -- so a preamble or header bit
 * counts as a frame in progress, with or without HEADER_ERR. A stale pair
 * (and a PREAMBLE_DETECTED that noise set) is what the CAD probe's bound is
 * for (radio_cad.cpp); the scan after it clears the flags.
 */
RadioRxProgress Sx1262Driver::rxProgress()
{
    if (sf_.load() == 0)
        return RADIO_RX_PROGRESS_NONE;   /* not LoRa */

    const uint32_t irq = radio_->getIrqFlags();

    if (irq & RADIOLIB_SX126X_IRQ_RX_DONE)
        return RADIO_RX_PROGRESS_NONE;
    if (irq & RADIOLIB_SX126X_IRQ_HEADER_VALID)
        return RADIO_RX_PROGRESS_HEADER;
    if (irq & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED)
        return RADIO_RX_PROGRESS_PREAMBLE;
    return RADIO_RX_PROGRESS_NONE;
}

/* --- D8 diagnosis for a failed begin() -------------------------------------- */

void sx1262_diagnose_begin_failure(const char *band, int state)
{
    const DaemonHardwareProfile *hw = &daemon_hw_profile;
    char pins[96];

    snprintf(pins, sizeof(pins), "CS=%d DIO1=%d RST=%d BUSY=%d TXEN=%d",
             hw->cs, hw->irq, hw->rst, hw->gpio, hw->txen);

    if (state == RADIOLIB_ERR_CHIP_NOT_FOUND) {
        printf("[%s] diagnosis (profile %s): SX1262 does not answer (version "
               "string / BUSY verification failed) - HAT missing, wrong "
               "profile or wiring; pins per profile: %s (is another process "
               "holding one of these lines?)\n",
               band, hw->name, pins);
        return;
    }

    printf("[%s] diagnosis (profile %s): begin() error %d; pins per profile: "
           "%s (is another process holding one of these lines?)\n",
           band, hw->name, state, pins);
}

/* --- CAD scan parameters ---------------------------------------------------- */

void Sx1262Driver::setCadScanParams(const RadioCadScanParams &params)
{
    cad_params_ = params;
}

bool Sx1262Driver::loraSfBw(int *sf, float *bw_khz) const
{
    int s = sf_.load();

    if (s == 0)
        return false;
    *sf = s;
    *bw_khz = bw_khz_.load();
    return true;
}

/* --- CAD deadline ----------------------------------------------------------- */
/*
 * How long scanChannel() waits for the chip's CadDone signal. The chip listens
 * for at most 16 symbols (SET CADSYM) and needs about one more to decide:
 *
 *     deadline = 2 x 17 symbol times, floor 50 ms
 *
 * As in the SX127x driver the factor and the floor are an engineering choice:
 * the deadline stops an endless wait on a chip whose signal never comes, it
 * does not time the scan. The floor covers the chip's own start (oscillator)
 * before the scan, which the formula does not count.
 *
 * Worked ends: SF7/500 kHz -> 8.7 ms, so the floor applies.
 * SF12/7.8 kHz -> 17 symbols take 8.9 s, deadline about 17.9 s.
 */
std::chrono::microseconds sx1262_cad_deadline(int sf, float bw_khz)
{
    const std::chrono::microseconds floor = std::chrono::milliseconds(50);

    if (sf < 5 || sf > 12 || !(bw_khz > 0.0f))   /* never shift or divide by a bad value */
        return floor;

    const double symbol_us = (double)(1u << sf) * 1000.0 / (double)bw_khz;
    const std::chrono::microseconds deadline((long long)(2.0 * 17.0 * symbol_us));

    return deadline > floor ? deadline : floor;
}

/* Exit mode, timeouts and IRQ flags/mask give the bytes RadioLib's no-argument
 * scanChannel() sends (SX126x.cpp:411-425 at RadioLib 8.0.0; setCad's
 * default exit mode is GOTO_STDBY): only the three parameters can differ.
 *
 * The wait for CadDone is the driver's own: RadioLib's scanChannel() waits for
 * the interrupt line without a limit (SX126x.cpp:436 at RadioLib 8.0.0), so a
 * DIO1 signal that never arrives would hold the caller, and radio_mutex, for
 * good. */
int16_t Sx1262Driver::scanChannel()
{
    ChannelScanConfig_t cfg = {
        .cad = {
            .symNum = cad_params_.sym_code,
            .detPeak = cad_params_.det_peak,
            .detMin = cad_params_.det_min,
            .exitMode = RADIOLIB_SX126X_CAD_GOTO_STDBY,
            .rxTimeout = 0,
            .rxSymbols = 0,
            .irqFlags = RADIOLIB_IRQ_CAD_DEFAULT_FLAGS,
            .irqMask = RADIOLIB_IRQ_CAD_DEFAULT_MASK,
        },
    };

    int16_t state = radio_->startChannelScan(cfg);

    if (state != RADIOLIB_ERR_NONE)
        return state;

    const std::chrono::microseconds limit =
        sx1262_cad_deadline(sf_.load(), bw_khz_.load());
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + limit;

    for (;;) {
        /* The line BEFORE the clock, every turn: a scan that ended while
         * Linux had us descheduled is still read as its result. */
        if (mod_->hal->digitalRead(mod_->getIrq()))
            return radio_->getChannelScanResult();

        if (std::chrono::steady_clock::now() >= deadline)
            break;

        /* A real sleep, not hal->yield(): see Sx127xDriver::scanChannel(). */
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    /* The chip's own flag tells the two causes apart. Either way the verdict
     * is unknown, never FREE and never BUSY. */
    const bool chip_done =
        (radio_->getIrqFlags() & RADIOLIB_SX126X_IRQ_CAD_DONE) != 0;
    const long long limit_ms = (long long)(limit.count() / 1000);

    if (chip_done)
        printf("[sx1262] channel check: the chip finished its scan, but its "
               "DIO1 signal did not arrive within %lld ms: check the DIO1 "
               "line and the --hw preset\n", limit_ms);
    else
        printf("[sx1262] channel check: the chip did not report a "
               "finished scan within %lld ms\n", limit_ms);

    /* Leave CAD mode rather than abandon the chip in it. */
    radio_->standby();
    return RADIOLIB_ERR_RX_TIMEOUT;
}

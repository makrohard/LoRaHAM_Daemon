#ifndef LORAHAM_SX1262_DRIVER_H
#define LORAHAM_SX1262_DRIVER_H

#include <atomic>
#include <chrono>
#include <memory>

#include <RadioLib.h>

#include "radio_driver.h"

/* --- SX1262 driver ---------------------------------------------------------- */
/*
 * The concrete RadioDriver for the SX126x family (Waveshare SX1262 LoRaWAN
 * Node HAT; the LF and HF variants are pin-identical and the band comes from
 * --radio).
 *
 * The chip differences from SX127x, encapsulated here:
 *  - TCXO is fed from DIO3: begin() and beginFSK() set the TCXO reference
 *    voltage from the hardware profile.
 *  - RX/TX switching: DIO2 as the RF switch (setDio2AsRfSwitch), with
 *    TXEN/ANT_SW optionally as GPIO through Module::setRfSwitchPins.
 *  - Sync word: RadioLib maps the SX127x byte (0x12/0x2B) through the
 *    compatibility control bits (setSyncWord(byte, 0x44)); on-air
 *    compatibility with SX127x peers is a bench item.
 *  - CRC: setCRC(len) -- LoRa CRC on == 2 bytes, off == 0.
 *  - Power range -9..+22 dBm (RadioLib validates; the CONF policy is 0..20,
 *    or with --high-power up to the preset's ceiling, inside the chip's range).
 *  - No OOK, and the FSK RXBW raster differs from the SX127x (RadioLib
 *    validates the chip's own raster and rejects foreign values).
 *  - Live RSSI through the GetRssiInst command (RadioLib getRSSI(false)),
 *    never through SX127x register addresses.
 */

class Sx1262Driver : public RadioDriver {
public:
    /* ocp_ma: the PA over-current limit, from --ocp or the 100 mA default
     * (daemon_ocp_boot.h), written after every RadioLib init.
     * high_power: the process's --high-power permission; it admits POWER
     * above 20 up to the preset's ceiling (config_policy.h). Defence in
     * depth, as on SX127x: the whole-command prevalidation has already
     * refused a value the process may not apply. Last, so a caller that
     * gives only ocp_ma keeps its meaning. */
    Sx1262Driver(Module *mod, float tcxo_voltage, int txen_pin,
                 int ocp_ma = 100, bool high_power = false);

    int16_t begin(const RadioRfDefaults *defaults) override;
    int16_t switchMode(RadioMode_t mode,
                       const RadioRfDefaults *defaults) override;
    int16_t applyLoraParam(const char *tag, const std::string &key,
                        const std::string &val) override;
    int16_t applyFskParam(const char *tag, const std::string &key,
                       const std::string &val) override;
    float readLiveRssi(RadioMode_t mode, bool is_hf) override;
    float rssiProbe() override;

    /* Reads the SX126x IRQ status and reports RxDone. See
     * RadioDriver::rxDonePending(): only meaningful after standby(). */
    bool rxDonePending() override;

    /* LoRa: the chip stays in continuous RX after a packet (datasheet 13.1.5). */
    bool receiving() override;

    /* LoRa: takes the finished packet's flags, length and buffer start and clears its flags.
     * 0 = the flags were read, without RxDone or CRC error, or the packet is empty. When a step
     * failed, the packet is bad or one more RxDone is left, it is 1, so that the caller goes on to
     * readData(), which returns the error.
     * readData() reads at the start and length taken here. FSK: RadioLib's own calls. */
    size_t getPacketLength() override;
    int16_t readData(uint8_t *data, size_t len) override;

    /* RadioLib's continuous RX with PREAMBLE_DETECTED latched on top of the
     * default flags, so rxProgress() sees a frame from its preamble on. DIO1
     * still rises on RxDone only. FSK: RadioLib's no-argument call. */
    int16_t startReceive() override;

    /* The latched IRQ status: PREAMBLE_DETECTED / HEADER_VALID without
     * RX_DONE. See RadioDriver::rxProgress(). */
    RadioRxProgress rxProgress() override;

    /* CAD with the parameters from setCadScanParams(), sent as RadioLib's
     * scanChannel(const ChannelScanConfig_t &) sends them; until the first
     * call every field is RADIOLIB_SX126X_CAD_PARAM_DEFAULT, the no-argument
     * scan. The wait for the chip's CadDone signal ends at
     * sx1262_cad_deadline(): then one log line, standby and
     * RADIOLIB_ERR_RX_TIMEOUT. */
    int16_t scanChannel() override;
    void setCadScanParams(const RadioCadScanParams &params) override;
    bool loraSfBw(int *sf, float *bw_khz) const override;

    const char *chipName() const override;
    DaemonChipFamily chipFamily() const override
    {
        return DAEMON_CHIP_FAMILY_SX1262;
    }

private:
    Module *mod_;
    std::unique_ptr<SX1262> radio_;
    float tcxo_voltage_;
    int txen_pin_;
    int ocp_ma_;
    bool high_power_;   /* the process's --high-power permission (defence in depth) */

    /* What loraSfBw() reports: written on the main loop at every apply,
     * read by the CAD probe on the TX worker (both under radio_mutex);
     * atomic so GET STATUS may read them without it. sf_ 0 = not LoRa. */
    std::atomic<int> sf_{0};
    std::atomic<float> bw_khz_{0.0f};
    /* The packet getPacketLength() took, for readData(). */
    struct {
        int16_t state;
        size_t len;
        uint8_t start;
    } packet_ = {};
    RadioCadScanParams cad_params_ = { RADIOLIB_SX126X_CAD_PARAM_DEFAULT,
                                       RADIOLIB_SX126X_CAD_PARAM_DEFAULT,
                                       RADIOLIB_SX126X_CAD_PARAM_DEFAULT };
};

RadioDriver *sx1262_driver_create(Module *mod, float tcxo_voltage,
                                  int txen_pin, int ocp_ma, bool high_power);

/* The longest scanChannel() waits for CadDone at this LoRa SF and bandwidth
 * (sx1262_driver.cpp: twice the longest scan, floor 50 ms). */
std::chrono::microseconds sx1262_cad_deadline(int sf, float bw_khz);

/*
 * D8 (SX126x): exactly one profile-aware diagnostic line for a failed
 * begin(). It relies on RadioLib's own chip verification (version string plus
 * the BUSY protocol) and issues no hand-rolled pre-begin commands.
 */
void sx1262_diagnose_begin_failure(const char *band, int state);

#endif

#ifndef LORAHAM_RADIO_UNITS_H
#define LORAHAM_RADIO_UNITS_H

#include <math.h>

#include <RadioLib.h>

#include "radio_hz.h"

/*
 * The SX126x TCXO reference voltage on DIO3. The hardware profiles hold it as a
 * float: 0 (or less) = a crystal, no TCXO; otherwise one of the eight voltages
 * the chip offers, matched within 1 mV (RadioLib 7's setTCXO() tolerance). Any
 * other value is refused (false), and begin() returns
 * RADIOLIB_ERR_INVALID_TCXO_VOLTAGE without touching the chip.
 */
static inline bool radio_tcxo_voltage(float volts, RadioLibTCXOVoltage_t *out)
{
    static const struct { float volts; RadioLibTCXOVoltage_t code; } table[] = {
        { 1.6f, Voltage1V6 }, { 1.7f, Voltage1V7 }, { 1.8f, Voltage1V8 },
        { 2.2f, Voltage2V2 }, { 2.4f, Voltage2V4 }, { 2.7f, Voltage2V7 },
        { 3.0f, Voltage3V0 }, { 3.3f, Voltage3V3 },
    };

    if (volts <= 0.0f) {
        *out = VoltageNone;
        return true;
    }
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (fabsf(volts - table[i].volts) <= 0.001f) {
            *out = table[i].code;
            return true;
        }
    }
    return false;
}

#endif

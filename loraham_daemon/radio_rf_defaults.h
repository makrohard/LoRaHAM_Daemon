#ifndef LORAHAM_RADIO_RF_DEFAULTS_H
#define LORAHAM_RADIO_RF_DEFAULTS_H

#include <stdint.h>

/* Boot RF defaults applied inside RadioDriver::begin(). LDRO: <0 = automatic
 * from SF/BW, >=0 = forced to value; each driver's begin() applies it (its own
 * setter order). */
typedef struct RadioRfDefaults {
    float freq_mhz;
    int spreading_factor;
    float bandwidth_khz;
    uint8_t sync_word;
    int preamble_len;
    int coding_rate;
    bool crc_on;
    int ldro;                /* <0: auto; 0/1: forced value */
    int power_dbm;
} RadioRfDefaults;

#endif

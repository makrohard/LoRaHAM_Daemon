#ifndef LORAHAM_RADIO_HZ_H
#define LORAHAM_RADIO_HZ_H

#include <math.h>
#include <stdint.h>

/* --- The daemon's units at the RadioLib boundary ---------------------------- */
/*
 * The daemon's protocol, policy, STATUS and replay store keep frequency in MHz,
 * bandwidths and FSK deviation in kHz and the FSK bit rate in kbps, as floats.
 * RadioLib 8 takes all of them as integers in Hz (bit rate in bps). These are
 * the only conversions, applied at each RadioLib call and where the policy
 * tests a limit of the chip: the value rounded to the nearest Hz from the float
 * the daemon holds. A value that is not above zero converts to 0; the daemon's
 * own validation never passes one.
 */
static inline uint32_t radio_hz_from_mhz(float mhz)
{
    return mhz > 0.0f ? (uint32_t)lround((double)mhz * 1e6) : 0u;
}

static inline uint32_t radio_hz_from_khz(float khz)
{
    return khz > 0.0f ? (uint32_t)lround((double)khz * 1e3) : 0u;
}

/* kbps -> bps: the same factor as kHz -> Hz. */
static inline uint32_t radio_bps_from_kbps(float kbps)
{
    return radio_hz_from_khz(kbps);
}

#endif

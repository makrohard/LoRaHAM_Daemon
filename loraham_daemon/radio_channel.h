#ifndef LORAHAM_RADIO_CHANNEL_H
#define LORAHAM_RADIO_CHANNEL_H

#include <stdbool.h>
#include <sys/select.h>
#include "event_loop.h"
#include "client_slot.h"

/* --- Radio channel identity --- */

typedef enum {
    RADIO_BAND_433 = 433,
    RADIO_BAND_868 = 868,
    RADIO_BAND_915 = 915
} RadioBand_t;

/* --- Radio modem mode --- */

typedef enum {
    RADIO_MODE_LORA,
    RADIO_MODE_FSK
} RadioMode_t;

/* --- Radio channel socket/client state --- */

typedef struct {
    RadioBand_t band;
    const char *data_socket_path;
    const char *framed_data_socket_path;
    const char *conf_socket_path;
    int *data_listen_fd;
    int *framed_data_listen_fd;
    int *conf_listen_fd;
    ClientSlot *data_slots;
    ClientSlot *framed_data_slots;
    ClientSlot *conf_slots;
} RadioChannelIo;

void radio_channel_io_init(RadioChannelIo *ch,
                           RadioBand_t band,
                           const char *data_socket_path,
                           const char *framed_data_socket_path,
                           const char *conf_socket_path,
                           int *data_listen_fd,
                           int *framed_data_listen_fd,
                           int *conf_listen_fd,
                           ClientSlot *data_slots,
                           ClientSlot *framed_data_slots,
                           ClientSlot *conf_slots);

int radio_channel_open_sockets(RadioChannelIo *ch);
/* data_read_paused: the raw DATA clients are not read from until the next call
 * (the send queue has no room), so their unread bytes must not wake the wait. */
void radio_channel_reconcile_fds(RadioChannelIo *ch, EventLoopSet *set,
                                 bool data_read_paused);
void radio_channel_accept_ready(RadioChannelIo *ch, const EventLoopReadySet *ready);
void radio_channel_flush_ready(RadioChannelIo *ch, const EventLoopReadySet *ready);

/* Live-RSSI reads are chip-specific and live in the driver
 * (RadioDriver::readLiveRssi). */

#endif

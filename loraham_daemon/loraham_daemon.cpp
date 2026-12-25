/******************************************************************************
 * Copyright (C) 2026  LoRaHAM / Alexander Walter
 * Copyright (C) 2026  Johannes Loose <410733@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
 * FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program.  If not, see <https://www.gnu.org/licenses/>.
 *****************************************************************************/
/*
 * Main runtime for the LoRaHAM radio daemon.
 *
 * Public interface, build notes, and examples live in README.md.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <strings.h>
#include <getopt.h>
#include <errno.h>
#include <unistd.h>

#include <RadioLib.h>

#include "daemon_ch341_runtime.h"
#include "daemon_protocol.h"
#include "daemon_version.h"
#include "daemon_timing.h"
#include "daemon_stats.h"
#include "daemon_lifecycle.h"
#include "daemon_stdout_stamp.h"
#include "daemon_band.h"
#include "daemon_usb_wait.h"
#include "daemon_radio_selection.h"
#include "hardware_profile.h"
#include "loraham_runtime.h"
#include "daemon_tx_mode_boot.h"
#include "daemon_cad_monitor_boot.h"
#include "daemon_cad_rssi_boot.h"
#include "daemon_rflog.h"
#include "daemon_high_power_boot.h"
#include "daemon_ocp_boot.h"
#include "ch341_loader.h"
#include "config_policy.h"

/* build.sh passes the pine64 commit from .github/ci/libpinedio.lock; a build
 * without it refuses every Meshstick library (see ch341_loader.cpp). */
#ifndef LORAHAM_CH341_PIN_EXPECTED
#define LORAHAM_CH341_PIN_EXPECTED ""
#endif
#include "daemon_radio_runtime.h"
#include "daemon_data_tx_runtime.h"
#include "daemon_log.h"
#include "daemon_rx.h"
#include "daemon_monitoring.h"
#include "daemon_io_runtime.h"
#include "daemon_instance_lock.h"
#include "event_loop.h"
#include "daemon_socket_dispatch.h"
#include "radio_controller.h"
#include "config_dispatch.h"
#include "daemon_config_runtime.h"

/* --- Shutdown cleanup ---------------------------------------------------- */
static void daemon_shutdown_cleanup(EventLoopSet *event_set)
{
    daemon_debug_ctx("LIFE", "stopping the radio modules");
    daemon_radio_shutdown_cleanup();

    daemon_rflog_stop();

    daemon_debug_ctx("LIFE", "closing the event backend");
    event_loop_close(event_set);

    daemon_debug_ctx("LIFE", "closing clients");
    daemon_io_shutdown_cleanup();

    daemon_debug_ctx("LIFE", "removing socket files");

    /* Release per-band ownership only after all sockets are closed/unlinked, so
     * a same-band restart cannot bind sockets that this instance then deletes. */
    daemon_debug_ctx("LIFE", "releasing the instance lock");
    daemon_instance_lock_release();
}

/* --- Event wait/runtime -------------------------------------------------- */
static int daemon_wait_for_events(EventLoopSet *event_set,
                                   EventLoopReadySet *readfds)
{
    int ret = event_loop_wait(event_set, readfds,
                              DAEMON_EVENT_LOOP_TIMEOUT_USEC);

    if (ret > 0)
        daemon_debug_ctx("SOCKET", "%d event(s)", ret);

    return ret;
}

static void daemon_runtime_init(EventLoopSet *event_set)
{
    // Initialize event backend.
    if (event_loop_init(event_set) != 0) {
        perror("epoll");
        printf("[Daemon] event backend could not be started, exiting.\n");
        daemon_shutdown_cleanup(event_set);
        exit(EXIT_FAILURE);
    }

    printf("[Daemon] event backend: %s\n",
           event_loop_backend_name(event_loop_backend(event_set)));

    /* Stop-signal handlers are installed earlier, in daemon_io_init(), right
     * after the instance lock is acquired (see M4-P2). */
}

/* --- Loop context --------------------------------------------------------- */
typedef struct {
    DaemonDeadlineTimer cad_timer;
    DaemonDeadlineTimer rssi_timer;
    DaemonDeadlineTimer stats_timer;
    DataTxDaemonContext data_tx_ctx;
    ConfigDispatchContext config_ctx;
} DaemonLoopContext;

static void daemon_loop_context_init(DaemonLoopContext *ctx)
{
    DaemonTimeMs now = daemon_now_ms();    // CAD monitoring timer.
    daemon_deadline_timer_init(&ctx->cad_timer,
                                now,
                                DAEMON_CAD_POLL_INTERVAL_MS);



    // RSSI timer.
    daemon_deadline_timer_init(&ctx->rssi_timer,
                               now,
                               DAEMON_RSSI_INTERVAL_MS);

    // Periodic operator stats.
    daemon_stats_start(now);
    daemon_deadline_timer_init(&ctx->stats_timer,
                               now,
                               DAEMON_STATS_LOG_INTERVAL_MS);

    // DATA TX context.
    ctx->data_tx_ctx = daemon_data_tx_context(&radio_controller);

    // CONFIG context (CONF slots are initialized in daemon_io_init).
    ctx->config_ctx = daemon_config_context();
}

/* --- Main runtime context ------------------------------------------------ */
typedef struct {
    EventLoopSet event_set;
    EventLoopReadySet readfds;
    uint8_t buf[buf_SIZE];     // CONF read scratch buffer.
    uint8_t rx_buf[buf_SIZE];  // RF RX buffer.
    DaemonLoopContext loop_ctx;
} DaemonMainContext;

static void daemon_main_context_init(DaemonMainContext *ctx)
{
    daemon_debug_ctx("LIFE", "initialising the runtime context");
    daemon_runtime_init(&ctx->event_set);
    daemon_loop_context_init(&ctx->loop_ctx);
    daemon_io_sync_event_fds(&ctx->event_set, false);
    daemon_debug_ctx("LIFE", "runtime context ready");
}

/* --- Main loop logging --------------------------------------------------- */
static void daemon_log_loop_start(void)
{
    printf("[Daemon] starting the polling loop for LoRa and sockets (radio=%s)\n",
           daemon_radio_selection_name(daemon_radio_selection));
}

/* --- Radio polling order ------------------------------------------------- */
static void daemon_process_radio_polling(DaemonDeadlineTimer *cad_timer,
                                          DaemonDeadlineTimer *rssi_timer,
                                          DaemonDeadlineTimer *stats_timer,
                                          uint8_t (&rx_buf)[buf_SIZE])
{
    daemon_process_radio(rx_buf);

    // Monitoring: CAD/RSSI/status stats.
    daemon_process_monitoring(cad_timer, rssi_timer, stats_timer);
}

/* --- Main loop iteration ------------------------------------------------- */
static void daemon_process_loop_iteration(EventLoopSet *event_set,
                                           EventLoopReadySet *readfds,
                                           DaemonLoopContext *loop_ctx,
                                           uint8_t *buf,
                                           uint8_t (&rx_buf)[buf_SIZE])
{
    // Wait for socket events.
    int ret = daemon_wait_for_events(event_set, readfds);
    if (ret < 0) {
        switch (daemon_lifecycle_classify_wait_error(
                    errno, daemon_lifecycle_stop_requested())) {
        case DAEMON_WAIT_ERROR_STOPPING:
            daemon_debug_ctx("LIFE", "event wait interrupted by stop");
            return;
        case DAEMON_WAIT_ERROR_SILENT:
            daemon_debug_ctx("LIFE",
                             "event wait interrupted by a signal (EINTR)");
            return;
        case DAEMON_WAIT_ERROR_LOG:
            break;
        }

        perror("event_loop_wait");

        if (event_loop_registration_failed(event_set))
            daemon_lifecycle_request_stop(0);

        return;
    }

    daemon_radio_check_runtime();
    daemon_usb_wait_tick();

    // Process ready socket clients.
    daemon_process_ready_sockets(&loop_ctx->config_ctx,
                                 &loop_ctx->data_tx_ctx,
                                 readfds, buf);

    daemon_process_radio_polling(&loop_ctx->cad_timer,
                                 &loop_ctx->rssi_timer,
                                 &loop_ctx->stats_timer,
                                 rx_buf);

    /* A full send queue: the raw DATA step reads nothing (data_tx.h), so its
     * clients leave the wait until there is room. Their unread bytes would
     * end every wait at once, and the loop would spin for the whole send. */
    daemon_io_sync_event_fds(event_set,
                             data_tx_queue_capacity_bytes(&loop_ctx->data_tx_ctx) == 0);
}

/* --- Polling loop -------------------------------------------------------- */
static void daemon_run_polling_loop(DaemonMainContext *ctx)
{
    daemon_log_loop_start();
    daemon_debug_ctx("LIFE", "polling active");

    while (!daemon_lifecycle_stop_requested()) {
        daemon_process_loop_iteration(&ctx->event_set,
                                      &ctx->readfds,
                                      &ctx->loop_ctx,
                                      ctx->buf,
                                      ctx->rx_buf);
    }
}

/* --- Daemon run ---------------------------------------------------------- */
static void daemon_run(void)
{
    DaemonMainContext main_ctx;
    daemon_main_context_init(&main_ctx);

    daemon_run_polling_loop(&main_ctx);

    daemon_log("stop requested");
    daemon_debug_ctx("LIFE", "shutdown starting");
    daemon_shutdown_cleanup(&main_ctx.event_set);
    daemon_debug_ctx("LIFE", "shutdown complete");
    /* A line that was built but never terminated would otherwise be lost. */
    daemon_stdout_stamp_flush_partial();
}


/* --- Startup helpers ----------------------------------------------------- */

static void daemon_print_usage(const char *argv0)
{
    printf("%s\n", LORAHAM_DAEMON_VERSION_TEXT);
    printf("\n");
    printf("Usage:\n");
    printf("  %s [options]\n", argv0);
    printf("\n");
    printf("Options:\n");
    printf("  -d, --daemon     run in the background, log: /tmp/lora_daemon.log\n");
    printf("                   (/tmp/lora_daemon-<id>.log with --id)\n");
    printf("  -v, --version    print the version and exit\n");
    printf("      --debug      enable the debug log\n");
    printf("      --radio MODE select the radio: 433, 868, 915 (required; 915 only\n");
    printf("                   for pinedio-usb-1262 and meshstick-1262)\n");
    printf("      --id ID      instance id: 1-16 of a-z 0-9 -, first a letter; names the\n");
    printf("                   sockets lora-ID.sock, loraf-ID.sock, loraconf-ID.sock and the\n");
    printf("                   lock instance-ID.lock instead of the band (default: none)\n");
    printf("      --usb-serial S  USB stick presets only: open the stick with this serial\n");
    printf("                   (1-8 characters; for two or more sticks;\n");
    printf("                   default: the only stick, or the one stick without a serial)\n");
    printf("      --usb-port P USB stick presets only: open the stick on USB port P\n");
    printf("                   (<bus>-<port>[.<port>...], as in sysfs), whatever its serial\n");
    printf("                   says; not with --usb-serial)\n");
    printf("      --hw PRESET  hardware profile: %s\n",
           daemon_hardware_profile_known());
    printf("                   (default: loraham)\n");
    printf("      --radio-error MODE  on a radio I/O error after start: retry, exit\n");
    printf("                          (default: retry on a USB stick preset, exit on an SPI board);\n");
    printf("                          retry: where the daemon can recover in-process; today the USB stick\n");
    printf("      --tx-mode MODE      TX mode: direct, managed (default: managed)\n");
    printf("      --cad-monitor VAL   CAD=0/1 monitor: on, off (default: off)\n");
    printf("      --cad-rssi DBM      CAD busy threshold, integer dBm -130..0 (default: -90)\n");
    printf("      --high-power        permit POWER=20 on an SX127x board (+20 dBm), 21..22 on\n"
           "                          meshstick-1262 (default: off)\n");
    printf("                          datasheet: duty cycle <= 1 %%, VSWR <= 3:1; nothing enforces it\n");
    printf("      --ocp MA            PA over-current limit in mA, every power level\n");
    printf("                          SX127x: %s (default: 100)\n",
           daemon_ocp_valid_text(DAEMON_CHIP_FAMILY_SX127X));
    printf("                          SX1262: %s (default: 100)\n",
           daemon_ocp_valid_text(DAEMON_CHIP_FAMILY_SX1262));
    printf("      --rflog VAL         RF log, one line per frame received or sent: on, off (default: off)\n");
    printf("      --rflog-path PATH   the RF log's file, an absolute path; --rflog on needs it\n");
    printf("  -h, --help       print this help and exit\n");
    printf("\n");
    printf("Sockets (only those of the selected band are created):\n");
    printf("  DATA  433: %s\n", DATA433_SOCKET);
    printf("  DATA  868: %s\n", DATA868_SOCKET);
    printf("  DATAF 433: %s\n", DATA433_FRAMED_SOCKET);
    printf("  DATAF 868: %s\n", DATA868_FRAMED_SOCKET);
    printf("  CONF  433: %s\n", CONF433_SOCKET);
    printf("  CONF  868: %s\n", CONF868_SOCKET);
    printf("  DATA  915: %s\n", DATA915_SOCKET);
    printf("  DATAF 915: %s\n", DATA915_FRAMED_SOCKET);
    printf("  CONF  915: %s\n", CONF915_SOCKET);
    printf("  (directory /run/loraham; group loraham for client access;\n");
    printf("   LORAHAM_SOCKET_DIR overrides it for dev and test runs only)\n");
    printf("\n");
}

static void daemon_print_version(void)
{
    printf("%s\n", LORAHAM_DAEMON_VERSION_TEXT);
}

static void daemon_print_startup_version(void)
{
    printf("[Daemon] %s\n", LORAHAM_DAEMON_VERSION_TEXT);
}

/* --usb-serial: 1-8 printable characters without a space (pine64 compares 8). */
static const char *g_usb_serial = NULL;

static bool daemon_usb_serial_valid(const char *s)
{
    size_t n;

    if (!s)
        return false;
    n = strlen(s);
    if (n < 1 || n > 8)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] <= 0x20 || s[i] >= 0x7f)
            return false;
    return true;
}

/* --usb-port: "<bus>-<port>[.<port>...]" as sysfs names it: numbers of 1-3
 * digits, at most 7 ports (the USB tier limit). */
static const char *g_usb_port = NULL;
/* --radio-error: 0 omitted (by preset: retry on a USB stick, exit on SPI), 1 retry, 2 exit. */
static int g_radio_error = 0;

static bool daemon_usb_port_valid(const char *s)
{
    int digits = 0, ports = 0;
    bool dash = false;

    if (!s || strlen(s) > 31)
        return false;
    for (const char *p = s;; p++) {
        if (*p >= '0' && *p <= '9') {
            if (++digits > 3)
                return false;
            continue;
        }
        if (digits == 0)
            return false;                   /* an empty number */
        digits = 0;
        if (dash && ++ports > 7)
            return false;
        if (*p == '\0')
            return dash;
        if (*p == '-' && !dash)
            dash = true;
        else if (!(*p == '.' && dash))
            return false;
    }
}

static bool daemon_parse_args(int argc, char *argv[])
{
    int opt;
    bool is_daemon = false;
    static const struct option long_options[] = {
        {"daemon",      no_argument, 0, 'd'},
        {"version",     no_argument, 0, 'v'},
        {"debug",       no_argument, 0, 1000},
        {"radio",       required_argument, 0, 1001},
        {"tx-mode",     required_argument, 0, 1002},
        {"cad-monitor",     required_argument, 0, 1005},
        {"cad-rssi",        required_argument, 0, 1008},
        {"hw",          required_argument, 0, 1011},
        {"rflog",       required_argument, 0, 1012},
        {"rflog-path",  required_argument, 0, 1013},
        {"high-power",  no_argument,       0, 1014},
        {"ocp",         required_argument, 0, 1015},
        {"id",          required_argument, 0, 1016},
        {"usb-serial",  required_argument, 0, 1017},
        {"usb-port",    required_argument, 0, 1018},
        {"radio-error", required_argument, 0, 1019},
        {"help",        no_argument, 0, 'h'},
        {0, 0, 0, 0}
    };

    // Parse command-line options.
    while ((opt = getopt_long(argc, argv, "dvh", long_options, NULL)) != -1) {
        switch (opt) {
            case 'd':
                is_daemon = true;
                daemon_debug_ctx("STARTUP", "option -d recognised");
                break;
            case 'v':
                daemon_print_version();
                exit(EXIT_SUCCESS);
            case 1000:
                daemon_log_level = DAEMON_LOG_DEBUG;
                daemon_debug_ctx("STARTUP", "debug active");
                break;
            case 1001:
                if (!daemon_parse_radio_selection(optarg)) {
                    fprintf(stderr, "invalid radio mode: %s\n", optarg ? optarg : "");
                    fprintf(stderr, "allowed: 433, 868, 915\n");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --radio recognised: %s",
                                 daemon_radio_selection_name(daemon_radio_selection));
                break;
            case 1002:
                if (!daemon_set_tx_mode_boot_global(optarg)) {
                    fprintf(stderr, "invalid TX mode: %s\n", optarg ? optarg : "");
                    fprintf(stderr, "allowed: direct, managed\n");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --tx-mode recognised: %s", optarg);
                break;
            case 1005:
                if (!daemon_set_cad_monitor_boot_global(optarg)) {
                    fprintf(stderr, "invalid CAD monitor value: %s\n", optarg ? optarg : "");
                    fprintf(stderr, "allowed: on, off\n");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --cad-monitor recognised: %s", optarg);
                break;
            case 1008:
                if (!daemon_set_cad_rssi_boot_global(optarg)) {
                    fprintf(stderr, "invalid CAD RSSI value: %s\n", optarg ? optarg : "");
                    fprintf(stderr, "allowed: integer dBm between -130 and 0\n");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --cad-rssi recognised: %s", optarg);
                break;
            case 1011:
                if (!daemon_set_hardware_preset(optarg)) {
                    fprintf(stderr, "invalid hardware profile: %s\n", optarg ? optarg : "");
                    fprintf(stderr, "known: %s\n", daemon_hardware_profile_known());
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --hw recognised: %s", optarg);
                break;
            case 1012:
                if (!daemon_set_rflog_switch_global(optarg)) {
                    fprintf(stderr, "invalid RF log switch (on|off): %s\n", optarg ? optarg : "");
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --rflog recognised: %s", optarg);
                break;
            case 1013:
                if (!daemon_set_rflog_path_global(optarg)) {
                    fprintf(stderr, "invalid RF log path (an absolute path is required): %s\n", optarg ? optarg : "");
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --rflog-path recognised: %s", optarg);
                break;
            case 1014:
                daemon_set_high_power_boot_global();
                daemon_debug_ctx("STARTUP", "option --high-power recognised");
                break;
            case 1015:
                if (!daemon_set_ocp_boot_global(optarg)) {
                    fprintf(stderr, "invalid --ocp (an integer in mA): %s\n", optarg ? optarg : "");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --ocp recognised: %s", optarg);
                break;
            case 1016:
                if (!daemon_set_instance_id(optarg)) {
                    fprintf(stderr, "invalid --id (1-16 of a-z 0-9 -, starting with a letter): %s\n",
                            optarg ? optarg : "");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --id recognised: %s", optarg);
                break;
            case 1017:
                if (!daemon_usb_serial_valid(optarg)) {
                    fprintf(stderr, "invalid --usb-serial (1-8 printable characters, no space; "
                                    "pine64 compares the first 8): %s\n", optarg ? optarg : "");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                g_usb_serial = optarg;
                daemon_debug_ctx("STARTUP", "option --usb-serial recognised: %s", optarg);
                break;
            case 1018:
                if (!daemon_usb_port_valid(optarg)) {
                    fprintf(stderr, "invalid --usb-port (<bus>-<port>[.<port>...], e.g. 1-1.2): %s\n",
                            optarg ? optarg : "");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                g_usb_port = optarg;
                daemon_debug_ctx("STARTUP", "option --usb-port recognised: %s", optarg);
                break;
            case 1019:
                if (strcasecmp(optarg, "retry") == 0) {
                    g_radio_error = 1;
                } else if (strcasecmp(optarg, "exit") == 0) {
                    g_radio_error = 2;
                } else {
                    fprintf(stderr, "invalid --radio-error: %s\n", optarg);
                    fprintf(stderr, "allowed: retry, exit\n");
                    daemon_print_usage(argv[0]);
                    exit(EXIT_FAILURE);
                }
                daemon_debug_ctx("STARTUP", "option --radio-error recognised: %s", optarg);
                break;
            case 'h':
                daemon_print_usage(argv[0]);
                exit(EXIT_SUCCESS);
            default:
                daemon_print_usage(argv[0]);
                exit(EXIT_FAILURE);
        }
    }

    // The RF log the controller asked for must exist before the radio does:
    // "on" without a path, or an unopenable path, is a startup error, never a
    // silently absent log.
    {
        char rflog_err[512];
        if (!daemon_rflog_start(rflog_err, sizeof(rflog_err))) {
            fprintf(stderr, "%s\n", rflog_err);
            exit(EXIT_FAILURE);
        }
    }

    if (optind < argc) {
        fprintf(stderr, "unknown argument: %s\n", argv[optind]);
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }

    if (!daemon_radio_selection_is_set()) {
        fprintf(stderr, "missing option: --radio (433, 868 or 915)\n");
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }

    /* Selection is final: freeze the band descriptor, then resolve the
     * hardware preset against it; an unknown preset fails closed via the
     * standard usage-error path. */
    daemon_band_resolve(daemon_radio_selection_band());
    /* Every socket path must fit sun_path; measured whole, before any copy.
     * The same answer after every restart: the non-restartable exit. */
    {
        char why[DAEMON_SOCKET_PATH_ERROR_MAX];

        if (!daemon_band_socket_paths_ok(why, sizeof(why))) {
            printf("[SOCKET] refused: %s (exit %d).\n", why, LORAHAM_EXIT_LOCK_ERROR);
            fflush(stdout);
            exit(LORAHAM_EXIT_LOCK_ERROR);
        }
    }
    if (!daemon_hardware_profile_resolve(daemon_band()->band_number)) {
        fprintf(stderr, "invalid hardware profile: %s\n",
                daemon_hardware_preset_name());
        fprintf(stderr, "known: %s\n", daemon_hardware_profile_known());
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }
#ifdef LORAHAM_NO_LGPIO
    /* Built without lgpio: no SPI or GPIO of the Pi in this binary. Every
     * restart gives the same answer: the non-restartable exit. */
    if (!daemon_hw_profile.usb_ch341) {
        printf("[GPIO] refused: preset %s needs the Pi's SPI and GPIO, and this daemon was "
               "built without lgpio (USB stick presets only: meshstick-1262, pinedio-usb-1262, "
               "ch341-rfm98pw-433) (exit %d).\n",
               daemon_hardware_preset_name(), LORAHAM_EXIT_LOCK_ERROR);
        fflush(stdout);
        exit(LORAHAM_EXIT_LOCK_ERROR);
    }
#endif
    if ((g_usb_serial || g_usb_port) && !daemon_hw_profile.usb_ch341) {
        fprintf(stderr, "--usb-serial / --usb-port are only for a USB stick preset "
                        "(meshstick-1262, pinedio-usb-1262, ch341-rfm98pw-433)\n");
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }
    if (g_radio_error == 1 && !daemon_hw_profile.usb_ch341) {
        fprintf(stderr, "--radio-error retry is only for a USB stick preset "
                        "(an SPI board exits 5 on a radio I/O error)\n");
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }
    if (g_usb_serial && g_usb_port) {
        fprintf(stderr, "--usb-serial and --usb-port exclude each other\n");
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }
    daemon_debug_ctx("STARTUP", "hardware profile: %s (%s)",
                     daemon_hw_profile.name,
                     daemon_chip_family_name(daemon_hw_profile.family));

    /* --ocp against the chip the preset resolved to: a value the chip cannot
     * represent is refused, never rounded. */
    if (daemon_ocp_boot_given() &&
        !daemon_ocp_valid_ma(daemon_hw_profile.family,
                             daemon_ocp_boot_requested_ma())) {
        fprintf(stderr, "invalid --ocp for %s: %d mA (valid: %s)\n",
                daemon_chip_family_name(daemon_hw_profile.family),
                daemon_ocp_boot_requested_ma(),
                daemon_ocp_valid_text(daemon_hw_profile.family));
        daemon_print_usage(argv[0]);
        exit(EXIT_FAILURE);
    }

    /* A preset whose manufacturer specifies more than +20 dBm raises the
     * SX1262 POWER ceiling for this process (config_policy.h). */
    if (daemon_hw_profile.power_max_dbm > 0)
        config_policy_set_sx1262_power_max(daemon_hw_profile.power_max_dbm);

    /* The Meshstick's library is loaded here, before anything is opened or
     * claimed, and only for its preset: every other preset never calls
     * dlopen(). A missing or mismatching library is the same answer after
     * every restart, so the refusal is the non-restartable startup failure. */
    if (daemon_hw_profile.usb_ch341) {
        char why[512];

        if (!daemon_ch341_load(LORAHAM_CH341_PIN_EXPECTED, why, sizeof(why))) {
            printf("[CH341] refused: %s (exit %d).\n", why, LORAHAM_EXIT_LOCK_ERROR);
            exit(LORAHAM_EXIT_LOCK_ERROR);
        }
        printf("[CH341] Meshstick library loaded (pine64 %s)\n",
               daemon_ch341_api()->pin());
        /* The monitor and the stick are opened after the background fork and
         * the instance lock (daemon_io_init), never here: libusb's threads do not
         * survive fork(), and a duplicate --id must stop at its lock first. */
        daemon_ch341_set_usb_serial(g_usb_serial);
        daemon_ch341_set_usb_port(g_usb_port);
        daemon_ch341_set_radio_error_retry(g_radio_error != 2, g_radio_error == 1);
    }

    /* Chip selects: /dev/spidev0.1 exists only when the kernel owns CE0/CE1
     * (no dtoverlay=spi0-0cs). Same answer after every restart, so a refusal
     * is the non-restartable startup failure. */
    if (!daemon_hw_profile.usb_ch341 &&
        !daemon_hardware_profile_apply_spi(&daemon_hw_profile,
                                           access("/dev/spidev0.1", F_OK) == 0)) {
        printf("[SPI] refused: the kernel owns the chip selects (GPIO 8 and 7, "
               "/dev/spidev0.1 exists) and this board's CS is GPIO %d. Use soft "
               "chip selects: dtoverlay=spi0-0cs in config.txt, then reboot "
               "(exit %d).\n", daemon_hw_profile.cs, LORAHAM_EXIT_LOCK_ERROR);
        exit(LORAHAM_EXIT_LOCK_ERROR);
    }
    /* The Pi's SPI chip select; a USB radio has none (its CS is a CH341 line). */
    if (!daemon_hw_profile.usb_ch341) {
        if (daemon_hw_profile.kernel_cs)
            printf("[SPI] chip select: kernel CE%d (/dev/spidev0.%d)\n",
                   daemon_hw_profile.spi_channel, daemon_hw_profile.spi_channel);
        else
            printf("[SPI] chip select: GPIO %d (/dev/spidev0.0)\n", daemon_hw_profile.cs);
    }


    return is_daemon;
}

/* --- Boot high-power notice ---------------------------------------------- */
/*
 * Printed exactly once per process, after stdout is final (background mode
 * re-opens it) and before any client is served. Not in the driver: its boot
 * path re-runs on every MODE switch and would repeat the block. The full
 * contract is stated here because the log is where "the operator opted in"
 * is witnessed later; each later accepted SET POWER=20 adds one concise line
 * (sx127x_driver.cpp). On an SX1262 whose preset raised the ceiling
 * (meshstick-1262) the flag admits 21 up to it, and each accepted SET adds
 * its own line (sx1262_driver.cpp); on every other SX1262 the flag changes
 * nothing and says so.
 */
static void daemon_print_high_power_notice(void)
{
    if (!daemon_high_power_enabled())
        return;

    const char *tag = daemon_band()->tag;

    if (daemon_hw_profile.family != DAEMON_CHIP_FAMILY_SX127X) {
        int max = config_policy_sx1262_power_max();
        if (max > 20)
            printf("[%s] WARNING SX1262 POWER 21..%d permitted (--high-power); "
                   "this flag does not select power; regulatory limits apply, "
                   "operator responsible\n", tag, max);
        else
            printf("[%s] --high-power: not applicable on %s (0..20 dBm accepted "
                   "unchanged)\n", tag, daemon_chip_family_name(daemon_hw_profile.family));
        fflush(stdout);
        return;
    }

    printf("[%s] WARNING SX127x +20 dBm permission enabled (--high-power); "
           "this flag does not select power\n", tag);
    printf("[%s] WARNING at +20 dBm: transmit duty cycle <= 1 %%, antenna "
           "VSWR <= 3:1, chip VDD 2.4-3.7 V (SX1276/7/8 datasheet 5.4.3)\n", tag);
    printf("[%s] WARNING provide proper cooling for the chip; cooling does not "
           "relax these limits\n", tag);
    printf("[%s] WARNING no duty-cycle measurement or enforcement exists; the "
           "operator is responsible\n", tag);
    printf("[%s] WARNING outside-spec operation can damage hardware; warranty "
           "void if disregarded\n", tag);
    fflush(stdout);
}

/* --- Boot OCP notice ------------------------------------------------------ */
/* Printed once per process, next to the high-power notice and for the same
 * reason: the driver's init path re-runs on every MODE switch. */
static void daemon_print_ocp_notice(void)
{
    char line[160];

    if (!daemon_ocp_notice(daemon_hw_profile.family, daemon_high_power_enabled(),
                           line, sizeof(line)))
        return;

    printf("[%s] %s\n", daemon_band()->tag, line);
    fflush(stdout);
}

/* --- Boot TX mode application -------------------------------------------- */
static RadioTxMode_t daemon_boot_tx_mode_to_radio(DaemonTxModeBoot mode)
{
    return mode == DAEMON_TX_MODE_BOOT_DIRECT ? RADIO_TX_MODE_DIRECT
                                              : RADIO_TX_MODE_MANAGED;
}

// Startup-only: override the MANAGED default set by radio_controller_init with
// the CLI-resolved mode. Single-threaded; runs after daemon_io_init(). Only
// the selected band's controller is touched and logged.
static void daemon_apply_boot_tx_modes(void)
{
    RadioTxMode_t mode =
        daemon_boot_tx_mode_to_radio(daemon_tx_mode_boot_effective());

    radio_controller.tx_mode = mode;
    daemon_debug_ctx("STARTUP", "TX mode %s=%s",
                     daemon_band()->tag, radio_tx_mode_name(mode));
}

/* --- Boot CAD monitor application ---------------------------------------- */
// Startup-only: apply the CLI-resolved CAD monitor opt-in (default off). Lets
// legacy CONF clients get CAD=0/1 without issuing SET CADMONITOR. Runtime
// SET CADMONITOR can still override afterwards.
static void daemon_apply_boot_cad_monitor(void)
{
    bool mon = daemon_cad_monitor_boot_effective();
    float rssi = 0.0f;
    bool rssi_set = daemon_cad_rssi_boot_effective(&rssi);

    radio_controller.cad_monitor_active.store(mon);
    daemon_debug_ctx("STARTUP", "CAD monitor %s=%d",
                     daemon_band()->tag, mon ? 1 : 0);
    // CAD RSSI threshold override (unset keeps the default).
    if (rssi_set) {
        radio_controller.cad_rssi_threshold_dbm.store(rssi);
        daemon_debug_ctx("STARTUP", "CAD-RSSI %s=%.0f",
                         daemon_band()->tag, (double)rssi);
    }
}

/* --- Startup sequence ---------------------------------------------------- */
static void daemon_startup_sequence(int argc, char *argv[])
{
    daemon_lifecycle_ignore_sigpipe();
    daemon_debug_ctx("STARTUP", "SIGPIPE is ignored");
    bool is_daemon = daemon_parse_args(argc, argv);

    daemon_debug_ctx("STARTUP", "start mode: %s", is_daemon ? "daemon" : "foreground");
    daemon_debug_ctx("STARTUP", "radio selection: %s",
                     daemon_radio_selection_name(daemon_radio_selection));
    daemon_debug_ctx("STARTUP", "arguments parsed");

    // Enter background mode when requested.
    if (is_daemon) {
        /* Background mode closes every descriptor above 2, the RF log's too
         * (opened while the arguments were parsed, so that a bad path is told
         * in the terminal): close it here and open it again afterwards. */
        daemon_rflog_stop();
        daemon_lifecycle_enter_background(daemon_band_daemon_log_path());
        char rflog_err[512];
        if (!daemon_rflog_start(rflog_err, sizeof(rflog_err))) {
            fprintf(stderr, "%s\n", rflog_err);
            exit(EXIT_FAILURE);
        }
        daemon_debug_ctx("STARTUP", "daemon mode active");
    }

    /* After any redirection of stdout, and before the first line the operator
     * will read: background mode re-opens the fd, so installing earlier would
     * stamp into a stream that is about to be replaced. */
    daemon_stdout_stamp_install();

    daemon_print_startup_version();
    daemon_print_high_power_notice();
    daemon_print_ocp_notice();

    daemon_debug_ctx("STARTUP", "starting radio and socket init");
    daemon_io_init();
    daemon_apply_boot_tx_modes();
    daemon_apply_boot_cad_monitor();
    daemon_debug_ctx("STARTUP", "startup complete");
}

/* --- Main entry ---------------------------------------------------------- */
int main(int argc, char *argv[])
{
    /* Line-buffered stdout even when redirected to a file (nohup, systemd,
     * pipes): the RX/TX log lines must appear as they happen, not when a
     * full stdio buffer spills — operators tail these logs live. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    daemon_startup_sequence(argc, argv);
    daemon_run();

    return 0;
}

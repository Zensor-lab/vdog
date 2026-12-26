/*
 * vdog firmware — package 0.2 minimal qualified bootstrap, extended by
 * package 1.1 with the board-identity gate and version/board reporting.
 *
 * Purpose: prove the pinned ESP-IDF toolchain cross-builds for the Seeed
 * XIAO ESP32S3 Sense target, that the portable core module builds inside the
 * IDF component graph, and that the pinned camera driver links as a real
 * dependency. NO camera, SD, network or radio runtime is initialized here;
 * the microphone stays untouched. Device evidence (upload/boot/PSRAM
 * detection) is deferred to packages 1.2-1.4.
 *
 * Console visibility (macOS bench report, Item #57): the boot summary used to
 * be printed once inside the first ~100-300 ms of life, so a monitor opened
 * after RESET saw nothing at all. The lines are now captured once while the
 * boot values are computed, printed after a strictly bounded wait for a
 * USB-Serial/JTAG host, and reprinted (from the cache, with no recomputation)
 * when a host connects late or presses Enter. The Enter path consumes raw
 * bytes from the USB-Serial/JTAG driver RX ring through an explicitly
 * installed driver (nothing else in this image installs one: esp_stdio's
 * own install runs only through the console component, which vdog does not
 * use) and collapses CR / LF / CRLF — whole or split across polls — into
 * exactly one replay per keypress via vdog_console_rx.h.
 */
#include "sdkconfig.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_select.h" /* usb_serial_jtag_get_read_bytes_available */
#include "driver/usb_serial_jtag_vfs.h"

#include "vdog_console_rx.h"
#endif

#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"

/* Link-time qualification of the pinned espressif/esp32-camera component:
 * referencing a public symbol keeps the driver in the image without ever
 * calling it at runtime in this package. */
#include "esp_camera.h"

#include "vdog_core.h"
#include "vdog_board.h"
#include "vdog_board_idf.h"
#include "vdog_board_hw.h"
#include "vdog_mem.h"
#include "vdog_recovery.h"
#include "vdog_ota_confirm.h"
#include "vdog_recorder_idf.h"

/* Generated before compilation by firmware/scripts/gen_build_meta.py from
 * validated VDOG_SOURCE_SHA/VDOG_BUILD_ID inputs (gitignored; on the
 * environment CPPPATH and the IDF "main" component include path). */
#include "vdog_build_id.h"

static const char *TAG = "vdog";

/* Human-readable name for a board-gate code, for the boot log only: the
 * DECISION and the offending field name come from the portable validator
 * (core/vdog_board.c), never from here. */
static const char *vdog_board_error_name(int code)
{
    switch (code) {
    case VDOG_ERR_BOARD_MISSING_FIELD:
        return "field never configured";
    case VDOG_ERR_BOARD_UNSUPPORTED_TARGET:
        return "unsupported target/board";
    case VDOG_ERR_BOARD_FLASH:
        return "flash configuration";
    case VDOG_ERR_BOARD_PSRAM:
        return "PSRAM configuration";
    case VDOG_ERR_BOARD_PARTITIONS:
        return "partition table";
    case VDOG_ERR_INVALID_ARG:
        return "invalid argument";
    default:
        return "unknown error";
    }
}

typedef esp_err_t (*vdog_camera_deinit_fn_t)(void);
static volatile vdog_camera_deinit_fn_t vdog_camera_deinit_ref =
    esp_camera_deinit;

/* Same boot-log policy as vdog_board_error_name(): the DECISION and the
 * offending field come from the portable validator (core/vdog_mem.c), this
 * only words the code for the console. */
static const char *vdog_mem_error_name(int code)
{
    switch (code) {
    case VDOG_ERR_MEM_MISSING_FIELD:
        return "field never probed";
    case VDOG_ERR_MEM_FLASH:
        return "flash detection mismatch";
    case VDOG_ERR_MEM_PSRAM:
        return "PSRAM detection mismatch";
    case VDOG_ERR_MEM_SOURCE:
        return "evidence-source violation";
    case VDOG_ERR_INVALID_ARG:
        return "invalid argument";
    default:
        return "unknown error";
    }
}

#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
/* The four OTA operations the check-in adapter calls, resolved against the
 * pinned SDK here and nowhere else: the adapter (src/vdog_ota_confirm.h) is
 * header-only so the host suite in test/test_vdog_ota_confirm/ executes the
 * same lines against a recording fake (PR #10 round-2 P1). */
static const esp_partition_t *vdog_sdk_running_partition(void) {
    return esp_ota_get_running_partition();
}
static const esp_partition_t *vdog_sdk_boot_partition(void) {
    return esp_ota_get_boot_partition();
}
static esp_err_t vdog_sdk_state_partition(const esp_partition_t *partition,
                                          esp_ota_img_states_t *state) {
    return esp_ota_get_state_partition(partition, state);
}
static esp_err_t vdog_sdk_mark_app_valid(void) {
    return esp_ota_mark_app_valid_cancel_rollback();
}

static const vdog_ota_sdk_t VDOG_OTA_SDK = {
    vdog_sdk_running_partition, vdog_sdk_boot_partition,
    vdog_sdk_state_partition, vdog_sdk_mark_app_valid,
};
#endif /* CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE */

/* ------------------------------------------------------------------ *
 * Cached boot summary (macOS bench report, Item #57 — console visibility).
 *
 * The boot lines are RENDERED ONCE into this cache while the boot values are
 * computed, and every print after that replays the cache verbatim. Nothing is
 * recomputed on a reprint: the chip queries, the board/memory validators and
 * vdog_ota_confirm_boot() live exclusively in the compute pass below, so
 * replaying can never re-mark an OTA record or mutate any state. The text is
 * byte-for-byte what the original ESP_LOGx call produced (only the timestamp
 * differs), so the documented parsers — docs/release-installation.md §8 and
 * docs/hardware-identity.md §2 — match a reprinted line exactly.
 * ------------------------------------------------------------------ */
#define VDOG_BOOT_LINE_MAX 320u /* longest line today: the mem: report */
#define VDOG_BOOT_LINES_MAX 12u /* the 7 summary lines, the memory warning, and
                                 * headroom so a future boot line is never
                                 * silently dropped by a full cache */

typedef enum {
    VDOG_BOOT_INFO,
    VDOG_BOOT_WARN,
    VDOG_BOOT_ERR
} vdog_boot_level_t;

typedef struct {
    char text[VDOG_BOOT_LINE_MAX];
    vdog_boot_level_t level;
} vdog_boot_line_t;

static vdog_boot_line_t s_boot_lines[VDOG_BOOT_LINES_MAX];
static unsigned s_boot_line_count;

/* Renders one boot line into the cache. The printf attribute keeps every call
 * site format-checked, exactly as ESP_LOGx checks its own. */
__attribute__((format(printf, 2, 3)))
static void vdog_boot_line_add(vdog_boot_level_t level, const char *fmt, ...);

static void vdog_boot_line_add(vdog_boot_level_t level, const char *fmt, ...)
{
    if (s_boot_line_count >= VDOG_BOOT_LINES_MAX) {
        return; /* bounded: an overflow is dropped, never an overrun */
    }
    vdog_boot_line_t *line = &s_boot_lines[s_boot_line_count];
    va_list ap;
    va_start(ap, fmt);
    const int written = vsnprintf(line->text, sizeof(line->text), fmt, ap);
    va_end(ap);
    if (written < 0) {
        return; /* nothing half-rendered is ever queued */
    }
    line->level = level;
    s_boot_line_count++;
}

/* Pure print: reads the cache, writes the console, flushes. It queries no
 * chip, calls no SDK decision and mutates no state, so it is safe to call as
 * often as the console asks. */
static void vdog_boot_report_print(void)
{
    for (unsigned i = 0u; i < s_boot_line_count; ++i) {
        const vdog_boot_line_t *line = &s_boot_lines[i];
        switch (line->level) {
        case VDOG_BOOT_WARN:
            ESP_LOGW(TAG, "%s", line->text);
            break;
        case VDOG_BOOT_ERR:
            ESP_LOGE(TAG, "%s", line->text);
            break;
        case VDOG_BOOT_INFO:
        default:
            ESP_LOGI(TAG, "%s", line->text);
            break;
        }
    }
    fflush(stdout);
}

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
/* Bounded startup wait for a USB-Serial/JTAG host, in milliseconds. It is a
 * courtesy to whoever is opening a terminal, never a gate: a battery-powered
 * or headless boot reaches vdog_boot_report_print() after at most
 * VDOG_USB_SETTLE_MS + VDOG_USB_WAIT_MS. */
#define VDOG_USB_SETTLE_MS 30u
#define VDOG_USB_WAIT_MS 2500u
#define VDOG_USB_POLL_MS 50u
#define VDOG_CONSOLE_POLL_MS 100u
#define VDOG_CONSOLE_POLL_IDLE_MS 500u
/* VDOG_CONSOLE_DRAIN_MAX / VDOG_CONSOLE_FLUSH_CAP live in
 * vdog_console_rx.h with the budget state machine that enforces them. */

/* Returns the connection sample as last observed before returning, so the
 * service loop can start from it and still notice a host that arrives while
 * the lines are being printed (P2: never resample fresh here after the
 * print, or that edge is lost). usb_serial_jtag_is_connected() tracks USB
 * bus ACTIVITY — SOF packets from an enumerated host — not whether a
 * terminal program has the port open; the monitor starts optimistic and is
 * corrected by the SOF tick hook
 * (esp_driver_usb_serial_jtag/src/usb_serial_jtag_connection_monitor.c),
 * which is why sampling begins only after the settle window. Every poll
 * yields with vTaskDelay, so the Idle tasks and the Task WDT are never
 * starved, and the loop is bounded by construction. */
static bool vdog_usb_host_wait(void)
{
    vTaskDelay(pdMS_TO_TICKS(VDOG_USB_SETTLE_MS));
    for (unsigned waited = 0u; waited < VDOG_USB_WAIT_MS;
         waited += VDOG_USB_POLL_MS) {
        if (usb_serial_jtag_is_connected()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(VDOG_USB_POLL_MS));
    }
    return usb_serial_jtag_is_connected();
}

/* The Enter path owns its driver install. In pinned ESP-IDF 6.1.0 the
 * console VFS reads the hardware RX FIFO directly until the driver is
 * installed, and its O_NONBLOCK read() then reports EWOULDBLOCK even with
 * Enter queued, because the availability check counts only the driver's RX
 * ring (usb_serial_jtag_vfs.c: usb_serial_jtag_read ->
 * usb_serial_jtag_get_read_bytes_available -> is_driver_installed gate).
 * Nothing else in this image installs the driver: esp_stdio's own
 * usb_serial_jtag_vfs_dev_port_init() is reached only through the console
 * component (esp_console_common.c), which vdog does not use — verified by
 * the release ELF, which before this change did not link
 * usb_serial_jtag_driver_install at all. Without the driver,
 * usb_serial_jtag_read_bytes() would dereference the absent driver object,
 * so it is never called unless this returns true. On install failure the
 * attach-edge reprint still works and Enter is simply unavailable. */
static bool vdog_console_rx_start(void)
{
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg =
            USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        const esp_err_t err = usb_serial_jtag_driver_install(&cfg);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            return false;
        }
    }
    /* Keep the console VFS on the same RX ring the ISR now fills, so a
     * future stdin read() can never silently starve on the no-driver FIFO
     * backend. TX keeps flowing through stdout/ESP_LOGx on the driver-backed
     * VFS path exactly as the console examples do. */
    usb_serial_jtag_vfs_use_driver();
    return true;
}

/* One bounded sink-drain chunk: up to max_bytes taken from the RX ring with
 * ZERO-timeout reads and discarded — never fed to the delimiter parser,
 * never replaying. Callers pass vdog_console_rx_flush_request() so a chunk
 * can never read beyond the remaining stale budget. Returns the bytes
 * consumed; a count below max_bytes proves the ring empty at this instant.
 * Only ever called once the driver is installed (rx_ok). */
static size_t vdog_console_sink_chunk(size_t max_bytes)
{
    uint8_t sink = 0u;
    size_t got = 0u;
    while (got < max_bytes &&
           usb_serial_jtag_read_bytes(&sink, 1u, 0u) == 1) {
        ++got;
    }
    return got;
}

/* Console service loop: keeps the cached summary reachable. Reprints once
 * when USB bus activity shows a host attaching after the initial print, and
 * once per drained burst that contains at least one Enter keypress — CR, LF
 * or CRLF, whole or split across drains, collapsed by vdog_console_rx.h so
 * one Enter is exactly one replay. Bounded by construction, with the
 * connection step from vdog_console_rx_step(): while CONNECTED the first
 * byte of a drain waits at most POLL_MS inside the FreeRTOS ring (a
 * blocking, tick-based yield), the rest are taken without waiting and
 * capped at VDOG_CONSOLE_DRAIN_MAX bytes per iteration, and ANY iteration
 * that consumed bytes yields one tick unconditionally before the next drain
 * (vdog_console_rx_yield_after) — consecutive short batches, each below the
 * cap, can never keep the loop fed without a blocked read, and a continuous
 * input stream can never defer the Idle tasks or the Task WDT. While
 * DISCONNECTED nothing is ever parsed or replayed: the stale sink budget
 * is armed EXACTLY ONCE at the connected->disconnected edge from the
 * driver's sampled queued-byte count and carried across later !connected
 * polls (never resampled, so bytes a reconnecting host queues before the
 * SOF flag flips cannot inflate it); it is spent in bounded chunks with a
 * tick yield per chunk, a short read proves the ring empty and closes the
 * budget on the spot, and only a closed budget permits the idle poll.
 * Across reconnect the unspent (exact) budget is finished before any
 * parse — total discarded can never exceed VDOG_CONSOLE_FLUSH_CAP, and
 * fresh LIVE bytes are never sunk. Never returns. */
static void vdog_console_service_loop(bool attached_at_boot)
{
    const bool rx_ok = vdog_console_rx_start();
    vdog_console_rx_t rx = {.pending_cr = false, .stale_budget = 0u};
    /* Start from the pre-print sample, not a fresh one: an attach during
     * the initial print must still produce the late-attach reprint. */
    bool was_connected = attached_at_boot;

    for (;;) {
        const bool connected = usb_serial_jtag_is_connected();
        if (connected && !was_connected) {
            /* Attach edge: reset the delimiter session and replay once for
             * the newly attached host. It does NOT touch the sink budget —
             * the budget carried over from the edge sample is the EXACT
             * remaining stale count, and a budget of 0 (ring proven empty)
             * preserves every fresh Enter byte (rounds 6-7). */
            vdog_console_rx_session_reset(&rx);
            vdog_boot_report_print();
        } else if (!connected && was_connected) {
            /* The ONLY arming edge (round 8): sample the driver's queued
             * count EXACTLY ONCE here. Subsequent !connected polls must
             * NOT resample — the RX ISR already accepts a reconnecting
             * host's bytes BEFORE the SOF tick flips is_connected(), so a
             * later sample would expand the budget with those LIVE bytes
             * and sink them. Never call the driver unless rx_ok. */
            if (rx_ok) {
                vdog_console_rx_on_disconnect(
                    &rx, usb_serial_jtag_get_read_bytes_available());
            }
        }
        was_connected = connected;

        if (vdog_console_rx_step(connected) == VDOG_CONSOLE_STEP_DISCARD) {
            /* Disconnected: carry the budget armed at the edge (above),
             * never resample it (round 8). A read that returns fewer bytes
             * than requested (0 included) proves the ring empty and closes
             * the budget on the spot, so we can never run past the old
             * backlog; a full chunk yields one tick and continues
             * immediately (re-sampling the connection) instead of sleeping
             * — a reconnect during a 500 ms sleep must not hand the
             * remainder to the parser. With the budget closed (ring proven
             * empty, e.g. the edge sample saw 0) keep the delimiter session
             * reset and take the idle poll; bytes a reconnecting host
             * queues before is_connected() flips stay untouched for the
             * new session's parser. */
            if (vdog_console_rx_flush_pending(&rx)) {
                const size_t to_read = vdog_console_rx_flush_request(&rx);
                const size_t got = rx_ok ? vdog_console_sink_chunk(to_read)
                                          : 0u;
                vdog_console_rx_flush_account(&rx, to_read, got);
                if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
                    vTaskDelay(1u);
                    continue; /* budget may remain: keep discarding now */
                }
                /* got == 0 < to_read closed the budget on the spot */
            } else {
                vdog_console_rx_session_reset(&rx); /* proven-empty idle path */
            }
            vTaskDelay(pdMS_TO_TICKS(VDOG_CONSOLE_POLL_IDLE_MS));
            continue;
        }

        if (vdog_console_rx_flush_pending(&rx)) {
            /* Reconnect with an outstanding flush (budget armed but not
             * exhausted, e.g. the host returned during a discard tick
             * yield): finish discarding before PARSE. Each chunk reads at
             * most vdog_console_rx_flush_request() — never more than the
             * remaining budget — so the total discarded can never exceed
             * VDOG_CONSOLE_FLUSH_CAP (256 bytes) even with partial chunks
             * (round 6 P3), and a short read closes the budget immediately
             * so fresh input arriving during a tick yield is parsed, never
             * sunk. One tick yield per chunk keeps the Idle/Task WDT fed. */
            while (vdog_console_rx_flush_pending(&rx)) {
                const size_t to_read = vdog_console_rx_flush_request(&rx);
                const size_t got = rx_ok ? vdog_console_sink_chunk(to_read)
                                          : 0u;
                vdog_console_rx_flush_account(&rx, to_read, got);
                if (got == 0u) {
                    break; /* ring empty; the account closed the budget */
                }
                vTaskDelay(1u); /* one tick yield per bounded chunk */
            }
            vdog_console_rx_session_reset(&rx); /* session starts clean */
        }

        if (!rx_ok) {
            vTaskDelay(pdMS_TO_TICKS(VDOG_CONSOLE_POLL_IDLE_MS));
            continue;
        }

        uint8_t batch[VDOG_CONSOLE_DRAIN_MAX];
        size_t got = 0u;
        if (usb_serial_jtag_read_bytes(&batch[0], 1u,
                                       pdMS_TO_TICKS(VDOG_CONSOLE_POLL_MS)) ==
            1) {
            got = 1u;
            while (got < VDOG_CONSOLE_DRAIN_MAX &&
                   usb_serial_jtag_read_bytes(&batch[got], 1u, 0u) == 1) {
                ++got;
            }
        }

        size_t enters = 0u;
        (void)vdog_console_rx_drain(&rx, batch, got, VDOG_CONSOLE_DRAIN_MAX,
                                    &enters);
        if (enters > 0u) {
            vdog_boot_report_print(); /* pure and idempotent */
        }
        if (vdog_console_rx_yield_after(got) == VDOG_CONSOLE_YIELD_TICK) {
            vTaskDelay(1u); /* consumed bytes: yield before the next drain */
        }
    }
}
#endif /* CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED */

void app_main(void)
{
    char version[64];

    if (vdog_format_version(version, sizeof(version)) == VDOG_OK) {
        vdog_boot_line_add(VDOG_BOOT_INFO,
                           "vdog firmware %s (0.2 proto build)", version);
    } else {
        vdog_boot_line_add(VDOG_BOOT_ERR, "version formatting failed");
    }

    /* Stage 0.9 packet A: build identity alongside the version, so console
     * evidence ties a booting image to its source SHA and CI build ID. */
    vdog_boot_line_add(VDOG_BOOT_INFO,
                       "build identity: build_id=%s source_sha=%s",
                       VDOG_BUILD_ID_STR, VDOG_SOURCE_SHA_SHORT);

    /* Stage 1.1: board identity gate. The profile comes from THIS image's own
     * configuration (components/vdog_board) and the portable validator in
     * core/vdog_board.c decides whether it is the supported prototype
     * configuration; an unset key is reported as "field never configured"
     * instead of being silently defaulted. Console evidence only — no device
     * was connected for this package, and this still initializes NO
     * peripheral, pin, card, camera or microphone. */
    bool board_ok = false;
    {
        vdog_board_profile_t board = vdog_board_profile_from_sdkconfig();
        char board_report[128];
        const int board_rc = vdog_board_report(&board, board_report,
                                               sizeof(board_report));

        board_ok = (board_rc == VDOG_OK);
        if (board_rc == VDOG_OK) {
            vdog_boot_line_add(VDOG_BOOT_INFO, "board: %s", board_report);
        } else {
            const char *field = vdog_board_error_field();
            vdog_boot_line_add(VDOG_BOOT_ERR,
                               "board config rejected: %s (field %s)",
                               vdog_board_error_name(board_rc),
                               (field != NULL) ? field : "unspecified");
        }
    }

    /* Stage 1.2: memory baseline + sanitized identity (plan A3). Read-only
     * chip queries only — the CONFIGURED fields come from this image's own
     * build configuration, the MEASURED fields from the chip; each renders
     * with its evidence tag (core/vdog_mem.h, finding 2). The identity line
     * is structurally sanitized (MAC tail only, no eFuse raw values) and
     * still initializes NO peripheral, pin, card, camera or microphone. */
    bool memory_ok = false;
    {
        vdog_mem_detected_t mem = vdog_mem_detected_from_sdkconfig();
        char mem_line[256];
        const int read_rc = vdog_mem_read_detected(&mem);
        const int check_rc = vdog_mem_check_baseline(&mem);

        memory_ok = (check_rc == VDOG_OK);
        if (read_rc != VDOG_OK) {
            /* Honest wording for the two different failures (round-2
             * review): a cross-check DISAGREEMENT is not a query failure.
             * Either way check_baseline below rejects — the sticky
             * flash_cross_fail state rules out success-form lines. */
            if (mem.flash_cross_fail != 0u) {
                vdog_boot_line_add(VDOG_BOOT_WARN,
                                   "memory flash cross-check: image-header"
                                   " capacity disagrees with physical capacity"
                              " (rejected below, field flash_size_bytes)");
            } else {
                vdog_boot_line_add(VDOG_BOOT_WARN,
                              "memory read incomplete: a chip query failed,"
                              " the affected fields stay unset (never"
                              " guessed)");
            }
        }
        if (check_rc == VDOG_OK) {
            if (vdog_mem_format_detected(&mem, mem_line, sizeof(mem_line)) ==
                VDOG_OK) {
                vdog_boot_line_add(VDOG_BOOT_INFO, "mem: %s", mem_line);
            } else {
                vdog_boot_line_add(VDOG_BOOT_ERR,
                                   "memory line formatting failed");
            }
        } else {
            const char *field = vdog_mem_error_field();
            vdog_boot_line_add(VDOG_BOOT_ERR,
                               "memory check rejected: %s (field %s)",
                               vdog_mem_error_name(check_rc),
                               (field != NULL) ? field : "unspecified");
        }

        /* Sanitized identity: chip model/revision + MAC tail only. The
         * board tag stays empty (no unit identity is claimed until the owner
         * records it in docs/hardware-identity.md, Part B), and the compact
         * mem summary renders only when the baseline check just passed. */
        vdog_identity_t id;
        char id_line[192];
        vdog_identity_init(&id);
        vdog_identity_read_esp(&id);
        if (check_rc == VDOG_OK) {
            id.mem = mem;
            id.mem_valid = 1u;
        }
        if (vdog_identity_format(&id, id_line, sizeof(id_line)) == VDOG_OK) {
            vdog_boot_line_add(VDOG_BOOT_INFO, "identity: %s", id_line);
        } else {
            vdog_boot_line_add(VDOG_BOOT_ERR, "identity formatting failed");
        }
    }

    /* Compile/link proof only: never invoked at runtime in 0.2. */
    vdog_boot_line_add(VDOG_BOOT_INFO, "esp32-camera linked: %s",
                       (vdog_camera_deinit_ref != NULL) ? "yes" : "no");

#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    /* Item #17 P1-4 (PR B round-1 hardened): the rollback check-in is a
     * CLAIM about the image that actually booted, so it is gated on the
     * combined verdicts collected above AND on slot identity: the SDK call
     * marks whichever otadata record is globally active, so a healthy
     * fallback boot (selected slot failed to load, previous slot running)
     * must not certify the failed slot. Confirm only when the running
     * partition is the selected one and its own record is pending-verify.
     * Pure rule: core/vdog_recovery.c, host-tested. Still initializes no
     * peripheral, pin, card, camera or microphone. */
    {
        /* Plumbing lives in src/vdog_ota_confirm.h so the host suite drives
         * the very lines the target runs; the decision remains the pure
         * rule, and the state lookup is asked for the RUNNING partition —
         * the pinned SDK rejects a NULL argument (round-2 P1). */
        const vdog_ota_boot_verdict_t ota =
            vdog_ota_confirm_boot(&VDOG_OTA_SDK, board_ok, memory_ok);

        if (ota.confirm_attempted && ota.confirmed) {
            vdog_boot_line_add(VDOG_BOOT_INFO,
                               "ota=confirmed (board+memory health gate"
                               " passed)");
        } else if (ota.confirm_attempted) {
            vdog_boot_line_add(VDOG_BOOT_ERR, "OTA confirmation failed: %s",
                               esp_err_to_name(ota.mark_err));
        } else {
            vdog_boot_line_add(VDOG_BOOT_ERR,
                               "ota=not-confirmed (board_ok=%s memory_ok=%s "
                               "running_is_selected=%s pending_verify=%s) — "
                               "rollback NOT cancelled, pending record left "
                               "as-is",
                               board_ok ? "yes" : "no",
                               memory_ok ? "yes" : "no",
                               ota.gate.running_is_selected ? "yes" : "no",
                               ota.gate.running_pending_verify ? "yes" : "no");
        }
    }
#else
    (void)board_ok;
    (void)memory_ok;
#endif

    /* Stage 1.12: recorder tasks start here, after OTA settles and
     * before the bounded USB-host wait, outside the console #if. */
    (void)vdog_recorder_idf_start();

    /* Everything above is a CLAIM about this boot and it is now settled: the
     * OTA check-in has already run (it never waits for a host), so what
     * follows can only ever affect WHEN the lines reach the console.
     *
     * Bounded wait first: with the USB-Serial/JTAG console the device is
     * there from the ROM onward, but a terminal opened after RESET would
     * still have missed a summary printed in the first few hundred
     * milliseconds. The wait is capped, so a battery or headless boot prints
     * the same lines anyway and nothing here depends on a host appearing. */
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    /* The wait returns its last connection sample BEFORE the print, and
     * that exact sample seeds the service loop: if the host appears while
     * the lines are being written, the loop's first edge check reprints
     * them (a fresh post-print sample would read "connected" and hide the
     * edge). */
    const bool attached_at_boot = vdog_usb_host_wait();
#endif
    vdog_boot_report_print();

    /* Then keep the summary reachable: a host that attaches late, or anyone
     * who presses Enter, gets the identical cached lines again without a
     * reset and without any recomputation. Never returns. */
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
    vdog_console_service_loop(attached_at_boot);
#endif
}

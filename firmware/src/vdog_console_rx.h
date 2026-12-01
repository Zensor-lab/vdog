/*
 * Portable Enter-delimiter state machine for the cached boot-summary console
 * reprint (firmware/src/main.c, macOS bench report Item #57). Header-only,
 * allocation-free and SDK-free — the same host-testable seam style as
 * src/vdog_ota_confirm.h — so test/test_vdog_console_rx drives the EXACT
 * lines the target runs.
 *
 * Why a state machine and not a per-byte "is this CR or LF" test: pySerial's
 * miniterm sends CR LF for Enter by default, and the bytes arrive out of the
 * USB-Serial/JTAG RX ring in host-timing-sized pieces, so one physical
 * keypress can reach the service loop as CR, as LF, as CR LF inside one
 * drain, or split across two drains. Each Enter must trigger exactly one
 * reprint. The pending_cr flag records a CR that was the LAST consumed byte
 * (of a drain or a poll), so the LF completing its CRLF is swallowed even
 * when the pair is split across drains, while two CRs in a row stay two
 * independent Enters.
 */
#ifndef VDOG_CONSOLE_RX_H
#define VDOG_CONSOLE_RX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* True while the most recently consumed byte was CR: a following LF is
     * the tail of that same CRLF keypress, not a second Enter. Lives across
     * drains; only consuming another byte (the LF itself included) clears
     * it. */
    bool pending_cr;
} vdog_console_rx_t;

/* One Enter keypress closed by this byte (a CR, or an LF not completing a
 * CR). */
#define VDOG_CONSOLE_RX_DELIM 1u

/* Consume one raw byte; returns VDOG_CONSOLE_RX_DELIM when that byte closes
 * an Enter keypress, 0 otherwise. Any other byte carries no reprint meaning
 * and only resets the CR hold-back. */
static inline unsigned vdog_console_rx_byte(vdog_console_rx_t *rx, uint8_t byte)
{
    if (rx->pending_cr) {
        rx->pending_cr = false;
        if (byte == '\n') {
            return 0u; /* tail of a CR LF pair already counted by its CR */
        }
    }
    if (byte == '\r') {
        rx->pending_cr = true;
        return VDOG_CONSOLE_RX_DELIM;
    }
    if (byte == '\n') {
        return VDOG_CONSOLE_RX_DELIM;
    }
    return 0u;
}

/* Consume at most max_bytes of buf[] (never more than len, never more than
 * max_bytes), counting Enter keypresses. Returns the bytes consumed; when
 * delims is not NULL it receives the event count. The caller bounds its
 * per-yield work by passing a small max_bytes, and because the pending-CR
 * state lives in *rx across calls, capping a drain can neither split one
 * CRLF into two Enters nor lose a CRLF half that straddles the cap. */
static inline size_t vdog_console_rx_drain(vdog_console_rx_t *rx,
                                           const uint8_t *buf, size_t len,
                                           size_t max_bytes, size_t *delims)
{
    const size_t n = (len < max_bytes) ? len : max_bytes;
    size_t events = 0u;
    for (size_t i = 0u; i < n; ++i) {
        events += vdog_console_rx_byte(rx, buf[i]);
    }
    if (delims != NULL) {
        *delims = events;
    }
    return n;
}

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CONSOLE_RX_H */

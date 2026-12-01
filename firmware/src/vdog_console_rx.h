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
    /* Bytes the stale-byte sink may STILL discard (round 6 exact-budget
     * state machine). The driver RX ring survives SOF transitions, so
     * pre-disconnect bytes must never reach the new session's parser — but
     * fresh LIVE input must never be discarded either. Armed to
     * VDOG_CONSOLE_FLUSH_CAP only on the connected->disconnected edge; any
     * read that returns fewer bytes than requested proves the ring empty
     * and zeroes it immediately, so a flush can never run past the old
     * backlog into input that arrives later. 0 means clean / ring proven
     * empty: an attach then preserves every fresh byte. */
    size_t stale_budget;
} vdog_console_rx_t;

/* Hard caps: bytes per sink chunk / per parse drain, and the total the
 * stale sink may ever discard for one disconnect (the driver's default RX
 * ring capacity, USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT). */
#define VDOG_CONSOLE_DRAIN_MAX 32u
#define VDOG_CONSOLE_FLUSH_CAP 256u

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

/* Clear the half-received delimiter. Called by the service loop whenever it
 * observes a disconnect: a lone CR from the PREVIOUS USB session must not
 * swallow the first lone LF of the NEXT one (that LF is a fresh Enter).
 * Within one connected session the hold-back stays intact, so a CRLF split
 * across polls is still exactly one Enter. */
static inline void vdog_console_rx_session_reset(vdog_console_rx_t *rx)
{
    rx->pending_cr = false;
}

/* Service-loop step decision (PR #14 round 3, P2): after a drain that
 * consumed ANY bytes the loop must unconditionally yield one tick before
 * draining again — consecutive SHORT batches (each below the drain cap) can
 * otherwise be fed by an always-ready RX ring with zero blocked reads,
 * starving the Idle tasks and the Task WDT. A zero-byte iteration needs no
 * extra yield: the next iteration's first read waits on the ring with a
 * timeout, and that blocked read IS the yield. */
typedef enum {
    VDOG_CONSOLE_YIELD_NONE = 0, /* consumed nothing: timed read yields */
    VDOG_CONSOLE_YIELD_TICK = 1  /* consumed bytes: vTaskDelay(1) first */
} vdog_console_yield_t;

static inline vdog_console_yield_t vdog_console_rx_yield_after(size_t got)
{
    return (got > 0u) ? VDOG_CONSOLE_YIELD_TICK : VDOG_CONSOLE_YIELD_NONE;
}

/* Service-loop step decision on the connection sample (PR #14 round 4, P2).
 * ESP-IDF's SOF connection monitor does NOT drain the driver RX ring on
 * disconnect, so bytes typed before the disconnect (e.g. a lone CR) stay
 * queued there. Feeding them into the delimiter parser would re-arm
 * pending_cr after vdog_console_rx_session_reset() — swallowing the next
 * session's first lone LF — and a stale Enter could even fire a replay long
 * after it was typed. So while disconnected the ring must be drained into a
 * SINK, never into the parser: close the delimiter session, discard stale
 * bytes bounded by the caller's drain cap (yield_after applies to discards
 * too), and never replay. While connected, bytes are parsed normally and
 * split-CRLF hold-back stays valid within the session. */
typedef enum {
    VDOG_CONSOLE_STEP_DISCARD = 0, /* disconnected: reset + sink, no parse */
    VDOG_CONSOLE_STEP_PARSE = 1    /* connected: feed parser, replay on Enter */
} vdog_console_step_t;

static inline vdog_console_step_t vdog_console_rx_step(bool connected)
{
    return connected ? VDOG_CONSOLE_STEP_PARSE : VDOG_CONSOLE_STEP_DISCARD;
}

/* Stale-budget state machine (PR #14 rounds 5-8, P2/P3). The driver's
 * default RX ring is 256 bytes and is NOT cleared across SOF transitions,
 * so pre-disconnect bytes (a lone CR included) can still sit in it when the
 * host returns — parsing them would replay a stale Enter and swallow the
 * new session's first lone LF. The budget makes the sink's reach EXACT:
 * armed ONCE at the connected->disconnected edge from the driver's own
 * queued-byte count (usb_serial_jtag_get_read_bytes_available(), clamped
 * to VDOG_CONSOLE_FLUSH_CAP), it equals the stale bytes really in the ring
 * then — NEVER a fixed 256 (round 7) and never resampled on later
 * !connected polls (round 8: the RX ISR accepts the reconnecting host's
 * bytes before the SOF flag flips, so resampling would fold live bytes
 * into the budget). Every sink read is capped by what the budget still
 * allows (so the total discarded can never exceed the cap, even with
 * partial chunks), and any read that returns fewer bytes than requested
 * proves the ring empty and closes the budget on the spot — bytes arriving
 * afterwards are LIVE session input and must be parsed, never discarded.
 * The attach edge does NOT arm: the budget carried over from the edge
 * sample is the exact remaining stale count, and a budget of 0 preserves
 * every fresh Enter byte. */

/* The ONLY arming edge — the connected->disconnected transition: record
 * the EXACT number of bytes the driver reports queued at that instant
 * (clamped to the ring capacity). Never called on subsequent !connected
 * polls (round 8): the RX ISR already accepts a reconnecting host's bytes
 * before the SOF tick flips is_connected(), so resampling would EXPAND
 * the budget with those live bytes and sink them. Never called when the
 * driver is not installed; 0 at the edge means ring proven empty. */
static inline void vdog_console_rx_on_disconnect(vdog_console_rx_t *rx,
                                                 size_t queued_bytes)
{
    rx->stale_budget = (queued_bytes < VDOG_CONSOLE_FLUSH_CAP)
                           ? queued_bytes
                           : VDOG_CONSOLE_FLUSH_CAP;
    rx->pending_cr = false;
}

/* Bytes the next sink chunk may read AT MOST: capped by the remaining
 * budget so a partial chunk plus refill can never overshoot the cap. */
static inline size_t vdog_console_rx_flush_request(const vdog_console_rx_t *rx)
{
    return (rx->stale_budget < VDOG_CONSOLE_DRAIN_MAX) ? rx->stale_budget
                                                        : VDOG_CONSOLE_DRAIN_MAX;
}

/* Record one sink chunk result against the budget. got < to_read (0
 * included) means the ring held fewer bytes than asked: it is EMPTY now,
 * so the budget closes immediately and the delimiter session resets — a
 * further chunk (e.g. after the tick yield) could only eat fresh input. */
static inline void vdog_console_rx_flush_account(vdog_console_rx_t *rx,
                                                 size_t to_read, size_t got)
{
    rx->stale_budget = (got < rx->stale_budget) ? (rx->stale_budget - got) : 0u;
    if (got < to_read) {
        rx->stale_budget = 0u;
        rx->pending_cr = false;
    }
}

/* True while the sink still has budget to spend, i.e. a flush must finish
 * (bounded chunks, tick yield per chunk) before the parser may run. */
static inline bool vdog_console_rx_flush_pending(const vdog_console_rx_t *rx)
{
    return rx->stale_budget > 0u;
}

#ifdef __cplusplus
}
#endif

#endif /* VDOG_CONSOLE_RX_H */

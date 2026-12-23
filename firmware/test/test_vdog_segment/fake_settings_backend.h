/*
 * fake_settings_backend - the portable durable key-value double for the
 * Stage 1.9 settings suite (plan docs/plans/1.9-assignment.md §5.8).
 * Host-only: the whole body compiles out under ESP_PLATFORM. It models
 * PER-OP IMMEDIATE durability exactly like the pinned hardware: every
 * accepted store/erase mutates the durable keyring AT THE CALL, and
 * commit() is the pinned no-op witness (counts one op, persists
 * nothing; fake_sb_commit_rc scripts a refusal anyway so the vtable
 * face stays tested). The double never sees the clock, the card, or
 * any platform store. Used ONLY by test_vdog_settings.c.
 */
#ifndef FAKE_SETTINGS_BACKEND_H
#define FAKE_SETTINGS_BACKEND_H

#ifndef ESP_PLATFORM

#include <stdint.h>

#include "vdog_settings.h"

#define FAKE_SB_KEYS 3u /* act, stg, ck, in VDOG_SETTINGS_KEY_* order */

/* Install the vtable over this file's in-RAM keyring (ctx is internal).
 * Resets the keyring, scripts, counters and crash latch to EMPTY. */
void fake_sb_init(vdog_settings_backend_t *bk);

/* Script key idx to answer code ONCE at its next store (a negative
 * vdog code, e.g. VDOG_ERR_SETTINGS_FULL / _BACKEND); 0 clears. */
void fake_sb_fail_store(int idx, int code);
/* Script key idx to answer code ONCE at its next erase; 0 clears. */
void fake_sb_fail_erase(int idx, int code);
/* Script key idx to answer code ONCE at its next load: a TRANSPORT
 * refusal, never an absent answer (T-J10: absent is OK + found = 0). */
void fake_sb_fail_load(int idx, int code);
/* Script the next commit() to answer code ONCE; 0 clears. */
void fake_sb_commit_rc(int code);
/* Arm the Nth (1-based) following commit() to refuse ONCE with -163
 * (crash-at-act-N poses for the S family); 0 disarms. */
void fake_sb_commit_fail_at(long n);
/* Store arbitrary bytes under key idx WITHOUT counting as an act or
 * touching scripts: poison hooks for torn/CRC-mismatched records. */
int fake_sb_poison(int idx, const char *text);

/* durable-full mode: every store answers VDOG_ERR_SETTINGS_FULL until
 * switched back off. */
void fake_sb_full(int on);

/* Freeze the keyring exactly as it stood after N accepted store/erase
 * acts (later acts refuse VDOG_ERR_SETTINGS_BACKEND and mutate
 * nothing): the "crash immediately after THIS act" pose. n < 0 clears
 * the latch. */
void fake_sb_crash_after(long n);

/* [R2-F11a] Same freeze pose, but counting ALL NINE acts (store,
 * erase AND commit in protocol order 1..9; refused acts uncounted):
 * fake_sb_crash_after9(k) accepts acts 1..k and refuses 9-k+1..9,
 * mutating nothing. k < 0 clears; k = 0 refuses everything. */
void fake_sb_crash_after9(long n);

/* Per-(op, key) call census (op 0=load 1=store 2=erase 3=commit), for
 * the zero-write pins; key idx 0..2, key idx 3 counts all keys. */
long fake_sb_ops(int op, int key_idx);
void fake_sb_ops_reset(void);

/* Durable triple snapshot for reboot assertions: each out is a caller
 * buffer >= VDOG_SETTINGS_TEXT_MAX + 1 bytes; *out_found reports
 * presence ("" + 0 when absent). */
void fake_sb_state_snapshot(char *act_out, uint8_t *act_found, char *stg_out,
                            uint8_t *stg_found, char *ck_out,
                            uint8_t *ck_found);

#endif /* ESP_PLATFORM */
#endif /* FAKE_SETTINGS_BACKEND_H */

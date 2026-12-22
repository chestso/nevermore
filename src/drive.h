/* drive.h - the async-drive contract and its blocking pump
 *
 * Every asynchronous operation in nevermore — a transport connection, a
 * chat stream, a catalog fetch, a tool call, an agent turn — answers the
 * same three questions:
 *
 *   step()    make progress now; never block. Pending means "step again
 *             when the wait target is ready or wait_ms is due".
 *   fill()    the wait set for the pending state: NmSource entries
 *             (handle + interest + kind), the same shape the event loop
 *             waits on (nacre's fill_io_sources) and the blocking
 *             drivers wait on (nm_source_wait_any).
 *   wait_ms() ms until a step is due with NO source ready:
 *               -1 = purely readiness-driven (the source is the only
 *                    wake; an operation with no source cannot use this —
 *                    with no deadline either it is due now),
 *                0 = due now: the next step makes progress or ends the
 *                    operation,
 *               >0 = a deadline (or a poll cadence) to wake at.
 *
 * The event loop waits on fill() and ticks at wait_ms() (the app's
 * timer table). Synchronous contexts — the one-shot CLI, a worker body,
 * a test — drive the SAME seam through nm_drive_run() below: one
 * implementation, two drives. No async operation grows its own wait
 * loop or a slice constant of its own.
 *
 * The pump's implementation lives in transport.c, beside
 * nm_source_wait_any — the readiness wait it drives.
 */

#ifndef NM_DRIVE_H
#define NM_DRIVE_H

#include <stddef.h>

#include "transport.h" /* NmSource, nm_source_wait_any */

#ifdef __cplusplus
extern "C" {
#endif

/* How long a blocking drive sleeps before re-stepping an operation that
 * is pending with no source to wait on (a live child whose readiness
 * handle retired, a phase whose only wake is being polled). */
#define NM_DRIVE_POLL_MS 10

/* The longest one waiting step blocks on a source (when wait_ms reports
 * -1, or a deadline further out): a cap keeps unsignalled state changes
 * and the optional after_wait drain observable without turning the drive
 * into a poll loop. */
#define NM_DRIVE_IDLE_CAP_MS 1000

/* The most sources one drive may declare in its fill callback. */
#define NM_DRIVE_WAIT_SOURCES 32

typedef struct NmDrive
{
    void *ctx;
    /* One non-blocking step: 1 = still pending, 0 = terminal. The
     * object's own verdict (result/error) is read from ctx. */
    int (*step)(void *ctx);
    /* Fill the current wait set; returns the count. May be NULL (no
     * source). */
    size_t (*fill)(const void *ctx, NmSource *out, size_t cap);
    /* The deadline seam (see the header comment). May be NULL (-1). */
    int (*wait_ms)(const void *ctx);
    /* Optional: called after every wait, before the next step (drain a
     * side channel such as the process-job registry). */
    void (*after_wait)(void *ctx);
} NmDrive;

/* Drive a synchronous caller to the terminal state over the same
 * contract the event loop drives:
 *   - wait_ms == 0: step again at once (a step is due now);
 *   - a source is ready to wait on: nm_source_wait_any for wait_ms,
 *     capped at NM_DRIVE_IDLE_CAP_MS, then step;
 *   - no source: sleep min(wait_ms (if > 0), NM_DRIVE_POLL_MS), never a
 *     long sleep — a pending object with no handle changes state
 *     without an event, and only a step can see it.
 * A wait timeout is not an error: the loop steps and re-reads the
 * object. Returns when step returns 0. */
void nm_drive_run(const NmDrive *d);

#ifdef __cplusplus
}
#endif

#endif /* NM_DRIVE_H */

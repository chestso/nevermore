/* spinner.h - thinking indicator (portty-first)
 *
 * A spinner is an OBJECT: it owns the phase of one animation and
 * nothing else. The animation itself is a const style descriptor (the
 * frames, their colors, their cadence), so two spinners — or the same
 * spinner switched between animations — share no mutable state, and
 * the phase can never outlive the frame set it indexes.
 *
 * The styles, and what each does on which terminal:
 *
 *   - NM_SPINNER_PULSE_DOT: the size ramp (· • ● •) plus, on a
 *     truecolor terminal, a brightness pulse of the green — the dot
 *     fades out of the terminal background into full green and back;
 *     on a 16-color terminal the same dot BLINKS instead.
 *   - NM_SPINNER_PULSE_DOT_FIXED: the same dot with the ramp off (the
 *     config's `spinner_ramp off`): a fixed ●, pulsing or blinking.
 *   - NM_SPINNER_STARS: the star set (· ✢ * ✶ ✻ ✽) rotating — the
 *     rotation is the animation, so it neither pulses nor blinks.
 *
 * The model is pure: no terminal I/O, no nacre, no allocation per tick.
 * It owns the animation; the APP owns the policy (which agent state
 * shows which style) and the terminal's color tier, which it passes in
 * per tick — the answer is the terminal's, and it can arrive (or
 * change) while an animation is running.
 */

#ifndef NM_SPINNER_H
#define NM_SPINNER_H

#include <stdint.h>

#include "agent.h"
#include "colors.h" /* NmColorDepth — the terminal's color tier */

/* One animation instance (spinner.c owns the definition). */
typedef struct NmSpinner NmSpinner;

/* The animation a spinner object runs. */
typedef enum
{
    NM_SPINNER_PULSE_DOT,
    NM_SPINNER_PULSE_DOT_FIXED,
    NM_SPINNER_STARS
} NmSpinnerStyleId;

/* One tick's worth of animation, returned BY VALUE: the caller owns
 * nothing and aliases nothing, so no consumer can be tempted into
 * pointer-identity change detection over a frame that a pulse changes
 * in color without changing in glyph. */
typedef struct
{
    const char *glyph; /* one display cell; NULL = not animating */
    uint8_t r, g, b;   /* the color to paint at NM_COLOR_RGB        */
    int ansi16;        /* the color to paint at NM_COLOR_16 (0..15) */
    int lit;           /* 0 = the blink's dark phase: draw a space  */
} NmSpinnerFrame;

NmSpinner *nm_spinner_new(NmSpinnerStyleId style);
void nm_spinner_free(NmSpinner *s);

/* Select the animation. A switch RESETS this object's phase: the frame
 * index cannot outlive the style it indexes, which is what makes the
 * historical cross-tier out-of-range read (the "eaten description")
 * impossible by construction rather than guarded. Re-selecting the
 * style the object already runs is a no-op — an app that re-asserts
 * its state every step must not freeze the animation at frame 0. */
void nm_spinner_set_style(NmSpinner *s, NmSpinnerStyleId style);

/* Start or stop the animation. Stopping freezes the phase (a tick
 * while stopped advances nothing and returns a NULL glyph), so a
 * resume picks up where it left off instead of restarting. */
void nm_spinner_set_running(NmSpinner *s, int running);

/* Advance one tick and return this tick's frame. A stopped (or NULL)
 * object returns { .glyph = NULL }. `depth` selects the color tier and
 * with it the animation: RGB pulses the dot, 16-color blinks it. The
 * size ramp, when the style has one, rides BOTH tiers. */
NmSpinnerFrame nm_spinner_tick(NmSpinner *s, NmColorDepth depth);

/* The frame the animation is ON, without advancing it: the phase's owner
 * stays the caller's tick. A consumer that must declare "busy" right now
 * (a submit's handoff paint, before the turn's first tick) reads the
 * frame instead of ticking, so the animation never loses a beat to a
 * paint and the two callers cannot disagree about where the phase is.
 * A stopped animation hands back a NULL glyph, exactly as a tick does. */
NmSpinnerFrame nm_spinner_frame(const NmSpinner *s, NmColorDepth depth);

/* The ETA to this animation's next frame, in ms: -1 for a NULL or
 * stopped spinner, 0 when the next frame is due NOW (never stepped
 * since a start or a style switch, or its period has elapsed), else the
 * remaining time rounded up, so a positive remainder never reads as 0 —
 * the event loop treats 0 as "fire now".
 *
 * `now` is the caller's monotonic clock. The model owns the cadence and
 * the phase; the caller owns the time, which is what keeps this binary
 * nacre-free and lets a test drive the animation on virtual seconds. */
int nm_spinner_next_ms(const NmSpinner *s, double now);

/* Record that the frame just stepped was painted at `now`: the next
 * period is measured from this instant, so a late tick cannot drift the
 * cadence and an early wake (a key, an fd, another timer's deadline)
 * cannot move a frame. */
void nm_spinner_note_frame(NmSpinner *s, double now);

#endif // NM_SPINNER_H

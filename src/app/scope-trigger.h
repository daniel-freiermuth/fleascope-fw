// Locating scope triggers in the recorded samples.
//
// scope samples while it waits for the trigger, and scope_isr (with the
// sampling DMA) leaves the wait little CPU time at fast intervals, so polling
// notices a trigger event late.  Instead, the event itself starts a DMA
// transfer that copies a free-running timer: a hardware timestamp of the
// event, exact to a few samples.  The trigger sample is then found by
// searching only those few recorded samples with the trigger's own condition.
// (DMA cannot read the sampling DMA's own pointer DCH4DPTR: address error.)
//
// No SFR access: the digital wait reaches the hardware through ScopeDigitalIo,
// so test/unit/test_scope_trigger.c can run it against a simulated device.
//
// Requires INTERLEAVE and CURRENT_REBASE (fleascope-hal.h) and fleascope-calc.h.

#ifndef SCOPE_TRIGGER_H
#define SCOPE_TRIGGER_H

// samples searched on each side of a timestamp: the conversion is off by a
// Timer3 period or two at most (position granularity, DMA latency, comparator
// filter)
#define STAMP_SLACK  (4*INTERLEAVE)

// the timestamp timer: 16 bits, counting SYSCLK/STAMP_PRESCALE (wraps every
// 4.4 ms at 120 MHz, far longer than an event takes to be noticed)
#define STAMP_PRESCALE  8

// The sample at which an event stamped `stamp` (timer ticks) happened, given
// `now`, the samples taken (at Timer3 period granularity) when the timer read
// `timer`, and the Timer3 period in SYSCLK ticks.  The stamp is at most half a
// timer wrap old; one taken after the timer was read is now.
static inline int
scope_stamp_sample(int now, int timer, int stamp, int period_ticks)
{
    int elapsed;

    elapsed = (timer - stamp) & 0xffff;
    if (elapsed >= 0x8000) {
        elapsed = 0;
    }
    return now - elapsed*STAMP_PRESCALE*INTERLEAVE/period_ticks;
}

// The analog trigger sample for a crossing the comparator latched after the
// recorded sample `armed`: the first crossing to `to` around the timestamp
// `stamp` (a sample, or -1 if the crossing came too early to be stamped), or
// after armed and up to `detected`; `stamp` (but after armed), or `detected`,
// if the recorded data show none (comparator and adc disagree near the level).
// N.B. samples up to stamp+STAMP_SLACK (or detected+INTERLEAVE-1) must be in adc.
static inline int
scope_analog_crossing(const short *adc, int ring, int armed, int stamp, int detected, int search,
                      int threshold, bool to)
{
    int lo;
    int hi;
    int s;

    if (stamp >= 0) {
        lo = stamp - STAMP_SLACK;
        hi = stamp + STAMP_SLACK;
    } else {
        lo = armed;
        hi = detected+INTERLEAVE-1;
        if (hi - lo > search) {
            hi = lo + search;
        }
    }
    if (lo < armed) {
        lo = armed;
    }
    s = scope_find_analog_first(adc, ring, lo, hi, threshold, to);
    if (s >= 0) {
        return s;
    }
    // N.B. a stamp converts to up to INTERLEAVE-1 samples before the event (positions count whole
    // periods), so before armed for a crossing right after arming; it came after armed
    if (stamp >= 0) {
        return stamp > armed ? stamp : armed+1;
    }
    return detected;
}

// ------------------------------------------------------------ digital wait

typedef struct {
    void *ctx;
    // samples taken so far, at Timer3 period granularity; samples below it
    // are recorded in the bits lanes
    int (*position)(void *ctx);
    // latch only these edges from now on (CNENB, CNNEB), forget earlier ones,
    // and stamp the first latched one
    void (*arm)(void *ctx, int rising, int falling);
    // an armed edge was latched since arm()
    bool (*latched)(void *ctx);
    // the sample of the first latched edge (from its timestamp; see
    // scope_stamp_sample()), or -1 if it was not stamped
    int (*stamp)(void *ctx);
    // the live inputs (PORTB)
    int (*live)(void *ctx);
    // stop waiting: Ctrl-C, or the auto timeout
    bool (*stop)(void *ctx);
} ScopeDigitalIo;

static inline bool
scope_digital_cond(const short *bits, int lane, int s, int value, int mask)
{
    return (scope_digital_sample(bits, lane, s) & mask) == value;
}

// Wait until the recorded samples reach `end`, mapping the held positions
// *a and *b into the epoch of the newest position (current may be rebased
// while we wait).  Returns the newest position, or -1 if stopped.
static inline int
scope_digital_reach(const ScopeDigitalIo *io, int end, int *a, int *b)
{
    int now;

    for (;;) {
        now = io->position(io->ctx);
        end = scope_same_epoch(end, now, CURRENT_REBASE);
        *a = scope_same_epoch(*a, now, CURRENT_REBASE);
        *b = scope_same_epoch(*b, now, CURRENT_REBASE);
        if (now > end) {
            return now;
        }
        if (io->stop(io->ctx)) {
            return -1;
        }
    }
}

// Wait for the digital condition (x & mask) == value to change to `to` (level:
// to hold) in the recorded samples after `lowest`.  Returns the trigger sample,
// or -1 if stopped.
//
// Change notification watches only the pins that can change the condition
// next (scope_digital_watch()), so busy pins that cannot complete or break the
// match cause no work.  Every watch is checked against a sample taken after it
// was armed, so a pin that moved meanwhile is noticed and the watch moves on;
// and while waiting, the live inputs are compared too, so a missed edge can
// delay a trigger but never hang it.
static inline int
scope_digital_wait(const ScopeDigitalIo *io, const short *bits, int lane, int value, int mask,
                   bool level, bool to, int lowest, int search)
{
    int ref;
    int v;
    int lo;
    int hi;
    int now;
    int s;
    int x;
    int rising;
    int falling;
    int watched;
    bool state;

    // start from the last sample taken before arming
    ref = lowest;
    v = lowest;
    now = scope_digital_reach(io, lowest, &ref, &v);
    if (now < 0) {
        return -1;
    }
    ref = now-1;

    watched = 0;
    for (;;) {
        // the condition is known up to sample ref
        x = scope_digital_sample(bits, lane, ref);
        state = (x & mask) == value;
        if (level && state) {
            return ref;
        }

        watched = scope_digital_watch(x, value, mask, watched, &rising, &falling);
        io->arm(io->ctx, rising, falling);

        // a sample surely taken after arming: the period in progress may have
        // begun before
        now = io->position(io->ctx);
        v = now + 2*INTERLEAVE-1;
        now = scope_digital_reach(io, v, &ref, &v);
        if (now < 0) {
            return -1;
        }

        // did the condition change before the watch was armed?
        lo = v - ref > search ? v - search : ref;
        s = scope_find_digital_edge(bits, lane, v, lo, value, mask, ! state);
        if (s < 0 && scope_digital_cond(bits, lane, lo, value, mask) != state) {
            s = lo;  // too far back to search; the earliest sample searched
        }
        if (s < 0) {
            // is the watched pin still the one that can change the condition?
            x = scope_digital_sample(bits, lane, v);
            if (! state && ((x ^ value) & watched) != watched) {
                ref = v;
                continue;
            }

            // N.B. the wait is unbounded and current is rebased meanwhile: keep v recent (an edge
            // noticed after this poll lies after now - search), so scope_same_epoch() stays valid
            while (! io->latched(io->ctx) && ((io->live(io->ctx) & mask) == value) == state) {
                if (io->stop(io->ctx)) {
                    return -1;
                }
                v = scope_keep_recent(v, io->position(io->ctx), search, CURRENT_REBASE);
            }

            s = io->stamp(io->ctx);
            now = io->position(io->ctx);
            v = scope_same_epoch(v, now, CURRENT_REBASE);
            if (s >= 0) {
                // the condition holds until the first watched edge
                s = scope_same_epoch(s, now, CURRENT_REBASE);
                lo = s - STAMP_SLACK;
                hi = s + STAMP_SLACK;
            } else {
                // not stamped (an edge right at arming, or seen live)
                lo = now - search;
                hi = now + INTERLEAVE;
            }
            if (lo < v) {
                lo = v;
            }
            now = scope_digital_reach(io, hi, &lo, &v);
            if (now < 0) {
                return -1;
            }
            hi = scope_same_epoch(hi, now, CURRENT_REBASE);
            s = scope_find_digital_edge(bits, lane, hi, lo, value, mask, ! state);
            if (s < 0 && scope_digital_cond(bits, lane, lo, value, mask) != state) {
                s = lo;
            }
            if (s < 0) {
                // the watched pin moved without changing the condition
                ref = hi;
                continue;
            }
        }

        if (state != to) {
            return s;
        }
        // the condition first had to leave `to`, e.g. a rise armed while it held
        ref = s;
    }
}

#endif  // SCOPE_TRIGGER_H

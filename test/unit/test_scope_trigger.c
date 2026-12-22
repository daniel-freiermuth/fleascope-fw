// SPDX-License-Identifier: Parity-7.0.0
// Host unit tests for src/app/scope-trigger.h (run: make unit-test).
//
// Runs the digital trigger wait against a simulated device: input pins given as
// toggle times, sampling into the bits lanes as time passes, change notification
// latching only the armed pin edges, a dma timestamp with latency, and scope_isr
// preempting the wait.  The trigger sample must equal the one a brute-force
// oracle finds in the same samples, however the timing falls.

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"

typedef unsigned int uint;

#include "fleascope-hal.h"
#include "fleascope-calc.h"
#include "scope-trigger.h"

#define LANE  BITS_BUFFER_SAMPLES
#define SEARCH  (2*ADC_CHUNK_SAMPLES)  // TRIGGER_SEARCH in scope-command.c
#define TPS  10  // simulated ticks per sample
#define PINS  3  // rb4, rb5, rb6: b0, b1, b2
#define TOGGLES  64

static char msg[160];

void setUp(void) {}
void tearDown(void) {}

typedef struct {
    // input pins: pin p toggles at ticks toggle[p][0..n[p]-1], starting low
    long toggle[PINS][TOGGLES];
    int n[PINS];
    // timing
    long now;  // ticks
    long io_cost;  // ticks per io call
    long arm_cost;  // extra ticks per arm (e.g. a search before it)
    long isr_period;  // scope_isr runs isr_len ticks every isr_period ticks
    long isr_len;
    long stamp_latency;  // ticks from an edge to its dma timestamp
    bool drop_stamps;
    long limit;  // stop() after this tick
    bool rebase;  // positions are rebased as scope_isr rebases current
    bool skip_idle;  // jump ahead while nothing happens (long waits)
    // change notification
    long armed_at;
    int rising;
    int falling;
    // recording
    short bits[INTERLEAVE*LANE];
    long filled;  // samples recorded
    int first_position;
} Sim;

static int
pin_level(const Sim *sim, int p, long t)
{
    int i;
    int level = 0;

    for (i = 0; i < sim->n[p] && sim->toggle[p][i] <= t; i++) {
        level ^= 1;
    }
    return level;
}

static int
port(const Sim *sim, long t)
{
    int p;
    int x = 0x8000;  // an unmasked pin that is always high

    for (p = 0; p < PINS; p++) {
        x |= pin_level(sim, p, t) << (4+p);
    }
    return x;
}

// sample s is taken at tick s*TPS
static long
taken(long t)
{
    return t < 0 ? 0 : t/TPS + 1;
}

static void
advance(Sim *sim, long ticks)
{
    long phase;

    sim->now += ticks;
    if (sim->isr_period) {
        phase = sim->now % sim->isr_period;
        if (phase < sim->isr_len) {
            sim->now += sim->isr_len - phase;
        }
    }
    if (taken(sim->now) - sim->filled > INTERLEAVE*LANE) {
        sim->filled = taken(sim->now) - INTERLEAVE*LANE;  // only the ring's worth matters
    }
    while (sim->filled < taken(sim->now)) {
        sim->bits[(sim->filled % INTERLEAVE)*LANE + (sim->filled / INTERLEAVE) % LANE] =
            (short)port(sim, sim->filled*TPS);
        sim->filled++;
    }
}

static long first_edge(const Sim *sim, long upto);

// while waiting with nothing to happen, move time on, but by less than half a rebase between
// two polls (the real wait polls every few microseconds)
static void
skip_idle(Sim *sim)
{
    long next = -1;
    long jump;
    int p;
    int i;

    if (! sim->skip_idle || first_edge(sim, sim->now) >= 0) {
        return;
    }
    for (p = 0; p < PINS; p++) {
        for (i = 0; i < sim->n[p]; i++) {
            if (sim->toggle[p][i] > sim->now && (next < 0 || sim->toggle[p][i] < next)) {
                next = sim->toggle[p][i];
            }
        }
    }
    jump = (next < 0 ? sim->limit : next) - sim->now - 1000*TPS;
    if (jump > (long)CURRENT_REBASE/4*TPS) {
        jump = (long)CURRENT_REBASE/4*TPS;
    }
    if (jump > 0) {
        advance(sim, jump);
    }
}

// the first armed edge after arming and up to `upto`, or -1
static long
first_edge(const Sim *sim, long upto)
{
    long first = -1;
    int p;
    int i;
    int bit;
    bool rise;

    for (p = 0; p < PINS; p++) {
        bit = 1 << (4+p);
        for (i = 0; i < sim->n[p]; i++) {
            rise = i % 2 == 0;
            if (sim->toggle[p][i] > sim->armed_at && sim->toggle[p][i] <= upto &&
                ((rise && (sim->rising & bit)) || (! rise && (sim->falling & bit)))) {
                if (first < 0 || sim->toggle[p][i] < first) {
                    first = sim->toggle[p][i];
                }
                break;
            }
        }
    }
    return first;
}

// the position the firmware reports: samples taken, rebased as scope_isr rebases current
static int
reported(const Sim *sim)
{
    long pos;

    pos = taken(sim->now)/INTERLEAVE*INTERLEAVE;
    if (sim->rebase && pos >= 2L*CURRENT_REBASE) {
        pos = CURRENT_REBASE + (pos - CURRENT_REBASE) % CURRENT_REBASE;
    }
    return (int)pos;
}

static int
sim_position(void *ctx)
{
    Sim *sim = ctx;
    int pos;

    advance(sim, sim->io_cost);
    pos = reported(sim);
    if (sim->first_position < 0) {
        sim->first_position = pos;
    }
    return pos;
}

static void
sim_arm(void *ctx, int rising, int falling)
{
    Sim *sim = ctx;

    advance(sim, sim->arm_cost);
    sim->armed_at = sim->now;
    sim->rising = rising;
    sim->falling = falling;
    advance(sim, sim->io_cost);
}

static bool
sim_latched(void *ctx)
{
    Sim *sim = ctx;

    skip_idle(sim);
    advance(sim, sim->io_cost);
    return first_edge(sim, sim->now) >= 0;
}

// the timestamp timer counts sim ticks (one per STAMP_PRESCALE SYSCLK ticks, so a Timer3 period is
// INTERLEAVE*TPS*STAMP_PRESCALE SYSCLK ticks), 16 bits wide
static int
sim_timer(long tick)
{
    return (int)(tick & 0xffff);
}

static int
sim_stamp(void *ctx)
{
    Sim *sim = ctx;
    long edge;

    advance(sim, sim->io_cost);
    edge = first_edge(sim, sim->now);
    if (edge < 0 || sim->drop_stamps || edge + sim->stamp_latency > sim->now) {
        return -1;
    }
    // as stamp_sample() in scope-command.c
    return scope_stamp_sample(reported(sim), sim_timer(sim->now), sim_timer(edge + sim->stamp_latency),
                              INTERLEAVE*TPS*STAMP_PRESCALE);
}

static int
sim_live(void *ctx)
{
    Sim *sim = ctx;

    advance(sim, sim->io_cost);
    return port(sim, sim->now);
}

static bool
sim_stop(void *ctx)
{
    const Sim *sim = ctx;

    return sim->now > sim->limit;
}

static void
sim_init(Sim *sim)
{
    memset(sim, 0, sizeof(*sim));
    sim->now = 100*TPS;
    sim->io_cost = 3;
    sim->isr_period = 640*TPS;  // one adc chunk per 640 samples at interval 1
    sim->isr_len = 270*TPS;  // ~15 us of copying
    sim->stamp_latency = 2*TPS;
    sim->limit = 60000*TPS;
    sim->first_position = -1;
    sim->armed_at = -1;
}

static void
sim_pin(Sim *sim, int p, long tick)
{
    assert(sim->n[p] < TOGGLES);
    sim->toggle[p][sim->n[p]++] = tick;
}

// the trigger sample the recorded samples show: the first sample after ref0 where
// the condition becomes `to` (level: ref0 itself if it holds there), or -1
static long
oracle(const Sim *sim, long ref0, int value, int mask, bool level, bool to)
{
    long s;
    bool before;
    bool now;

    before = (port(sim, ref0*TPS) & mask) == value;
    if (level && before) {
        return ref0;
    }
    for (s = ref0+1; s*TPS <= sim->limit; s++) {
        now = (port(sim, s*TPS) & mask) == value;
        if (now == to && before != to) {
            return s;
        }
        before = now;
    }
    return -1;
}

// Runs the wait.  exact: the trigger is the oracle's sample.  Otherwise (gaps between the arming
// decision and the arming beyond the search window: dead time, which real searches are far too
// short to cause): the trigger sample still satisfies the condition, and a level that holds at
// the end is never missed; an edge inside the dead time may be, as in any trigger's dead time.
static void
run_as(Sim *sim, int value, int mask, bool level, bool to, const char *what, bool exact)
{
    static const ScopeDigitalIo io_template = {
        NULL, sim_position, sim_arm, sim_latched, sim_stamp, sim_live, sim_stop,
    };
    ScopeDigitalIo io = io_template;
    long expect;
    int got;

    io.ctx = sim;
    got = scope_digital_wait(&io, sim->bits, LANE, value, mask, level, to, 0, SEARCH);
    expect = oracle(sim, sim->first_position-1, value, mask, level, to);
    snprintf(msg, sizeof(msg), "%s: value 0x%x mask 0x%x level %d to %d got %d", what, (uint)value,
             (uint)mask, level, to, got);
    if (exact) {
        TEST_ASSERT_EQUAL_INT_MESSAGE(expect, got, msg);
    } else {
        if (got >= 0) {
            TEST_ASSERT_TRUE_MESSAGE(((port(sim, (long)got*TPS) & mask) == value) == to, msg);
        }
        if (level && (port(sim, sim->limit) & mask) == value) {
            TEST_ASSERT_TRUE_MESSAGE(got >= 0, msg);
        }
    }
}

static void
run(Sim *sim, int value, int mask, bool level, bool to, const char *what)
{
    run_as(sim, value, mask, level, to, what, true);
}

#define B0  0x0010
#define B1  0x0020
#define B2  0x0040

// review: bits settling in sequence (b0, b1 30 samples later, b2 400 samples later) with long
// searches between; the watch must move on to the pin that still blocks the match
static void
test_pattern_settling_in_sequence(void)
{
    Sim sim;
    long arm_cost;

    for (arm_cost = 0; arm_cost <= 1000*TPS; arm_cost += 100*TPS) {
        sim_init(&sim);
        sim.arm_cost = arm_cost;
        sim_pin(&sim, 0, 2000*TPS);
        sim_pin(&sim, 1, 2030*TPS);
        sim_pin(&sim, 2, 2400*TPS);
        run(&sim, B0|B1|B2, B0|B1|B2, true, true, "level b0 b1 b2");

        sim_init(&sim);
        sim.arm_cost = arm_cost;
        sim_pin(&sim, 0, 2000*TPS);
        sim_pin(&sim, 1, 2090*TPS);
        run(&sim, B0|B1, B0|B1, false, true, "rise b0 then b1");
    }
}

// review: the newly watched pin moves between the last sample before arming and the arming
// itself; every offset of b1's rise around that moment
static void
test_edge_at_arming(void)
{
    Sim sim;
    long t;

    for (t = 2000*TPS; t < 2060*TPS; t++) {
        sim_init(&sim);
        sim.isr_period = 0;
        sim.io_cost = 7;
        sim_pin(&sim, 0, 2000*TPS + 3);
        sim_pin(&sim, 1, t);
        run(&sim, B0|B1, B0|B1, true, true, "level, b1 at arming");
    }
}

// a busy pin (toggling every 2 samples) that cannot complete the match alone
static void
test_busy_pin(void)
{
    Sim sim;
    int i;

    sim_init(&sim);
    for (i = 0; i < TOGGLES; i++) {
        sim_pin(&sim, 1, (1000 + 2*i)*TPS + 5);
    }
    sim_pin(&sim, 0, 1050*TPS + 2);
    run(&sim, B0|B1, B0|B1, false, true, "rise of b0 with busy b1");

    sim_init(&sim);
    for (i = 0; i < TOGGLES; i++) {
        sim_pin(&sim, 1, (1000 + 2*i)*TPS + 5);
    }
    sim_pin(&sim, 0, 1050*TPS + 2);
    run(&sim, B0, B0|B1, false, false, "fall of b0-only with busy b1");
}

// edges the dma does not stamp (an edge at arming, a missed request) are still located
static void
test_without_stamps(void)
{
    Sim sim;

    sim_init(&sim);
    sim.drop_stamps = true;
    sim_pin(&sim, 0, 2000*TPS);
    sim_pin(&sim, 1, 2030*TPS);
    run(&sim, B0|B1, B0|B1, true, true, "level without stamps");

    sim_init(&sim);
    sim.drop_stamps = true;
    sim_pin(&sim, 0, 2000*TPS);
    sim_pin(&sim, 0, 2400*TPS);
    run(&sim, B0, B0, false, false, "fall without stamps");
}

// a rise armed while the condition holds waits for it to leave first
static void
test_rise_armed_while_true(void)
{
    Sim sim;

    sim_init(&sim);
    sim_pin(&sim, 0, 50*TPS);
    sim_pin(&sim, 0, 1500*TPS);
    sim_pin(&sim, 0, 1700*TPS);
    run(&sim, B0, B0, false, true, "rise armed high");
}

// ---- analog -------------------------------------------------------------

#define RING  (INTERLEAVE*BITS_BUFFER_SAMPLES)

static short adc[RING];

// a burst of pulses: high for half of each period from `from` on, `count` periods
static void
burst(int from, int period, int count)
{
    int s;

    for (s = 0; s < RING; s++) {
        adc[s] = (short)(s >= from && s < from + period*count && (s - from) % period < period/2 ? 3000 : 500);
    }
}

// review: the comparator latches the first crossing of a burst; the trigger is that one, not the
// newest before the late detection
static void
test_analog_burst(void)
{
    int lag;
    int stamp;

    burst(1000, 180, 10);  // 100 kHz at interval 1
    for (lag = 0; lag <= 400; lag += 20) {
        for (stamp = 1000 - 2*INTERLEAVE; stamp <= 1000 + 2*INTERLEAVE; stamp += INTERLEAVE) {
            snprintf(msg, sizeof(msg), "lag %d stamp %d", lag, stamp);
            TEST_ASSERT_EQUAL_INT_MESSAGE(1000, scope_analog_crossing(adc, RING, 900, stamp, 1000 + lag, SEARCH,
                                                                      2048, true), msg);
            TEST_ASSERT_EQUAL_INT_MESSAGE(1090, scope_analog_crossing(adc, RING, 1050, stamp + 90, 1090 + lag,
                                                                      SEARCH, 2048, false), msg);
        }
        // not stamped (a crossing right at arming): the first crossing after armed
        TEST_ASSERT_EQUAL_INT_MESSAGE(1000, scope_analog_crossing(adc, RING, 990, -1, 1000 + lag, SEARCH,
                                                                  2048, true), msg);
    }

    // comparator and adc disagree near the level: the stamp itself
    burst(0, 1, 0);
    TEST_ASSERT_EQUAL_INT(1005, scope_analog_crossing(adc, RING, 900, 1005, 1200, SEARCH, 2048, true));
    TEST_ASSERT_EQUAL_INT(1200, scope_analog_crossing(adc, RING, 900, -1, 1200, SEARCH, 2048, true));

    // review: positions count whole Timer3 periods, so a crossing stamped just after arming at
    // position 1000 (armed 999) converts to a sample up to INTERLEAVE-1 before it.  With no
    // crossing recorded, the trigger must still lie after armed (scope() needs trigger >= lowest,
    // and armed can equal lowest), not before it.
    TEST_ASSERT_EQUAL_INT(997, scope_stamp_sample(1000, 3, 0, 33));
    TEST_ASSERT_EQUAL_INT(1000, scope_analog_crossing(adc, RING, 999, scope_stamp_sample(1000, 3, 0, 33), 1010,
                                                      SEARCH, 2048, true));
    burst(0, RING, 1);  // already at or above the level throughout
    TEST_ASSERT_EQUAL_INT(1000, scope_analog_crossing(adc, RING, 999, 997, 1010, SEARCH, 2048, true));
}

// nothing happens: the wait ends only by stop()
static void
test_stops(void)
{
    Sim sim;

    sim_init(&sim);
    sim.limit = 5000*TPS;
    run(&sim, B0, B0, true, true, "never");
}

// review: a single edge long after arming (500M samples is ~28 s at interval 1), also past the
// first rebase of current at 2*CURRENT_REBASE; positions held across the wait must keep up
static void
test_long_wait(void)
{
    static const long edges[] = { 100000000L, 500000000L, 700000000L, 1900000000L, 2500000000L };
    static const ScopeDigitalIo io_template = {
        NULL, sim_position, sim_arm, sim_latched, sim_stamp, sim_live, sim_stop,
    };
    ScopeDigitalIo io = io_template;
    Sim sim_storage;
    Sim *sim = &sim_storage;
    unsigned i;
    int got;

    for (i = 0; i < sizeof(edges)/sizeof(edges[0]); i++) {
        sim_init(sim);
        sim->rebase = true;
        sim->skip_idle = true;
        sim->limit = (edges[i] + 100000)*TPS;
        sim_pin(sim, 0, edges[i]*TPS + 3);
        io.ctx = sim;
        got = scope_digital_wait(&io, sim->bits, LANE, B0, B0, false, true, 0, SEARCH);
        snprintf(msg, sizeof(msg), "edge at %ld got %d", edges[i] + 1, got);
        TEST_ASSERT_TRUE_MESSAGE(got >= 0 && (edges[i] + 1 - got) % CURRENT_REBASE == 0, msg);
    }
}

// elapsed timer ticks map to samples at the Timer3 period, across the timer wrap; a stamp newer
// than the timer read (the dma fired in between) is now, not a whole wrap ago
static void
test_stamp_sample(void)
{
    // interval 1: 33 SYSCLK ticks per period; 41 timer ticks are 328 SYSCLK ticks, 49 samples
    TEST_ASSERT_EQUAL_INT(1000 - 49, scope_stamp_sample(1000, 5041, 5000, 33));
    TEST_ASSERT_EQUAL_INT(1000 - 31, scope_stamp_sample(1000, 10, 0xfff0, 33));
    TEST_ASSERT_EQUAL_INT(1000, scope_stamp_sample(1000, 7, 7, 33));
    TEST_ASSERT_EQUAL_INT(1000, scope_stamp_sample(1000, 7, 8, 33));
    TEST_ASSERT_EQUAL_INT(1000, scope_stamp_sample(1000, 0, 1, 33));
    // interval 31457: 0xffff*16 SYSCLK ticks per period; half a wrap is 1.25 samples
    TEST_ASSERT_EQUAL_INT(999, scope_stamp_sample(1000, 0x7fff, 0, 0xffff*16));
}

// deterministic pseudo-random numbers in [0, n)
static unsigned seed;
static char trial_name[32];

static int
rnd(long n)
{
    seed = seed*1103515245U + 12345U;
    return (int)((seed >> 8) % (unsigned)n);
}

// random waveforms and patterns, with realistic (exact) or stress timing
static void
random_trials(bool stress)
{
    static const bool level_of[3] = { true, false, false };
    static const bool to_of[3] = { true, true, false };
    Sim sim;
    int trial;
    int p;
    int i;
    int kind;
    int mask;
    int value;
    long t;
    long gap;

    seed = stress ? 54321 : 12345;
    for (trial = 0; trial < 3000; trial++) {
        sim_init(&sim);
        sim.limit = 10000*TPS;  // the waveforms end before sample 6700
        sim.io_cost = 1 + rnd(30);
        if (stress) {
            // searches long enough to outgrow the search window
            sim.arm_cost = rnd(3000*TPS);
            sim.isr_len = rnd(600*TPS);
        } else {
            // a search around a stamp, and ~15 us of scope_isr at interval 1
            sim.arm_cost = rnd(50*TPS);
            sim.isr_len = rnd(300*TPS);
        }
        sim.stamp_latency = rnd(3*INTERLEAVE*TPS);
        sim.drop_stamps = rnd(10) == 0;
        for (p = 0; p < PINS; p++) {
            t = 500*TPS + rnd(3000*TPS);
            for (i = rnd(TOGGLES); i > 0; i--) {
                gap = rnd(3) ? 50*TPS : 3*TPS;
                t += 1 + rnd(gap);
                sim_pin(&sim, p, t);
            }
        }
        do {
            mask = (rnd(8) << 4) & (B0|B1|B2);
        } while (! mask);
        value = (rnd(8) << 4) & mask;
        kind = rnd(3);
        snprintf(trial_name, sizeof(trial_name), "%s trial %d", stress ? "stress" : "exact", trial);
        run_as(&sim, value, mask, level_of[kind], to_of[kind], trial_name, ! stress);
    }
}

static void
test_random(void)
{
    random_trials(false);
}

static void
test_random_stress(void)
{
    random_trials(true);
}

int
main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_stamp_sample);
    RUN_TEST(test_analog_burst);
    RUN_TEST(test_pattern_settling_in_sequence);
    RUN_TEST(test_edge_at_arming);
    RUN_TEST(test_busy_pin);
    RUN_TEST(test_without_stamps);
    RUN_TEST(test_rise_armed_while_true);
    RUN_TEST(test_stops);
    RUN_TEST(test_long_wait);
    RUN_TEST(test_random);
    RUN_TEST(test_random_stress);
    return UNITY_END();
}

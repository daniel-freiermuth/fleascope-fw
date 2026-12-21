// SPDX-License-Identifier: Parity-7.0.0
// Host unit tests for src/app/fleascope-calc.h (run: make unit-test).
//
// Covers the input-domain edges of the Flea-Scope command math that the
// firmware build never exercises: Timer3 period limits for scope and
// digital_stream, digital_stream packet sizing and bit packing, and stream
// sample packing.

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"

typedef unsigned int uint;

#include "fleascope-hal.h"
#include "fleascope-calc.h"

#define BUS_MHZ  120  // Flea-Scope bus clock

static char msg[128];

void setUp(void) {}
void tearDown(void) {}

// ---- Type B timer prescaler ---------------------------------------------

// every Type B TCKPS code maps to its datasheet prescale ratio and back
static void
test_timer_b_tckps(void)
{
    static const int prescale[8] = { 1, 2, 4, 8, 16, 32, 64, 256 };
    unsigned i;

    for (i = 0; i < 8; i++) {
        TEST_ASSERT_EQUAL_INT(prescale[i], timer_b_ratio(i));
        TEST_ASSERT_EQUAL_UINT(i, timer_b_tckps(prescale[i]));
        TEST_ASSERT_EQUAL_UINT(i, timer_b_tckps(timer_b_ratio(i)));
    }
}

// ---- scope Timer3 -------------------------------------------------------

static void
test_scope_max_interval(void)
{
    TEST_ASSERT_EQUAL_INT(31457, scope_max_interval(BUS_MHZ));
}

// every accepted interval programs a count PR3 (= t - 1) can hold
static void
test_scope_every_accepted_interval_fits_pr3(void)
{
    int number1;
    int ps;
    int t;

    for (number1 = 1; number1 <= scope_max_interval(BUS_MHZ); number1++) {
        t = scope_timer_count(number1, BUS_MHZ, &ps);
        snprintf(msg, sizeof(msg), "number1 %d -> t %d", number1, t);
        TEST_ASSERT_TRUE_MESSAGE(t > 1 && t < 0x10000, msg);
    }
}

static void
test_scope_interval_limits(void)
{
    int ps;
    int t;

    t = scope_timer_count(31457, BUS_MHZ, &ps);
    TEST_ASSERT_EQUAL_INT(16, ps);
    TEST_ASSERT_EQUAL_INT(0xffff, t);
    TEST_ASSERT_EQUAL_INT(-1, scope_timer_count(31458, BUS_MHZ, &ps));
    TEST_ASSERT_EQUAL_INT(-1, scope_timer_count(0x7fffffff, BUS_MHZ, &ps));
}

static void
test_scope_prescaler_switch(void)
{
    int ps;
    int t;

    // 1 -> 18 Msps: 3.6 MHz timer with 5x interleave
    t = scope_timer_count(1, BUS_MHZ, &ps);
    TEST_ASSERT_EQUAL_INT(1, ps);
    TEST_ASSERT_EQUAL_INT(33, t);

    // the prescaler switches from 1:1 to 1:16 above 1000
    t = scope_timer_count(1000, BUS_MHZ, &ps);
    TEST_ASSERT_EQUAL_INT(1, ps);
    TEST_ASSERT_EQUAL_INT(33333, t);
    t = scope_timer_count(1001, BUS_MHZ, &ps);
    TEST_ASSERT_EQUAL_INT(16, ps);
    TEST_ASSERT_EQUAL_INT(2085, t);
}

// ---- scope trigger position ---------------------------------------------

#define RING  (INTERLEAVE*2*128*10)  // adcbuffer
#define LANE  (RING/INTERLEAVE)      // one bitsbuffer lane

static short rec_adc[RING];
static short rec_bits[INTERLEAVE*LANE];

// records absolute samples [from, to) of a signal that is high in [edge, edge+width)
static void
record_pulse(int from, int to, int edge, int width)
{
    int s;
    bool high;

    for (s = from; s < to; s++) {
        high = s >= edge && s < edge+width;
        rec_adc[s%RING] = high ? 3000 : 500;
        // virt b0 (rb4) follows the pulse; rb15 (virt b8) is always set and masked off
        rec_bits[(s%INTERLEAVE)*LANE + (s/INTERLEAVE)%LANE] = (short)(0x8000 | (high ? 0x0010 : 0));
    }
}

// the pending samples between scope_isr's copies and the lane 4 DMA pointer,
// including when the ring wraps between them
static void
test_scope_samples_taken(void)
{
    int copied;
    int taken;

    for (copied = 0; copied <= 3*RING; copied += 5*128) {
        for (taken = copied; taken <= copied + 2*5*128; taken += INTERLEAVE) {
            snprintf(msg, sizeof(msg), "copied %d taken %d", copied, taken);
            TEST_ASSERT_EQUAL_INT_MESSAGE(taken, scope_samples_taken(copied, (taken/INTERLEAVE)%LANE, RING), msg);
        }
    }
}

// the edge is found exactly wherever it lies in the search range, also when the
// range spans the ring wrap and the lane boundaries
static void
test_scope_find_edges(void)
{
    int base;
    int edge;
    int hi;
    int width = 300;
    bool rise;

    for (base = RING - 700; base < RING + 700; base += 97) {
        hi = base + 1000;
        record_pulse(hi - 2000, hi + 1, base, width);
        for (edge = base; edge <= base + width; edge += width) {
            rise = edge == base;
            snprintf(msg, sizeof(msg), "base %d rise %d", base, rise);
            TEST_ASSERT_EQUAL_INT_MESSAGE(edge, scope_find_analog_first(rec_adc, RING, hi - 1500, hi, 512 << 2, rise), msg);
            TEST_ASSERT_EQUAL_INT_MESSAGE(edge, scope_find_digital_edge(rec_bits, LANE, hi, hi - 1500, 0x0010, 0x0010, rise), msg);
        }
    }
}

// with two edges in range both searches return the oldest (comparator and change notification
// latch the first event after arming); s = hi and s = lo+1 are searched, s = lo is not
static void
test_scope_find_edge_bounds(void)
{
    record_pulse(0, 3000, 1000, 500);

    // a second rising edge at 2000
    record_pulse(1999, 2001, 2000, 1000);
    TEST_ASSERT_EQUAL_INT(1000, scope_find_analog_first(rec_adc, RING, 0, 2500, 2048, true));
    TEST_ASSERT_EQUAL_INT(1000, scope_find_digital_edge(rec_bits, LANE, 2500, 0, 0x0010, 0x0010, true));

    TEST_ASSERT_EQUAL_INT(2000, scope_find_analog_first(rec_adc, RING, 1999, 2000, 2048, true));
    TEST_ASSERT_EQUAL_INT(-1, scope_find_analog_first(rec_adc, RING, 2000, 2000, 2048, true));
    TEST_ASSERT_EQUAL_INT(-1, scope_find_analog_first(rec_adc, RING, 1000, 1999, 2048, true));
    TEST_ASSERT_EQUAL_INT(2000, scope_find_digital_edge(rec_bits, LANE, 2000, 1999, 0x0010, 0x0010, true));
    TEST_ASSERT_EQUAL_INT(-1, scope_find_digital_edge(rec_bits, LANE, 2000, 2000, 0x0010, 0x0010, true));
    TEST_ASSERT_EQUAL_INT(-1, scope_find_digital_edge(rec_bits, LANE, 1999, 1000, 0x0010, 0x0010, true));

    // a level that is already true has no edge in range
    TEST_ASSERT_EQUAL_INT(-1, scope_find_analog_first(rec_adc, RING, 1100, 1400, 2048, true));
    TEST_ASSERT_EQUAL_INT(-1, scope_find_digital_edge(rec_bits, LANE, 1400, 1100, 0x0010, 0x0010, true));
}

// a position held across a rebase of current is mapped back next to the reference, both ways,
// and keeps its ring index
static void
test_scope_same_epoch(void)
{
    int r = RING*65536;

    TEST_ASSERT_EQUAL_INT(r + 500, scope_same_epoch(2*r + 500, r + 2000, r));
    TEST_ASSERT_EQUAL_INT(2*r - 100, scope_same_epoch(r - 100, 2*r + 50, r));
    TEST_ASSERT_EQUAL_INT(r + 1999, scope_same_epoch(r + 1999, r + 2000, r));
    TEST_ASSERT_EQUAL_INT((2*r + 500) % RING, scope_same_epoch(2*r + 500, r, r) % RING);
}

// a search bound held across a wait polled every 100k samples for 3G samples, with current
// rebased as scope_isr does: it never leaves [now - keep, now], and while the wait is short it
// keeps its value (in the reported epoch)
static void
test_scope_keep_recent(void)
{
    long r = RING*65536L;
    long t;
    int reported;
    int x = 5000;

    for (t = 5000; t < 3000000000L; t += 100000) {
        reported = (int)(t >= 2*r ? r + (t - r) % r : t);
        x = scope_keep_recent(x, reported, 1280, (int)r);
        snprintf(msg, sizeof(msg), "t %ld x %d now %d", t, x, reported);
        TEST_ASSERT_TRUE_MESSAGE(x <= reported && reported - x <= (t < 6300 ? 1300 : 1280), msg);
    }
    TEST_ASSERT_EQUAL_INT(5000, scope_keep_recent(5000, 5900, 1280, (int)r));
}

// while the pattern is false only one mismatching pin is watched, for its edge towards its value,
// preferring one other than the previous blocker; while it holds, every masked pin is watched for
// its edge away from its value; unmasked pins never matter
static void
test_scope_digital_watch(void)
{
    int rising;
    int falling;
    int mask = 0x0030;  // rb4, rb5

    // want both high, rb4 high, rb5 low: wait for rb5 to rise
    TEST_ASSERT_EQUAL_HEX(0x0020, scope_digital_watch(0x8010, 0x0030, mask, 0, &rising, &falling));
    TEST_ASSERT_EQUAL_HEX(0x0020, rising);
    TEST_ASSERT_EQUAL_HEX(0, falling);

    // want rb4 high, rb5 low, both high: wait for rb5 to fall
    scope_digital_watch(0x0030, 0x0010, mask, 0, &rising, &falling);
    TEST_ASSERT_EQUAL_HEX(0, rising);
    TEST_ASSERT_EQUAL_HEX(0x0020, falling);

    // both mismatch: the lowest, unless it was the previous blocker
    TEST_ASSERT_EQUAL_HEX(0x0010, scope_digital_watch(0, 0x0030, mask, 0, &rising, &falling));
    TEST_ASSERT_EQUAL_HEX(0x0020, scope_digital_watch(0, 0x0030, mask, 0x0010, &rising, &falling));
    TEST_ASSERT_EQUAL_HEX(0x0010, scope_digital_watch(0, 0x0030, mask, 0x0020, &rising, &falling));
    // the only mismatching pin is watched again
    TEST_ASSERT_EQUAL_HEX(0x0020, scope_digital_watch(0x0010, 0x0030, mask, 0x0020, &rising, &falling));

    // the pattern holds: any masked pin leaving its value breaks it
    TEST_ASSERT_EQUAL_HEX(0x0030, scope_digital_watch(0x8030, 0x0030, mask, 0x0020, &rising, &falling));
    TEST_ASSERT_EQUAL_HEX(0, rising);
    TEST_ASSERT_EQUAL_HEX(0x0030, falling);
    scope_digital_watch(0x0010, 0x0010, mask, 0, &rising, &falling);
    TEST_ASSERT_EQUAL_HEX(0x0020, rising);
    TEST_ASSERT_EQUAL_HEX(0x0010, falling);
}

// A level that holds when armed: the live check (comparator, PORTB) runs a little after the last
// recorded sample `armed`, and the detection position is read later still.  The input may change
// in between; the trigger must still land on a recorded sample inside the level.  Both cases were
// seen on hardware when the live check decided and the detection position placed the trigger.
#define THRESHOLD  2048

static void
test_scope_analog_held(void)
{
    // the level holds over [1000, 1500)
    record_pulse(0, 3000, 1000, 500);

    // held well inside: trigger at armed
    TEST_ASSERT_EQUAL_INT(1200, scope_analog_held(rec_adc, RING, 1200, 1205, THRESHOLD));

    // the input left the level after armed, before detected (detected would be outside it)
    TEST_ASSERT_EQUAL_INT(1497, scope_analog_held(rec_adc, RING, 1497, 1503, THRESHOLD));

    // the input reached the level after armed, and the detection count lags behind it
    // (detected would be before the level)
    TEST_ASSERT_EQUAL_INT(1000, scope_analog_held(rec_adc, RING, 995, 998, THRESHOLD));

    // the recorded data never reach the level (dac3/adc mismatch): detected
    TEST_ASSERT_EQUAL_INT(700, scope_analog_held(rec_adc, RING, 690, 700, THRESHOLD));
}

// every armed sample around both ends of the level, across the ring wrap: the trigger is armed
// itself and inside the level, or the crossing within reach, or detected only without a crossing
static void
test_scope_analog_held_lands_in_level(void)
{
    int base;
    int armed;
    int lag;
    int t;

    for (base = RING - 40; base < RING + 40; base += 7) {
        record_pulse(base - 100, base + 200, base, 60);
        for (armed = base - 20; armed < base + 80; armed++) {
            for (lag = 0; lag <= 10; lag++) {
                t = scope_analog_held(rec_adc, RING, armed, armed + lag, THRESHOLD);
                snprintf(msg, sizeof(msg), "base %d armed %d lag %d -> %d", base, armed, lag, t);
                if (rec_adc[armed % RING] >= THRESHOLD) {
                    TEST_ASSERT_EQUAL_INT_MESSAGE(armed, t, msg);
                } else if (armed < base && base <= armed + lag + INTERLEAVE - 1) {
                    TEST_ASSERT_EQUAL_INT_MESSAGE(base, t, msg);
                } else {
                    TEST_ASSERT_EQUAL_INT_MESSAGE(armed + lag, t, msg);
                }
            }
        }
    }
}

// ---- digital_stream Timer3 ----------------------------------------------

static void
test_ds_timer_limits(void)
{
    int max;
    int tckps;
    int pr3;

    max = ds_max_us_per_sample(BUS_MHZ);
    TEST_ASSERT_EQUAL_INT(139808, max);

    TEST_ASSERT_FALSE(ds_timer_config(max + 1, BUS_MHZ, &tckps, &pr3));
    TEST_ASSERT_FALSE(ds_timer_config(1000000, BUS_MHZ, &tckps, &pr3));
    TEST_ASSERT_FALSE(ds_timer_config(0x7fffffff, BUS_MHZ, &tckps, &pr3));

    TEST_ASSERT_TRUE(ds_timer_config(max, BUS_MHZ, &tckps, &pr3));
    TEST_ASSERT_EQUAL_INT(7, tckps);
    TEST_ASSERT_EQUAL_INT(65534, pr3);
    TEST_ASSERT_TRUE(ds_timer_config(1, BUS_MHZ, &tckps, &pr3));
    TEST_ASSERT_EQUAL_INT(0, tckps);
    TEST_ASSERT_EQUAL_INT(119, pr3);
}

// every reachable period uses the smallest prescaler that fits PR3 and is
// within one prescaler tick of the request
static void
test_ds_timer_every_period_smallest_prescaler(void)
{
    int max;
    int us;
    int tckps;
    int pr3;
    bool ok;
    int t;
    int ps;

    max = ds_max_us_per_sample(BUS_MHZ);
    for (us = 1; us <= max; us++) {
        ok = ds_timer_config(us, BUS_MHZ, &tckps, &pr3);
        snprintf(msg, sizeof(msg), "us %d -> ok %d tckps %d pr3 %d", us, ok, tckps, pr3);
        TEST_ASSERT_TRUE_MESSAGE(ok && tckps >= 0 && tckps <= 7 && pr3 >= 1 && pr3 <= 65535, msg);

        t = us * BUS_MHZ;
        ps = timer_b_ratio((unsigned)tckps);
        TEST_ASSERT_TRUE_MESSAGE(t - (pr3 + 1) * ps >= 0 && t - (pr3 + 1) * ps < ps, msg);
        TEST_ASSERT_FALSE_MESSAGE(tckps > 0 && t / timer_b_ratio((unsigned)tckps - 1U) <= 65535, msg);
    }
}

// ---- digital_stream sample timing ---------------------------------------

// a sample seen at its deadline is late, one tick before it is not, also
// where the deadline or the time have wrapped at UINT_MAX
static void
test_ds_sample_late(void)
{
    TEST_ASSERT_FALSE(ds_sample_late(999, 1000));
    TEST_ASSERT_TRUE(ds_sample_late(1000, 1000));

    // the first deadline past the wrap, the sample before and after it
    // (T3IF a prescaled tick before the period ends, one tick of core timer
    // resolution)
    TEST_ASSERT_EQUAL_HEX32(0xeu, ds_first_deadline(0xffffff00u, 0x88u, 1));
    TEST_ASSERT_EQUAL_HEX32(0xfffffeffu, ds_first_deadline(0xfffffe00u, 0x100u, 0x100u));
    TEST_ASSERT_FALSE(ds_sample_late(0xfffffff0u, 0xeu));
    TEST_ASSERT_FALSE(ds_sample_late(0xdu, 0xeu));
    TEST_ASSERT_TRUE(ds_sample_late(0xeu, 0xeu));
    TEST_ASSERT_TRUE(ds_sample_late(0x10u, 0xfffffff0u));
}

// counts over every schedule test_ds_sample_late_reports_every_lost_period runs
static unsigned int ds_on_time;
static unsigned int ds_lost;

// One stream against a fake Timer3 started at bus tick `start` with a period
// of `period` ticks and a prescale of `ps`: as on the chip (FRM DS60001105G
// 14.3.3), T3IF is set `lag` ticks after TMR3 matches PR3, i.e. ps ticks
// before the period ends plus lag, and the stream clears it when it takes a
// sample.  T3IF latches once, so a sample taken after two T3IF events since
// the last one comes after a period without a sample.  The stream polls T3IF
// at pseudo-random ticks (*seed), often within a few ticks of a sample's
// deadline (the T3IF event after its own), and the firmware read the start
// from the core timer (every second bus tick) `skew` ticks before Timer3
// started.  Every lost period must be reported, and a sample whose period
// was not lost only within skew + lag + 2 ticks before its deadline.
// Returns the tick where the stream stopped, at the first sample reported
// late.
static unsigned long long
ds_run_stream(unsigned long long start, unsigned int period, unsigned int ps,
              unsigned int skew, unsigned int lag, unsigned int *seed)
{
    unsigned int deadline = ds_first_deadline((unsigned int)((start - skew) >> 1) << 1, period, ps);
    // T3IF event k (from 1) is at first + (k-1)*period
    const unsigned long long first = start + period - ps + lag;
    unsigned long long cleared = start;  // Timer3 starts with T3IF clear
    unsigned long long events = 0;  // T3IF events up to cleared
    unsigned long long n;

    for (n = 0; ; n++) {
        unsigned long long due = first + (n + 1)*period;  // sample n's real deadline
        unsigned long long next = first + events*period;  // the next T3IF
        unsigned long long poll;
        unsigned long long seen;
        unsigned long long seen_events;
        unsigned int r;
        bool lost;
        bool late;

        *seed = *seed*1103515245u + 12345u;
        r = *seed >> 8;
        switch (r % 4) {
        case 0:
            poll = cleared;
            break;
        case 1:
            poll = cleared + r % period;
            break;
        case 2:
            poll = due + r % 7 - 3;
            break;
        default:
            poll = cleared + r % (3*period);
            break;
        }
        if (poll < cleared) {
            poll = cleared;
        }
        seen = poll > next ? poll : next;
        seen_events = (seen - first) / period + 1;
        lost = seen_events - events >= 2;
        late = ds_sample_late((unsigned int)(seen >> 1) << 1, deadline);

        snprintf(msg, sizeof(msg), "P %u ps %u skew %u lag %u seen %llu due %llu",
                 period, ps, skew, lag, seen, due);
        if (lost) {
            TEST_ASSERT_TRUE_MESSAGE(late, msg);
            ds_lost++;
        } else {
            TEST_ASSERT_TRUE_MESSAGE(! late || seen + skew + lag + 2 >= due, msg);
        }
        if (late) {
            return seen;
        }
        ds_on_time++;
        deadline += period;
        events = seen_events;
        cleared = seen;
    }
}

// every Timer3 period digital_stream can run, near and across the wrap of
// the bus tick count
static void
test_ds_sample_late_reports_every_lost_period(void)
{
    static const int us_list[] = { 1, 2, 7, 546, 547, 1000, 4370, 34953, 139808 };
    static const unsigned int skews[] = { 0, 1, 4 };
    static const unsigned int lags[] = { 0, 3 };
    unsigned int seed = 1;
    size_t i;
    size_t j;
    size_t k;
    size_t l;

    ds_on_time = 0;
    ds_lost = 0;
    for (i = 0; i < sizeof(us_list)/sizeof(us_list[0]); i++) {
        int tckps;
        int pr3;
        unsigned int ps;
        unsigned int period;

        TEST_ASSERT_TRUE(ds_timer_config(us_list[i], BUS_MHZ, &tckps, &pr3));
        ps = (unsigned int)timer_b_ratio((unsigned)tckps);
        period = (unsigned int)(pr3 + 1) * ps;
        for (j = 0; j < sizeof(skews)/sizeof(skews[0]); j++) {
            const unsigned long long bases[] = {
                // 300 periods below multiples of 2^32 and 2^33, never below 0
                1000, 0x300000000ull - 300ull*period, 0x400000000ull - 300ull*period - 1,
            };

            for (k = 0; k < sizeof(bases)/sizeof(bases[0]); k++) {
                for (l = 0; l < sizeof(lags)/sizeof(lags[0]); l++) {
                    unsigned long long t = bases[k];
                    int streams;

                    for (streams = 0; streams < 200; streams++) {
                        t = ds_run_stream(t, period, ps, skews[j], lags[l], &seed) + 7;
                    }
                }
            }
        }
    }
    // both outcomes were exercised
    TEST_ASSERT_GREATER_THAN_UINT(10000, ds_on_time);
    TEST_ASSERT_GREATER_THAN_UINT(1000, ds_lost);
}

// ---- digital_stream packets ---------------------------------------------

// nchans 1..9 with the default, max and max+1 samples per packet
static void
test_ds_packet_sizing(void)
{
    int nchans;
    int max;
    int bits;

    for (nchans = 1; nchans <= DS_CHANNELS; nchans++) {
        snprintf(msg, sizeof(msg), "nchans %d", nchans);
        max = ds_max_samples_per_packet(nchans);
        TEST_ASSERT_EQUAL_INT_MESSAGE(504 / nchans, max, msg);

        TEST_ASSERT_EQUAL_INT_MESSAGE(max * nchans, ds_packet_bits(nchans, 0), msg);
        bits = ds_packet_bits(nchans, max);
        TEST_ASSERT_EQUAL_INT_MESSAGE(max * nchans, bits, msg);
        TEST_ASSERT_LESS_OR_EQUAL_INT_MESSAGE(DS_PACKET_BYTES_MAX, (bits + 7) >> 3, msg);
        TEST_ASSERT_EQUAL_INT_MESSAGE(-1, ds_packet_bits(nchans, max + 1), msg);
        TEST_ASSERT_EQUAL_INT_MESSAGE(nchans, ds_packet_bits(nchans, 1), msg);
    }
    TEST_ASSERT_EQUAL_INT(-1, ds_packet_bits(1, 0x7fffffff));
}

static void
test_ds_channel_positions(void)
{
    int chan_pos[DS_CHANNELS];

    TEST_ASSERT_EQUAL_INT(9, ds_channel_positions(0x1ff, chan_pos));
    TEST_ASSERT_EQUAL_INT(0, chan_pos[0]);
    TEST_ASSERT_EQUAL_INT(8, chan_pos[8]);

    TEST_ASSERT_EQUAL_INT(3, ds_channel_positions(0x111, chan_pos));
    TEST_ASSERT_EQUAL_INT(0, chan_pos[0]);
    TEST_ASSERT_EQUAL_INT(4, chan_pos[1]);
    TEST_ASSERT_EQUAL_INT(8, chan_pos[2]);

    // bits above b8 are not channels
    TEST_ASSERT_EQUAL_INT(1, ds_channel_positions(0xe01, chan_pos));
    TEST_ASSERT_EQUAL_INT(0, chan_pos[0]);
}

// a full packet of every channel count fills exactly packet_bits bits and
// never touches the bytes past DS_PACKET_BYTES_MAX
static void
test_ds_pack_full_packet_no_overrun(void)
{
    // guard bytes catch writes past DS_PACKET_BYTES_MAX
    unsigned char buffer[DS_PACKET_BYTES_MAX + 4];
    int chan_pos[DS_CHANNELS];
    int nchans;
    int mask;
    int max;
    int bits;
    int bit_pos;
    int s;

    for (nchans = 1; nchans <= DS_CHANNELS; nchans++) {
        snprintf(msg, sizeof(msg), "nchans %d", nchans);
        mask = (1 << nchans) - 1;
        ds_channel_positions(mask, chan_pos);
        max = ds_max_samples_per_packet(nchans);
        bits = ds_packet_bits(nchans, max);

        memset(buffer, 0xa5, sizeof(buffer));
        bit_pos = 0;
        for (s = 0; s < max; s++) {
            bit_pos = ds_pack_sample(buffer, bit_pos, mask, chan_pos, nchans);
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(bits, bit_pos, msg);
        TEST_ASSERT_EACH_EQUAL_HEX8_MESSAGE(0xff, buffer, bits / 8, msg);
        TEST_ASSERT_EACH_EQUAL_HEX8_MESSAGE(0xa5, buffer + DS_PACKET_BYTES_MAX,
                                            sizeof(buffer) - DS_PACKET_BYTES_MAX, msg);
    }
}

// LSB-first, lowest selected channel first: channels b0, b4, b8
static void
test_ds_pack_bit_order(void)
{
    unsigned char buffer[DS_PACKET_BYTES_MAX];
    int chan_pos[DS_CHANNELS];
    int nchans;
    int bit_pos;

    memset(buffer, 0, sizeof(buffer));
    nchans = ds_channel_positions(0x111, chan_pos);
    bit_pos = 0;
    bit_pos = ds_pack_sample(buffer, bit_pos, 0x101, chan_pos, nchans);  // 1 0 1
    bit_pos = ds_pack_sample(buffer, bit_pos, 0x010, chan_pos, nchans);  // 0 1 0
    bit_pos = ds_pack_sample(buffer, bit_pos, 0x111, chan_pos, nchans);  // 1 1 1
    TEST_ASSERT_EQUAL_INT(9, bit_pos);
    TEST_ASSERT_EQUAL_HEX8(0xd5, buffer[0]);
    TEST_ASSERT_EQUAL_HEX8(1, buffer[1] & 1);
}

// a partial packet is zero-padded up to packet_bytes
static void
test_ds_pad_packet(void)
{
    unsigned char buffer[DS_PACKET_BYTES_MAX];

    memset(buffer, 0xff, sizeof(buffer));
    ds_pad_packet(buffer, 9, 4);
    TEST_ASSERT_EQUAL_HEX8(0xff, buffer[1]);
    TEST_ASSERT_EQUAL_HEX8(0, buffer[2]);
    TEST_ASSERT_EQUAL_HEX8(0, buffer[3]);
    TEST_ASSERT_EQUAL_HEX8(0xff, buffer[4]);
}

// ---- stream -------------------------------------------------------------

// Packs values with stream_pack_sample and returns the bytes produced.
static int
stream_pack_all(const int *values, int nvalues, unsigned int bitwidth,
                unsigned char *bytes)
{
    unsigned int leftover = 0;
    unsigned int leftover_bits = 0;
    unsigned char out[3];
    int nbytes;
    int n;
    int i;

    nbytes = 0;
    for (i = 0; i < nvalues; i++) {
        n = stream_pack_sample(&leftover, &leftover_bits, values[i], bitwidth, out);
        snprintf(msg, sizeof(msg), "bitwidth %u: leftover 0x%x/%u", bitwidth, leftover, leftover_bits);
        TEST_ASSERT_TRUE_MESSAGE(leftover_bits < 8 && leftover >> leftover_bits == 0, msg);
        memcpy(bytes + nbytes, out, (size_t)n);
        nbytes += n;
    }
    return nbytes;
}

static void
test_stream_samples_pending(void)
{
    // nothing pending when the DMA counter has not moved past sent
    TEST_ASSERT_FALSE(stream_samples_pending(0, 0));
    TEST_ASSERT_TRUE(stream_samples_pending(5, 0));
    TEST_ASSERT_FALSE(stream_samples_pending(5, 5));
    TEST_ASSERT_FALSE(stream_samples_pending(5, 10));

    // counters past INT_MAX (where the old signed counters went negative and
    // halted the stream) and across the unsigned wrap at UINT_MAX
    TEST_ASSERT_TRUE(stream_samples_pending(0x80000000u, 0x7ffffff0u));
    TEST_ASSERT_TRUE(stream_samples_pending(0x80000010u, 0x80000000u));
    TEST_ASSERT_FALSE(stream_samples_pending(0x80000000u, 0x80000000u));
    TEST_ASSERT_TRUE(stream_samples_pending(0x00000010u, 0xfffffff0u));
    TEST_ASSERT_FALSE(stream_samples_pending(0xfffffff0u, 0x00000010u));
}

static void
test_stream_overrun(void)
{
    // the oldest sample still in the ring is filled - RING; one group further
    // back has been overwritten
    TEST_ASSERT_FALSE(stream_overrun(0, 0, RING));
    TEST_ASSERT_FALSE(stream_overrun(RING - INTERLEAVE, 0, RING));
    TEST_ASSERT_FALSE(stream_overrun(RING, 0, RING));
    TEST_ASSERT_TRUE(stream_overrun(RING + INTERLEAVE, 0, RING));
    TEST_ASSERT_TRUE(stream_overrun(2*RING, 0, RING));

    // counters past INT_MAX and across the unsigned wrap at UINT_MAX
    TEST_ASSERT_FALSE(stream_overrun(0x80000000u + RING, 0x80000000u, RING));
    TEST_ASSERT_TRUE(stream_overrun(0x80000000u + RING + INTERLEAVE, 0x80000000u, RING));
    TEST_ASSERT_FALSE(stream_overrun(RING - 0x10u, 0xfffffff0u, RING));
    TEST_ASSERT_TRUE(stream_overrun(RING - 0x10u + INTERLEAVE, 0xfffffff0u, RING));
}

// a fake adc ring and dma isr for stream_read_group: the isr copies one
// chunk of samples valued 999 into the ring and advances the counter, as
// scope_isr does
static short fake_ring[RING];
static unsigned int fake_filled;
static bool fake_isr_pending;  // the isr runs right after the next counter read

static void
fake_isr(void)
{
    unsigned int o = fake_filled % RING;

    for (unsigned int i = 0; i < ADC_CHUNK_SAMPLES; i++) {
        fake_ring[o + i] = 999;
    }
    fake_filled += ADC_CHUNK_SAMPLES;
}

static unsigned int
fake_get_current(void)
{
    unsigned int filled = fake_filled;

    if (fake_isr_pending) {
        fake_isr_pending = false;
        fake_isr();
    }
    return filled;
}

// sample s of the stream holds s % 100; the ring holds [filled - RING, filled)
static void
fake_stream_start(unsigned int filled)
{
    for (unsigned int s = filled - RING; s != filled; s++) {
        fake_ring[s % RING] = (short)(s % 100);
    }
    fake_filled = filled;
    fake_isr_pending = false;
}

static void
test_stream_read_group(void)
{
    const unsigned int filled = 3*RING;
    const unsigned int oldest = filled - RING;
    int v = -1;

    // the oldest group is intact; only `averaging` samples are summed
    fake_stream_start(filled);
    TEST_ASSERT_TRUE(stream_read_group(fake_ring + oldest % RING, 5, oldest, RING, fake_get_current, &v));
    TEST_ASSERT_EQUAL_INT(0+1+2+3+4, v);
    TEST_ASSERT_TRUE(stream_read_group(fake_ring + oldest % RING, 2, oldest, RING, fake_get_current, &v));
    TEST_ASSERT_EQUAL_INT(0+1, v);

    // the isr overwrites the group right after the counter is read: the
    // counter must be read after the group, so the samples read are the
    // original ones (reading it first would sum the overwritten 999s)
    fake_stream_start(filled);
    fake_isr_pending = true;
    TEST_ASSERT_TRUE(stream_read_group(fake_ring + oldest % RING, 5, oldest, RING, fake_get_current, &v));
    TEST_ASSERT_EQUAL_INT(0+1+2+3+4, v);

    // the isr overwrote the group before the counter read (during or before
    // the group read): reported
    fake_stream_start(filled);
    fake_isr();
    TEST_ASSERT_FALSE(stream_read_group(fake_ring + oldest % RING, 5, oldest, RING, fake_get_current, &v));

    // ... while the next chunk's oldest group is still intact
    TEST_ASSERT_TRUE(stream_read_group(fake_ring + (oldest + ADC_CHUNK_SAMPLES) % RING, 5,
                                       oldest + ADC_CHUNK_SAMPLES, RING, fake_get_current, &v));
    TEST_ASSERT_EQUAL_INT((int)(5*((oldest + ADC_CHUNK_SAMPLES) % 100) + 0+1+2+3+4), v);

    // one group older than the ring holds
    fake_stream_start(filled);
    TEST_ASSERT_FALSE(stream_read_group(fake_ring + (oldest - INTERLEAVE) % RING, 5,
                                        oldest - INTERLEAVE, RING, fake_get_current, &v));
}

static void
test_stream_bits_per_sample(void)
{
    TEST_ASSERT_EQUAL_UINT(12, stream_bits_per_sample(1));
    TEST_ASSERT_EQUAL_UINT(13, stream_bits_per_sample(2));
    TEST_ASSERT_EQUAL_UINT(14, stream_bits_per_sample(3));
    TEST_ASSERT_EQUAL_UINT(14, stream_bits_per_sample(4));
    TEST_ASSERT_EQUAL_UINT(15, stream_bits_per_sample(5));
}

// averaging 1..5 against bitwidth 1 and 16
static void
test_stream_scale_sample(void)
{
    unsigned int averaging;
    unsigned int bits;
    int v;

    for (averaging = 1; averaging <= 5; averaging++) {
        snprintf(msg, sizeof(msg), "averaging %u", averaging);
        bits = stream_bits_per_sample(averaging);

        // the sum of `averaging` 12-bit samples fits bits_per_sample
        TEST_ASSERT_LESS_THAN_INT_MESSAGE(1 << bits, (int)(averaging * 4095), msg);

        // widening is exact, so full scale stays in 16 bits
        v = stream_scale_sample((int)(averaging * 4095), bits, 16);
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)(averaging * 4095) << (16 - bits), v, msg);
        TEST_ASSERT_LESS_THAN_INT_MESSAGE(0x10000, v, msg);

        // narrowing to 1 bit rounds to nearest
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, stream_scale_sample(0, bits, 1), msg);
        TEST_ASSERT_EQUAL_INT_MESSAGE(1, stream_scale_sample((1 << (bits - 1)) - 1, bits, 1), msg);
        TEST_ASSERT_EQUAL_INT_MESSAGE(0, stream_scale_sample((1 << (bits - 2)) - 1, bits, 1), msg);
    }
    TEST_ASSERT_EQUAL_INT(4095, stream_scale_sample(4095, 12, 12));
}

// narrowing saturates at the bitwidth maximum instead of rounding the top
// readings up to 1 << bitwidth, whose low bitwidth bits are 0 and whose
// carry would spill into the next packed sample
static void
test_stream_scale_sample_saturates(void)
{
    unsigned int averaging;
    unsigned int bitwidth;
    unsigned int bits;
    int max;
    unsigned char bytes[8];
    int values[3];

    for (averaging = 1; averaging <= 5; averaging++) {
        bits = stream_bits_per_sample(averaging);
        for (bitwidth = 1; bitwidth < bits; bitwidth++) {
            snprintf(msg, sizeof(msg), "averaging %u bitwidth %u", averaging, bitwidth);
            max = (1 << bitwidth) - 1;
            TEST_ASSERT_LESS_OR_EQUAL_INT_MESSAGE(max, stream_scale_sample((int)(averaging * 4095), bits, bitwidth), msg);
            TEST_ASSERT_EQUAL_INT_MESSAGE(max, stream_scale_sample((1 << bits) - 1, bits, bitwidth), msg);
        }
    }
    TEST_ASSERT_EQUAL_INT(255, stream_scale_sample(4095, 12, 8));
    TEST_ASSERT_EQUAL_INT(255, stream_scale_sample(4088, 12, 8));
    TEST_ASSERT_EQUAL_INT(255, stream_scale_sample(4087, 12, 8));
    TEST_ASSERT_EQUAL_INT(1023, stream_scale_sample(16380, 14, 10));

    // on the wire: a full-scale reading followed by two zeros, averaging 1,
    // bitwidth 8 -> ff 00 00 (not 00 01 00)
    {
        static const unsigned char expected[] = { 0xff, 0x00, 0x00 };
        values[0] = stream_scale_sample(4095, 12, 8);
        values[1] = stream_scale_sample(0, 12, 8);
        values[2] = stream_scale_sample(0, 12, 8);
        TEST_ASSERT_EQUAL_INT(3, stream_pack_all(values, 3, 8, bytes));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, bytes, 3);
    }
}

static void
test_stream_pack_layouts(void)
{
    unsigned char bytes[32];
    int values[8];
    int i;

    // bitwidth 1: eight samples per byte, LSB-first
    for (i = 0; i < 8; i++) {
        values[i] = (0xb2 >> i) & 1;
    }
    TEST_ASSERT_EQUAL_INT(1, stream_pack_all(values, 8, 1, bytes));
    TEST_ASSERT_EQUAL_HEX8(0xb2, bytes[0]);

    // bitwidth 16: two bytes per sample, little-endian
    {
        static const unsigned char expected[] = { 0x34, 0x12, 0xdc, 0xfe };
        values[0] = 0x1234;
        values[1] = 0xfedc;
        TEST_ASSERT_EQUAL_INT(4, stream_pack_all(values, 2, 16, bytes));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, bytes, 4);
    }

    // bitwidth 12 straddles bytes: 0xabc, 0x123 -> bc 3a 12
    {
        static const unsigned char expected[] = { 0xbc, 0x3a, 0x12 };
        values[0] = 0xabc;
        values[1] = 0x123;
        TEST_ASSERT_EQUAL_INT(3, stream_pack_all(values, 2, 12, bytes));
        TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, bytes, 3);
    }
}

// every bitwidth: 8 full-scale samples produce bitwidth 0xff bytes
static void
test_stream_pack_every_bitwidth_full_scale(void)
{
    unsigned char bytes[32];
    int values[8];
    unsigned int bitwidth;
    int nbytes;
    int i;

    for (bitwidth = 1; bitwidth <= 16; bitwidth++) {
        snprintf(msg, sizeof(msg), "bitwidth %u", bitwidth);
        for (i = 0; i < 8; i++) {
            values[i] = 0xffff >> (16 - bitwidth);
        }
        nbytes = stream_pack_all(values, 8, bitwidth, bytes);
        TEST_ASSERT_EQUAL_INT_MESSAGE((int)bitwidth, nbytes, msg);
        TEST_ASSERT_EACH_EQUAL_HEX8_MESSAGE(0xff, bytes, nbytes, msg);
    }
}

int
main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_timer_b_tckps);
    RUN_TEST(test_scope_max_interval);
    RUN_TEST(test_scope_every_accepted_interval_fits_pr3);
    RUN_TEST(test_scope_interval_limits);
    RUN_TEST(test_scope_prescaler_switch);
    RUN_TEST(test_scope_samples_taken);
    RUN_TEST(test_scope_find_edges);
    RUN_TEST(test_scope_find_edge_bounds);
    RUN_TEST(test_scope_same_epoch);
    RUN_TEST(test_scope_keep_recent);
    RUN_TEST(test_scope_digital_watch);
    RUN_TEST(test_scope_analog_held);
    RUN_TEST(test_scope_analog_held_lands_in_level);
    RUN_TEST(test_ds_timer_limits);
    RUN_TEST(test_ds_timer_every_period_smallest_prescaler);
    RUN_TEST(test_ds_sample_late);
    RUN_TEST(test_ds_sample_late_reports_every_lost_period);
    RUN_TEST(test_ds_packet_sizing);
    RUN_TEST(test_ds_channel_positions);
    RUN_TEST(test_ds_pack_full_packet_no_overrun);
    RUN_TEST(test_ds_pack_bit_order);
    RUN_TEST(test_ds_pad_packet);
    RUN_TEST(test_stream_samples_pending);
    RUN_TEST(test_stream_overrun);
    RUN_TEST(test_stream_read_group);
    RUN_TEST(test_stream_bits_per_sample);
    RUN_TEST(test_stream_scale_sample);
    RUN_TEST(test_stream_scale_sample_saturates);
    RUN_TEST(test_stream_pack_layouts);
    RUN_TEST(test_stream_pack_every_bitwidth_full_scale);
    return UNITY_END();
}

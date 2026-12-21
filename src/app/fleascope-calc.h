// Pure Flea-Scope computations: timer periods, packet sizing and bit packing
// for the scope, stream and digital_stream commands.
//
// No SFR access and no I/O, so test/unit/test_fleascope_calc.c can compile this
// header with a host compiler (make unit-test).  Keep it that way.
//
// Requires MSPS and INTERLEAVE (fleascope-hal.h) and assert().

#ifndef FLEASCOPE_CALC_H
#define FLEASCOPE_CALC_H

// ---------------------------------------------------------------- timers

// Type B timer prescale ratio for TCKPS code tckps: TCKPS 0..7 ->
// 1:1,2,4,8,16,32,64,256.  Asserts tckps <= 7.
static inline int
timer_b_ratio(unsigned tckps)
{
    assert(tckps <= 7U);
    return (tckps == 7U) ? 256 : 1 << tckps;
}

// Type B timer TCKPS code for prescale ratio ps, the inverse of
// timer_b_ratio.  Asserts ps is one of the Type B ratios.
static inline unsigned
timer_b_tckps(int ps)
{
    unsigned tckps;

    for (tckps = 0; tckps <= 7U; tckps++) {
        if (timer_b_ratio(tckps) == ps) {
            return tckps;
        }
    }
    assert(false);
    return 0;
}

// ---------------------------------------------------------------- scope

// Largest scope sample interval whose 1:16 Timer3 count fits the 16-bit
// PR3 (31457 at 120 MHz).
static inline int
scope_max_interval(int bus_mhz)
{
    return ((0x10000*MSPS - MSPS/2)*16 - 1) / (bus_mhz*INTERLEAVE);
}

// Timer3 count (PR3 + 1) for scope sample interval number1 (>= 1), with the
// prescaler stored in *ps (1 or 16).  Returns -1 if number1 exceeds
// scope_max_interval(bus_mhz).
static inline int
scope_timer_count(int number1, int bus_mhz, int *ps)
{
    if (number1 > scope_max_interval(bus_mhz)) {
        return -1;
    }

    // set TMR3 to 3.6 MHz divided by horizontal scale
    if (number1 > 1000) {
        *ps = 16;
    } else {
        *ps = 1;
    }
    return (int)(((unsigned int)bus_mhz*(unsigned int)number1*INTERLEAVE / (unsigned int)*ps + MSPS/2)/MSPS);  // 1:ps prescale
}

// Samples taken since the capture started.  `copied` is scope_isr's counter
// (whole adc chunks); `periods` is the lane 4 DMA pointer in samples, i.e. the
// Timer3 periods taken modulo the lane length (ring/INTERLEAVE).  Fewer than
// `ring` samples are ever taken but not yet copied.
static inline int
scope_samples_taken(int copied, int periods, int ring)
{
    return copied + (INTERLEAVE*periods - copied%ring + ring) % ring;
}

// Sample positions held across a `current` rebase (by `rebase`, a multiple of
// the ring) are off by `rebase`; this returns x in the same epoch as ref.
// Ring indices are unaffected by rebasing.
static inline int
scope_same_epoch(int x, int ref, int rebase)
{
    if (x - ref > rebase/2) {
        return x - rebase;
    }
    if (ref - x > rebase/2) {
        return x + rebase;
    }
    return x;
}

// A lower bound x for a search, held while polling an unbounded wait: mapped
// into the epoch of the newest position `now`, and moved up to `now - keep`
// if older, as no event noticed after this poll can lie before that.  Called
// on every poll, this keeps x close enough to `now` for scope_same_epoch().
static inline int
scope_keep_recent(int x, int now, int keep, int rebase)
{
    x = scope_same_epoch(x, now, rebase);
    return now - x > keep ? now - keep : x;
}

// Triggers are located in the recorded data, as the poll loop notices them
// late.  Both searches return the oldest sample s in (lo, hi] whose condition
// is `to` while sample s-1's is not, or -1 if there is none: comparator and
// change notification latch the first event after arming.  Absolute sample s
// is at s % ring in the adc ring and at bits[(s % INTERLEAVE)*lane + (s /
// INTERLEAVE) % lane] in the INTERLEAVE digital lanes of length lane.  Ring
// indices are stepped rather than divided per sample: the search runs while
// sampling overwrites the ring.

// Condition adc[s] >= threshold.
static inline int
scope_find_analog_first(const short *adc, int ring, int lo, int hi, int threshold, bool to)
{
    int s;
    int o;
    bool now;
    bool before;

    o = lo % ring;
    before = adc[o] >= threshold;
    for (s = lo+1; s <= hi; s++) {
        o = o < ring-1 ? o+1 : 0;
        now = adc[o] >= threshold;
        if (now == to && before != to) {
            return s;
        }
        before = now;
    }
    return -1;
}

// Condition (bits[s] & mask) == value.  This steps a pointer instead of
// indexing.
static inline int
scope_find_digital_edge(const short *bits, int lane, int hi, int lo, int value, int mask, bool to)
{
    int s;
    int l;
    const short *p;
    const short *end;
    bool now;
    bool before;

    l = lo % INTERLEAVE;
    p = bits + l*lane + (lo / INTERLEAVE) % lane;
    end = bits + lane;  // one past the last sample of lane 0
    before = (*p & mask) == value;
    for (s = lo+1; s <= hi; s++) {
        if (l < INTERLEAVE-1) {
            l++;
            p += lane;
        } else {
            l = 0;
            p -= (INTERLEAVE-1)*lane - 1;
            if (p == end) {
                p = bits;
            }
        }
        now = (*p & mask) == value;
        if (now == to && before != to) {
            return s;
        }
        before = now;
    }
    return -1;
}

// The recorded PORTB sample s.
static inline int
scope_digital_sample(const short *bits, int lane, int s)
{
    return bits[(s % INTERLEAVE)*lane + (s / INTERLEAVE) % lane];
}

// The comparator reported the analog level (adc >= threshold) held when
// armed; `armed` is the last sample recorded before that check, `detected`
// the detection position read after it.  The decision and the trigger
// position must come from the same recorded sample: deciding from the live
// comparator but placing the trigger at the later detection position put the
// window outside the level when the input changed in between.  Returns armed
// if the recorded data agree; otherwise the input rose after armed, and the
// first rising crossing up to detected+INTERLEAVE-1 is returned, or detected
// if there is none.
static inline int
scope_analog_held(const short *adc, int ring, int armed, int detected, int threshold)
{
    int s;

    if (adc[armed % ring] >= threshold) {
        return armed;
    }
    s = scope_find_analog_first(adc, ring, armed, detected+INTERLEAVE-1, threshold, true);
    return s < 0 ? detected : s;
}

// Which change notification edges to latch for the digital trigger condition
// (x & mask) == value, given the recorded sample x where we start watching.
// While the condition is false it can only become true when a mismatching pin
// moves to its value, so one mismatching pin, the blocker, is watched for its
// edge towards it; changes of the other pins cannot complete the match.  A
// blocker other than the `previous` one is preferred, so a busy pin that keeps
// failing to complete the match is not watched again.  While the condition is
// true, every masked pin is watched for its edge away from its value.  Returns
// the watched pins; *rising and *falling get the pins for CNENB and CNNEB.
static inline int
scope_digital_watch(int x, int value, int mask, int previous, int *rising, int *falling)
{
    int pins;

    if ((x & mask) == value) {
        *rising = mask & ~value;
        *falling = mask & value;
    } else {
        pins = (x ^ value) & mask;
        if (pins & ~previous) {
            pins &= ~previous;
        }
        pins ^= pins & (pins - 1);  // keep the lowest one
        *rising = pins & value;
        *falling = pins & ~value;
    }
    return *rising | *falling;
}

// --------------------------------------------------------------- stream

// True when the DMA sample counter `filled` is ahead of `sent`.  Both are
// free-running unsigned counters that pass INT_MAX and wrap at UINT_MAX
// during long streams; the signed difference keeps the comparison valid.
static inline int
stream_samples_pending(unsigned int filled, unsigned int sent)
{
    return (int)(filled - sent) > 0;
}

// True when the stream has fallen more than a ring behind the DMA: the slot
// of sample `sent` in the ring of `length` samples holds sample sent+length
// once the DMA sample counter `filled` has passed it, so what is there now is
// not sample `sent`.  filled - sent == length is the oldest sample still in
// the ring.  Wrap-safe for filled at or past sent, like
// stream_samples_pending.
static inline int
stream_overrun(unsigned int filled, unsigned int sent, unsigned int length)
{
    return filled - sent > length;
}

// One output sample's read: sums the first `averaging` adc samples of the
// group at ring position `sent` (group points at its slot) into *v, then
// reads the DMA sample counter with filled() and returns false if the DMA
// lapped the group (stream_overrun).  The counter is read after the group,
// and the dma isr copies whole groups before advancing it, so a lap before or
// during the read is caught; *v is only valid when this returns true.
static inline int
stream_read_group(const short *group, unsigned int averaging, unsigned int sent,
                  unsigned int length, unsigned int (*filled)(void), int *v)
{
    int sum = group[0];

    for (unsigned int i = 1; i < averaging; i++) {
        sum += group[i];
    }
    *v = sum;
    return ! stream_overrun(filled(), sent, length);
}

// Bits needed to hold the sum of `averaging` 12-bit ADC samples.
static inline unsigned int
stream_bits_per_sample(unsigned int averaging)
{
    if (averaging == 1) {
        return 12;
    } else if (averaging == 2) {
        return 13;
    } else if (averaging <= 4) {
        return 14;
    } else {
        return 15;
    }
}

// Rescales the averaged sum v from bits_per_sample to bitwidth bits,
// rounding to nearest when dropping bits.  Rounding saturates at
// (1 << bitwidth) - 1: the top readings would otherwise round up to
// 1 << bitwidth, which does not fit in bitwidth bits.
static inline int
stream_scale_sample(int v, unsigned int bits_per_sample, unsigned int bitwidth)
{
    int bits_to_shift = (int)(bits_per_sample - bitwidth);
    int max = (1 << bitwidth) - 1;

    if (bits_to_shift > 0) {
        v = (v + (1 << (bits_to_shift -1))) >> bits_to_shift;
        return v > max ? max : v;
    } else {
        return v << (-bits_to_shift);
    }
}

// Appends the bitwidth-bit value v to the LSB-first bit stream held in
// *leftover / *leftover_bits and moves every completed byte to out.
// Returns the number of bytes written to out (at most 3).
static inline int
stream_pack_sample(unsigned int *leftover, unsigned int *leftover_bits,
                   int v, unsigned int bitwidth, unsigned char out[3])
{
    int n;

    *leftover = *leftover | ((unsigned int)v << *leftover_bits);
    *leftover_bits += bitwidth;

    n = 0;
    while (*leftover_bits >= 8) {
        out[n++] = *leftover & 0xFF;
        *leftover >>= 8;
        *leftover_bits -= 8;
    }
    return n;
}

// ------------------------------------------------------- digital_stream

#define DS_PACKET_BYTES_MAX  63  // largest digital_stream packet; not aligned with USB packets
#define DS_CHANNELS  9  // virtual digital channels b0-b8

// Largest us_per_sample Timer3 can reach with its 1:256 prescaler
// (139808 at 120 MHz).
static inline int
ds_max_us_per_sample(int bus_mhz)
{
    return 65535 * 256 / bus_mhz;
}

// Timer3 setup for sampling every us_per_sample (>= 1) microseconds.
// Returns false if the period is unreachable (us_per_sample above
// ds_max_us_per_sample), otherwise true with *tckps and *pr3 set to the
// T3CON prescaler code and the PR3 value.
static inline bool
ds_timer_config(int us_per_sample, int bus_mhz, int *tckps, int *pr3)
{
    int ps;
    int t;

    // Reject periods the timer cannot reach even with the 1:256 prescaler.
    // This limit (65535 * 256 / bus_mhz) is far below INT_MAX / bus_mhz, so
    // it also keeps the multiplication below from overflowing.
    if (us_per_sample > ds_max_us_per_sample(bus_mhz)) {
        return false;
    }
    t = us_per_sample * bus_mhz;

    // Pick the smallest Type B prescaler that fits PR3; the guard above
    // ensures 1:256 does.
    *tckps = 0;
    ps = 1;
    while (t / ps > 65535) {
        (*tckps)++;
        ps = timer_b_ratio((unsigned)*tckps);
    }
    *pr3 = t / ps - 1;
    return true;
}

// digital_stream takes one sample per Timer3 period, when it sees T3IF, which
// Timer3 sets at the end of each period.  A period that ends while the stream
// is still busy with the previous sample (sending its packet) leaves T3IF
// set, and its sample is taken late, as soon as the stream polls again.  T3IF
// latches only once, though: if a second period ends before the stream
// clears it, a period has gone by without a sample, and the samples that
// follow are a period off.  With Timer3 started at bus tick `start`, a
// period of `period` bus ticks and a prescale of `ps`, T3IF is set when TMR3
// matches PR3 (FRM DS60001105G 14.3.3), a prescaled tick before the period
// ends: for sample n (from 0) at start + (n+1)*period - ps, plus a few ticks
// of event latency.  The stream must see and clear it before T3IF for the
// next sample, the sample's deadline.  This returns sample 0's deadline, one
// tick earlier still for the core timer's 2-tick resolution of `now`; each
// later sample's is one period after the one before.  A `start` read before
// Timer3 started, and the event latency, move every deadline earlier than
// the real one, so ds_sample_late() then reports every lost period, plus
// samples seen that close before their deadline.
static inline unsigned int
ds_first_deadline(unsigned int start, unsigned int period, unsigned int ps)
{
    return start + 2*period - ps - 1;
}

// True when the stream saw T3IF for a sample at bus tick `now`, at or after
// the sample's `deadline` (ds_first_deadline): a period went by without a
// sample.  Wrap-safe while now is within 2^31 bus ticks (17.9 s at 120 MHz)
// of deadline.
static inline bool
ds_sample_late(unsigned int now, unsigned int deadline)
{
    return (int)(now - deadline) >= 0;
}

// Stores the virtual channel numbers selected by channel_mask, lowest
// first, in chan_pos and returns how many there are.
static inline int
ds_channel_positions(int channel_mask, int chan_pos[DS_CHANNELS])
{
    int nchans;
    int i;

    nchans = 0;
    for (i = 0; i < DS_CHANNELS; i++) {
        if (channel_mask & (1 << i)) {
            chan_pos[nchans++] = i;
        }
    }
    return nchans;
}

// Most samples of nchans (>= 1) channels that fit one packet.
static inline int
ds_max_samples_per_packet(int nchans)
{
    return (DS_PACKET_BYTES_MAX * 8) / nchans;
}

// Bits per packet for n_samples_per_packet samples of nchans (>= 1)
// channels; n_samples_per_packet <= 0 selects ds_max_samples_per_packet.
// Returns -1 if the packet would not fit DS_PACKET_BYTES_MAX bytes.
static inline int
ds_packet_bits(int nchans, int n_samples_per_packet)
{
    if (n_samples_per_packet <= 0) {
        n_samples_per_packet = ds_max_samples_per_packet(nchans);
    }
    if (n_samples_per_packet > ds_max_samples_per_packet(nchans)) {
        return -1;
    }
    return n_samples_per_packet * nchans;
}

// Appends the bits of vbits at chan_pos[0..nchans-1] to buffer, LSB-first
// starting at bit bit_pos, and returns the new bit position.
static inline int
ds_pack_sample(unsigned char *buffer, int bit_pos, int vbits,
               const int *chan_pos, int nchans)
{
    int i;
    int bit;
    int byte_idx;
    int bit_idx;

    for (i = 0; i < nchans; i++) {
        bit      = (vbits >> chan_pos[i]) & 1;
        byte_idx = bit_pos >> 3;
        bit_idx  = bit_pos & 7;

        if (bit_idx == 0) {
            buffer[byte_idx] = 0;
        }
        buffer[byte_idx] |= (unsigned char)(bit << bit_idx);

        bit_pos++;
    }
    return bit_pos;
}

// Zero-pads a partial packet holding bit_pos bits up to packet_bytes.
static inline void
ds_pad_packet(unsigned char *buffer, int bit_pos, int packet_bytes)
{
    int i;

    for (i = (bit_pos + 7) >> 3; i < packet_bytes; i++) {
        buffer[i] = 0;
    }
}

#endif  // FLEASCOPE_CALC_H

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

// --------------------------------------------------------------- stream

// True when the DMA sample counter `filled` is ahead of `sent`.  Both are
// free-running unsigned counters that pass INT_MAX and wrap at UINT_MAX
// during long streams; the signed difference keeps the comparison valid.
static inline int
stream_samples_pending(unsigned int filled, unsigned int sent)
{
    return (int)(filled - sent) > 0;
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

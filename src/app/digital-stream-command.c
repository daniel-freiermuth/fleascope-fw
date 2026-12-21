// SPDX-License-Identifier: Parity-7.0.0
#include "main.h"
#include "fleascope-calc.h"


// Command: digital_stream 0x<mask> <us_per_sample> <n_samples_per_packet>
//
// Samples the N = popcount(channel_mask) virtual digital channels (b0-b8,
// mapped from PORTB) and streams binary packets over USB.
//
// Packet size is pre-negotiated: every packet contains exactly
// n_samples_per_packet complete samples packed LSB-first, lowest virtual
// channel first, into ceil(n_samples_per_packet * N / 8) bytes.
// No inline header — the host knows the size from the command parameters.
//
// The host chooses n_samples_per_packet to balance throughput vs latency:
//   max rate  → floor(63 * 8 / N)  samples  (the largest packet, 63 bytes)
//   slow rate → ~50 ms worth of samples      (keeps the host read responsive)
//
// If a Timer3 period goes by without its sample (a packet send blocked for
// longer than a period, see ds_first_deadline), or cdcacm drops a packet
// after a second without a reader, the stream stops sending instead, after
// the last valid sample, and prints "overrun" before the prompt that follows
// the host's Ctrl-C.
//
// Physical-to-virtual bit mapping (same as scope-command):
//   virt:  b8    b7    b6    b5    b4    b3    b2    b1    b0
//   phys: rb15  rb14  rb13  rb12  rb11  rb10   rb6   rb5   rb4

// turn both indicator pins off (main() lights them at boot)
static void
indicator_pins_off(void)
{
    set_capturing_pin(false);
    set_waiting_pin(false);
}

// Configures Timer3 for a period of us_per_sample, stopped and with T3IF
// clear; digital_stream_data() starts it.  Returns false (after the error
// message) if the period is unreachable, otherwise true with *period the
// Timer3 period and *ps its prescale, both in bus clock ticks.
static bool
setup_timer_digital_stream(int us_per_sample, uint *period, uint *ps)
{
    int bus_mhz;
    int tckps;
    int pr3;

    bus_mhz = (int)(bus_frequency / 1000000);

    if (! ds_timer_config(us_per_sample, bus_mhz, &tckps, &pr3)) {
        printf("us_per_sample too large (max %d)\n", ds_max_us_per_sample(bus_mhz));
        return false;
    }

    stop_T3();
    TMR3 = 0;  // also clears the prescaler
    PR3 = (uint32)pr3;
    T3CON = (uint32)tckps << _T3CON_TCKPS_POSITION;

    IFS0bits.T3IF = 0;
    *ps = (uint)timer_b_ratio((unsigned)tckps);
    *period = (uint)(pr3 + 1) * *ps;
    return true;
}

// The bus clock tick count, modulo 2^32: the core timer counts at half
// SYSCLK, which is bus_frequency here (PBxDIV = 1).
static uint
bus_ticks(void)
{
    return _CP0_GET_COUNT() << 1;
}

// Streams until Ctrl-C, sampling every `period` bus clock ticks with Timer3
// (configured by setup_timer_digital_stream, prescale `ps`) or, with period
// 0, as fast as it can.  Returns true when it stopped early on an overrun: a
// Timer3 period went by without its sample, or cdcacm dropped a packet after
// a second without a reader.  Every sample the host got before that is
// valid, one per period, and none follows.
static bool
digital_stream_data(int channel_mask, uint period, uint ps,
                    int packet_bits, int packet_bytes)
{
    int nchans;
    int chan_pos[DS_CHANNELS];
    int bit_pos;
    int vbits;
    byte buffer[DS_PACKET_BYTES_MAX];
    const uint32 dropped = cdcacm_dropped();
    uint deadline;  // see T3IF for the next sample before this bus tick
    bool overrun;
    int x;

    nchans = ds_channel_positions(channel_mask, chan_pos);

    bit_pos = 0;
    overrun = false;
    deadline = 0;

    if (period) {
        // no interrupt between the two, which would move every deadline
        // earlier by its run time
        x = splx(7);
        deadline = ds_first_deadline(bus_ticks(), period, ps);
        start_T3();
        splx(x);
    }

    while (run_stop) {
        if (period) {
            // If T3IF is already set the timer fired during the last flush —
            // that sample is taken now, late, rather than a period later.
            // T3IF latches once, though: if it fired twice, a period went by
            // without its sample, and this one would be sent as if it were
            // the next.  A period that ends between the check and the clear
            // makes the next sample a period late, which is caught then.
            while (!IFS0bits.T3IF && run_stop) {}
            if (ds_sample_late(bus_ticks(), deadline)) {
                overrun = true;
                break;
            }
            deadline += period;
            IFS0bits.T3IF = 0;
        }

        vbits = ptovbits((int)PORTB) & channel_mask;

        bit_pos = ds_pack_sample(buffer, bit_pos, vbits, chan_pos, nchans);

        if (bit_pos >= packet_bits) {
            printf_write((char *)buffer, packet_bytes);
            bit_pos = 0;
            if (cdcacm_dropped() != dropped) {
                return true;
            }
        }
    }

    // Flush any partial packet on stop (zero-pad to packet_bytes); on a late
    // sample, it holds the valid samples before it.
    if (bit_pos > 0) {
        ds_pad_packet(buffer, bit_pos, packet_bytes);
        printf_write((char *)buffer, packet_bytes);
        if (cdcacm_dropped() != dropped) {
            overrun = true;
        }
    }

    return overrun;
}

// Entrypoint
void
digital_stream(int channel_mask, int us_per_sample, int n_samples_per_packet)
{
    uint period;  // Timer3 period in bus clock ticks; 0: free-run
    uint ps;  // its prescale, in bus clock ticks
    int chan_pos[DS_CHANNELS];
    int nchans;
    int packet_bits;
    int packet_bytes;
    bool overrun;

    nchans = ds_channel_positions(channel_mask, chan_pos);

    // A missing n_samples_per_packet (<= 0) defaults to the maximum that fits
    // in the 63-byte packet buffer (DS_PACKET_BYTES_MAX); larger values are
    // rejected.
    packet_bits = ds_packet_bits(nchans, n_samples_per_packet);
    if (packet_bits < 0) {
        printf("n_samples_per_packet too large (max %d)\n", ds_max_samples_per_packet(nchans));
        return;
    }
    packet_bytes = (packet_bits + 7) >> 3;

    indicator_pins_off();

    period = 0;  // us_per_sample 0: free-run
    ps = 1;
    if (us_per_sample > 0 && ! setup_timer_digital_stream(us_per_sample, &period, &ps)) {
        return;
    }

    capture_begin();

    set_capturing_pin(true);

    overrun = digital_stream_data(channel_mask, period, ps, packet_bits, packet_bytes);

    if (period) {
        stop_T3();
    }

    // the reply ends after the host's Ctrl-C, overrun or not, as for stream:
    // that OUT packet also ends cdcacm's discard if the host stopped reading
    // for over a second, so the overrun line and the prompt are not dropped
    while (run_stop) {
        // the usb isr clears run_stop on Ctrl-C
    }

    if (overrun) {
        printf("overrun\n");
    }

    terminal_command_discard(false);

    indicator_pins_off();
}

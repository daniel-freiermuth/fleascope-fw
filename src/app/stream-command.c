#include "main.h"
#include "fleascope-calc.h"


// Command: stream [<timer_period_ticks> [<averaging> [<bitwidth>]]]
//
//   timer_period_ticks  2..65535, default 2333 (~51 kHz). Written to PR3 as
//                       period-1, so Timer3 (1:1 prescale, bus clock) fires
//                       once every timer_period_ticks bus-clock ticks.
//   averaging           1..5, default 1. Number of the 5 interleaved ADC
//                       samples per timer period that are summed per output
//                       sample; the remaining 5-averaging are dropped.
//   bitwidth            1..16, default 16. Bits emitted per output sample.
//
// Streams analog samples until run_stop is cleared. One output sample is
// produced per timer period, i.e. bus_clock / timer_period_ticks samples/s.
// If the host or the link falls a whole adcbuffer behind, samples would be
// overwritten before they are sent: the stream stops sending instead, after
// the last valid sample, and prints "overrun" before the prompt that follows
// the host's Ctrl-C.
//
// Wire format: raw binary, no header, no framing.
// - Each output sample is the sum of `averaging` 12-bit ADC readings, so it
//   has bits_per_sample significant bits:
//       averaging 1 -> 12, 2 -> 13, 3..4 -> 14, 5 -> 15
// - The sum is scaled to bitwidth bits: if bitwidth < bits_per_sample it is
//   right-shifted by (bits_per_sample - bitwidth) with round-half-up;
//   otherwise it is left-shifted by (bitwidth - bits_per_sample).
// - Samples are packed back-to-back LSB-first into a continuous bitstream
//   (sample n occupies bits [n*bitwidth, (n+1)*bitwidth) of the stream, bit 0
//   of each byte first). A byte is sent as soon as 8 bits are available;
//   trailing bits that do not fill a byte when streaming stops are discarded.
//   bitwidth 16 therefore yields two-byte little-endian samples.

// hardware configuration: ra0, ra1, rb0, rb1, ra11 interleaved analog input


// Ideas for config
// - channels

static void setup_capture_timer(uint t) {
    // Configure adc trigger timer

    assert(t > 1 && t < 0x10000);  // 16 bit register

    // use 100% of T3 trigger for adc4
    stop_T3();
    TMR3 = 0;
    PR3 = t-1;
    T3CON = 0 <<_T3CON_TCKPS_POSITION;  // 1:ps prescale

    // configure adc trigger output compares

    // adc0..adc3: every OC fires the same pulse (compare 0 to 2) at the
    // start of each Timer3 period; the triggers are not staggered
    OC_PULSE_T3(1, 0, 2, while(OC1CONbits.ON));
    OC_PULSE_T3(2, 0, 2, while(OC2CONbits.ON));
    OC_PULSE_T3(3, 0, 2, while(OC3CONbits.ON));
    OC_PULSE_T3(4, 0, 2, while(OC4CONbits.ON));
}

// prepare for DMA to capture samples imminently -- THIS IS EVERYTHING EXCEPT start_T3()
static void
prepare_dma(void)
{
    reset_buffers();

    TMR3 = 0;

    enable_adc_dma();
}

// Returns true when it stopped on an overrun: the dma lapped the stream, or
// cdcacm dropped samples after a second without a reader. Every sample the
// host got before that is valid and none follows.
static bool
stream_data(uint averaging, uint bitwidth)
{
    uint sent = 0;
    bool overrun = false;
    const uint32 dropped = cdcacm_dropped();
    // post samples; kill time and go easy on the bus
    const short *adcbuffer = get_adc_buffer();
    const int length = get_adcbuffer_length();
    int index = 0;  // sent % length, kept without dividing
    uint current;
    uint leftover = 0; // |•••••••••••••|new_value|older_value|partially_send_even_older_value|
    uint leftover_bits = 0;

    uint bits_per_sample = stream_bits_per_sample(averaging);
    byte out[3];
    // one full USB packet (cdcacm sends full CDCACM_PACKET_SIZE-byte packets)
    byte chunk[CDCACM_PACKET_SIZE];
    int used = 0;

    // each output sample uses one group of INTERLEAVE interleaved adc samples;
    // the dma isr adds whole groups and the buffer holds whole groups, so a
    // group never wraps and index lands exactly on length
    assert(length%INTERLEAVE == 0);

    while (run_stop && ! overrun) {
        current = get_current();
        while (run_stop && ! overrun && stream_samples_pending(current, sent)) {
            int v;
            if (! stream_read_group(adcbuffer + index, averaging, sent, (uint)length,
                                    get_current, &v)) {
                overrun = true;
                break;
            }
            sent += INTERLEAVE;
            index += INTERLEAVE;
            if (index == length) {
                index = 0;
            }

            v = stream_scale_sample(v, bits_per_sample, bitwidth);

            int n = stream_pack_sample(&leftover, &leftover_bits, v, bitwidth, out);
            for (int i = 0; i < n; i++) {
                chunk[used++] = out[i];
                if (used == sizeof(chunk)) {
                    printf_write((char *)chunk, used);
                    used = 0;
                    if (cdcacm_dropped() != dropped) {
                        return true;
                    }
                }
            }
        }

        // caught up with the adc (or stopped): send what is packed now, so a
        // byte still leaves as soon as it is complete at slow sample rates.
        // While the bus is busy, cdcacm appends this to its open buffer, so
        // packets stay full.
        if (used) {
            printf_write((char *)chunk, used);
            used = 0;
            if (cdcacm_dropped() != dropped) {
                overrun = true;
            }
        }
    }

    return overrun;
}

static void stop_capture(void) {
    // N.B. THIS STOPS EVERYTHING!
    stop_T3();

    disable_adc_dma();
}

// Entrypoint
void stream(uint timer_period_ticks, uint averaging, uint bitwidth)
{
    // Prepare board
    capture_board_claim();
    setup_capture_timer(timer_period_ticks);

    capture_begin();

    prepare_dma();

    // just start
    start_T3();

    set_capturing_pin(true);  // we are capturing

    bool overrun = stream_data(averaging, bitwidth);
    stop_capture();

    // the reply ends after the host's Ctrl-C, overrun or not: a host follows
    // the stream to the prompt after its Ctrl-C, and that OUT packet also
    // ends cdcacm's discard if the host stopped reading for over a second,
    // so the overrun line and the prompt are not dropped
    while (run_stop) {
        // the usb isr clears run_stop on Ctrl-C
    }

    if (overrun) {
        printf("overrun\n");
    }

    run_stop = false;
    terminal_command_discard(false);

    capture_oc_release();
}
#include "main.h"
#include "fleascope-calc.h"
#include "scope-trigger.h"


// we sample continuously while waiting for the trigger, so the reported window can start before
// the trigger (negative delay); trigger events are timestamped by dma and located in the recorded
// data (scope-trigger.h)

// hardware configuration: ra0, ra1, rb0, rb1, ra11 interleaved analog input

// rc10 is wave out from CDAC2 or OC11

#define SAMPLES  (2000*MSPS/20)  // approximate width of display canvas
#define EXTRA  200  // extra samples in case web page wants to fine-scale
#define CAPTURE_SAMPLES  (SAMPLES+EXTRA)  // samples captured after the window start and sent to host
#define AUTO_TIMEOUT_MS  200  // auto triggers capture anyway after this long without a trigger

// how far back the recorded data are searched when an event has no timestamp (a crossing at
// arming, a digital change seen only live): scope_isr preempts the trigger poll loop for less than
// one adc chunk (it must copy a chunk faster than the next one arrives)
#define TRIGGER_SEARCH  (2*ADC_CHUNK_SAMPLES)

// command line:
// <sampleinterval> [+-=](<voltage>|0x<bits>) [<slew>|0x<mask>] [[-]<delaysamples>]
//          -10    -> 18  Msps -> 3.6  MHz timer with 5x interleave and 10x magnification
//          -5     -> 18  Msps -> 3.6  MHz timer with 5x interleave and 5x magnification
//          -2     -> 18  Msps -> 3.6  MHz timer with 5x interleave and 2x magnification
// number1 = 1     -> 18  Msps -> 3.6  MHz timer with 5x interleave
//           2     -> 9   Msps -> 1.8  MHz timer with 5x interleave
//           5     -> 3.6 Msps -> 0.72 MHz timer with 5x interleave
//           10    -> 1.8 Msps -> 0.36 MHz timer with 5x interleave
//           20    -> 0.9 Msps -> 0.18 MHz timer with 5x interleave
//           50    -> 360 ksps -> 72   kHz timer with 5x interleave
//           ...
//           10000 -> 1.8 ksps -> 0.36 kHz timer with 5x interleave
//           20000 -> 0.9 ksps -> 0.18 kHz timer with 5x interleave

static volatile int g;

static int capture_period_ticks;  // Timer3 period in SYSCLK ticks, for converting trigger timestamps

static int setup_capture_timer_scope(int number1) {
    int t;
    int ps;
    int bus_mhz;
    // configure adc capture timer

    // Reject sample intervals whose 1:16 count does not fit the 16-bit PR3
    // (above 31457 at 120 MHz); this also keeps the count from overflowing.
    bus_mhz = (int)(bus_frequency / 1000000);
    t = scope_timer_count(number1, bus_mhz, &ps);
    if (t < 0) {
        printf("sample interval too large (max %d)\n", scope_max_interval(bus_mhz));
        return -1;
    }
    assert(t > 1 && t < 0x10000);  // 16 bit register

    // use 100% of T3 trigger for adc4
    stop_T3();
    TMR3 = 0;
    PR3 = (uint32)(t-1);
    T3CON = timer_b_tckps(ps) << _T3CON_TCKPS_POSITION;  // 1:ps prescale
    capture_period_ticks = t*ps;

    // configure adc trigger output compares

    // use 20%, 40%, 60%, 80% of T3 trigger for adc0..adc3
    OC_PULSE_T3(1, (uint32)(t/INTERLEAVE-1), (uint32)(t/INTERLEAVE+1), g++);
    OC_PULSE_T3(2, (uint32)(2*t/INTERLEAVE-1), (uint32)(2*t/INTERLEAVE+1), g++);
    OC_PULSE_T3(3, (uint32)(3*t/INTERLEAVE-1), (uint32)(3*t/INTERLEAVE+1), g++);
    OC_PULSE_T3(4, (uint32)(4*t/INTERLEAVE-1), (uint32)(4*t/INTERLEAVE+1), g++);

    return 0;
}

// prepare for DMA to capture samples imminently -- THIS IS EVERYTHING EXCEPT start_T3()
static void
prepare_dma_scope(void)
{
    reset_buffers();

    TMR3 = 0;

    enable_adc_dma();

    DCH0CONbits.CHEN = 1;
    DCH1CONbits.CHEN = 1;
    DCH2CONbits.CHEN = 1;
    DCH3CONbits.CHEN = 1;
    DCH4CONbits.CHEN = 1;
}

static void enable_analog_trigger(int number1, int number2, bool fall) {
    // configure analog comparator voltage reference

    // set dac3 to number2
    DAC3CONbits.REFSEL = 3;  // Positive reference voltage = AVDD
    DAC3CONbits.DACDAT = (uint16)(number2 << 2);  // 10 bit input to 12 bit register

    //DAC3CONbits.DACOE = 1;  // enable DAC3OUT on CDAC3/RA8
    DAC3CONbits.ON = 1;
    CM1CONbits.HYSPOL = fall?0:1;  // 0 -> rising edge; 1 -> falling edge
    CM1CONbits.CFSEL = 0;  // SYSCLK
    CM1CONbits.CFDIV = number1==1?1:4;  // digital filter divide by 16 except at highest sample rate, when we divide by 2
    CM1CONbits.CFLTREN = 1;  // digital filter divides by 3 again
    CM1CONbits.HYSSEL = 2;  // medium hysteresis
    CM1CONbits.CPOL = 1;  // 1 -> inverted (because CMP+ is DAC3)
    CM1CONbits.EVPOL = fall?2:1;  // 1 -> rising edge; 2 -> falling edge
    CM1CONbits.CREF = 1;  // CMP+ is DAC3
    CM1CONbits.CCH = 3;  // CMP- is RPB1
    //RPC10R = 7;  // C1OUT on RC10
    //CM1CONbits.COE = 1;  // enable C1OUT on RC10

    // enable the comparator
    delay(2);
    CM1CONbits.ON = 1;
    delay(2);
}

// virt:   b8,   b7,   b6,   b5,   b4,   b3,   b2,   b1,   b0
// phys: rb15, rb14, rb13, rb12, rb11, rb10,  rb6,  rb5,  rb4

int
ptovbits(int bits)
{
    return ((bits&0xfc00)>>7) | ((bits & 0x0070)>>4);
}

static int
vtopbits(int bits)
{
    return ((bits&0x01f8)<<7) | ((bits&0x0007)<<4);
}

// delay a sub-ms random time to make a better demo with 1kHz test signal on auto/level trigger!
static void
random_trigger_delay(void)
{
    int i;
    int r;

    r = (int)(random_32()%(uint32)blips_per_ms);
    for (i = 0; i < r; i++) {
        blip();
    }
}

static uint auto_start;

static void
auto_arm(void)
{
    auto_start = _CP0_GET_COUNT();
}

// N.B. the core timer counts at half SYSCLK, which is bus_frequency here (PBxDIV = 1)
static bool
auto_expired(void)
{
    return _CP0_GET_COUNT() - auto_start > bus_frequency/2/1000*AUTO_TIMEOUT_MS;
}

typedef enum {
    ANALOG_NONE,  // auto timed out, or stopped
    ANALOG_HELD,  // the level held when armed
    ANALOG_CROSSED,  // the comparator latched a crossing
} AnalogWait;

// Wait for an analog trigger.  The comparator latches the first crossing after arming in CEVT
// (rising, or falling for FALL_AKA_STOP; see enable_analog_trigger()), and the same event stamps
// the sample position (stamp_arm_analog()), so neither is lost or late while scope_isr preempts
// us.  *armed is the last sample recorded before arming.
static AnalogWait
wait_for_analog_trigger(TriggerEdge edge, int lowest, int *armed)
{
    do {
        *armed = get_sample_position()-1;
    } while (run_stop && *armed < lowest);

    // start looking for trigger now
    CM1CONbits.COUT = 0;
    CM1CONbits.CEVT = 0;
    stamp_arm_analog();
    auto_arm();

    if ((edge == AUTO || edge == LEVEL_AKA_MATCHING) && CM1CONbits.COUT) {
        return ANALOG_HELD;
    }
    // N.B. the wait is unbounded and current is rebased meanwhile: keep *armed recent (a crossing
    // noticed after this poll lies after the position minus TRIGGER_SEARCH), so
    // scope_same_epoch() stays valid
    while (! CM1CONbits.CEVT && run_stop) {
        if (edge == AUTO && auto_expired()) {
            return ANALOG_NONE;
        }
        *armed = scope_keep_recent(*armed, get_sample_position(), TRIGGER_SEARCH, CURRENT_REBASE);
    }
    return CM1CONbits.CEVT ? ANALOG_CROSSED : ANALOG_NONE;
}

// ScopeDigitalIo on change notice B
typedef struct {
    TriggerEdge edge;
    int watched;
} DigitalIo;

static int
digital_position(void *ctx)
{
    (void)ctx;
    return get_sample_position();
}

static void
digital_arm(void *ctx, int rising, int falling)
{
    DigitalIo *io = ctx;

    // forget earlier edges, then stamp the first edge latched from now on
    CNENB = 0;
    CNNEB = 0;
    CNFB = 0;
    stamp_arm_digital();
    io->watched = rising | falling;
    CNENB = (uint32)rising;
    CNNEB = (uint32)falling;
}

static bool
// cppcheck-suppress constParameterCallback ; ScopeDigitalIo's signature, which the host simulation needs mutable
digital_latched(void *ctx)
{
    const DigitalIo *io = ctx;

    return (CNFB & (uint32)io->watched) != 0;
}

// the sample at which an event stamped `stamp` (or -1) happened; see scope_stamp_sample()
static int
stamp_sample(int stamp)
{
    int timer;
    int now;
    int x;

    if (stamp < 0) {
        return -1;
    }
    // read both without scope_isr in between, which runs for hundreds of samples at interval 1
    x = splx(7);
    timer = stamp_timer();
    now = get_sample_position();
    splx(x);
    return scope_stamp_sample(now, timer, stamp, capture_period_ticks);
}

static int
digital_stamp(void *ctx)
{
    (void)ctx;
    return stamp_sample(stamp_get_digital());
}

static int
digital_live(void *ctx)
{
    (void)ctx;
    return (int)PORTB;
}

static bool
// cppcheck-suppress constParameterCallback ; ScopeDigitalIo's signature, which the host simulation needs mutable
digital_stop(void *ctx)
{
    const DigitalIo *io = ctx;

    return ! run_stop || (io->edge == AUTO && auto_expired());
}

// Wait for a digital trigger; see scope_digital_wait().  Returns the trigger sample (>= lowest), or
// -1 if auto timed out or we were stopped.
static int
wait_for_digital_trigger(TriggerEdge edge, int trigger_value, int bits_of_interest, int lowest)
{
    DigitalIo state = { edge, 0 };
    const ScopeDigitalIo io = {
        &state, digital_position, digital_arm, digital_latched, digital_stamp, digital_live, digital_stop,
    };

    CNCONB = _CNCONB_ON_MASK | _CNCONB_EDGEDETECT_MASK;
    auto_arm();

    return scope_digital_wait(&io, get_bits_buffer()[0], get_bitbuffer_length(), vtopbits(trigger_value),
                              vtopbits(bits_of_interest), edge == AUTO || edge == LEVEL_AKA_MATCHING,
                              edge != FALL_AKA_STOP, lowest, TRIGGER_SEARCH);
}

// wait until scope_isr has copied all samples before end into adcbuffer
static void
wait_for_samples(int end)
{
    // N.B. current stays below INT_MAX: it is rebased while waiting for the trigger
    while (run_stop && (int)get_current() < end) {
        // XXX -- this causes possible power supply noise on 2.6 hacked to use unregulated +/-5V for op amp
        //__asm__("wait");
    }
}

// generate test pattern for loopback testing from a* to b* right after the trigger
static void
loopback_test_pattern(void)
{
    int i;

    if (pin_get(PIN_S1, pin_type_digital_input) == 1) {
        return;
    }

    for (i = 0; i < 9; i++) {
        pin_set(PIN_A0+i, pin_type_digital_output, 1);
        pin_set(PIN_A0+i, pin_type_digital_output, 0);
    }

    // resume timer interrupts
    // XXX -- should this be after sample complete???
    IEC0bits.T1IE = 1;
}

// The sample at which the analog crossing latched by the comparator happened; see
// scope_analog_crossing().
static int
locate_analog_crossing(int armed, int detected, TriggerEdge edge, int trigger_value)
{
    int stamp;

    stamp = stamp_sample(stamp_get_analog());
    if (stamp >= 0) {
        stamp = scope_same_epoch(stamp, detected, CURRENT_REBASE);
        wait_for_samples(stamp+STAMP_SLACK+1);
    } else {
        wait_for_samples(detected+INTERLEAVE);
    }

    // CM1 compares rb1 (also sampled by adc3) against dac3, which gets the 10 bit level << 2;
    // auto and level triggers latch the crossing into the level (see enable_analog_trigger())
    return scope_analog_crossing(get_adc_buffer(), get_adcbuffer_length(), armed, stamp, detected,
                                 TRIGGER_SEARCH, trigger_value << 2, edge != FALL_AKA_STOP);
}

static void stop_capture_scope(void) {
    // N.B. THIS STOPS EVERYTHING!
    stop_T3();

    disable_adc_dma();

    CM1CONbits.ON = 0;
    g++;

    DAC3CONbits.ON = 0;
    g++;

    DCH0ECONbits.CABORT = 1;
    DCH1ECONbits.CABORT = 1;
    DCH2ECONbits.CABORT = 1;
    DCH3ECONbits.CABORT = 1;
    DCH4ECONbits.CABORT = 1;
    stamp_stop();

    // stop latching digital trigger edges
    CNCONB = 0;
    CNENB = 0;
    CNNEB = 0;
}

static void
send_result(int start)
{
    int i;
    int bits;
    short(* bitsbuffer)[BITS_BUFFER_SAMPLES] = get_bits_buffer();
    short* adcbuffer = get_adc_buffer();

    for (i = start; i < start+CAPTURE_SAMPLES; i++) {
        bits = bitsbuffer[i%INTERLEAVE][(i/INTERLEAVE)%get_bitbuffer_length()];
        printf("%d,%x\n", adcbuffer[i%get_adcbuffer_length()], (uint)ptovbits(bits));
    }
}

// Entrypoint
// delay_samples < 0 starts the reported window before the trigger (down to -SCOPE_MAX_PRETRIGGER)
void scope(int sample_length, TriggerEdge edge, TriggerChannel channel, int trigger_value, int bits_of_interest, int delay_samples)
{
    int trigger;
    int detected;
    int lowest;
    int armed;
    int start;
    AnalogWait analog;

    assert(delay_samples >= -SCOPE_MAX_PRETRIGGER);

    capture_board_claim();
    set_waiting_pin(true);  // we are waiting for trigger
    if (setup_capture_timer_scope(sample_length) < 0) {
        capture_oc_release();
        return;
    }

    capture_begin();

    prepare_dma_scope();

    // N.B. enable_analog_trigger() waits with delay(), which counts timer 1
    // interrupts, so it must run before they are turned off
    if (channel == ANALOG) {
        enable_analog_trigger(sample_length, trigger_value, edge==FALL_AKA_STOP);
    }

    // temporarily turn off the timer interrupt
    IEC0bits.T1IE = 0;

    // N.B. THIS STARTS EVERYTHING GOING!!!  ADCs, ADC DMA, DIGITAL DMA, ETC.!
    // we sample while waiting for the trigger, so the ring always holds the history before it;
    // current may be rebased meanwhile, as the wait is unbounded
    set_current_rebasable(true);
    stamp_timer_start();
    start_T3();

    // record the history a negative delay reports before arming the trigger
    lowest = delay_samples < 0 ? -delay_samples : 0;
    wait_for_samples(lowest);

    random_trigger_delay();

    analog = ANALOG_NONE;
    armed = -1;
    trigger = -1;
    switch (channel) {
    case ANALOG:
        analog = wait_for_analog_trigger(edge, lowest, &armed);
        break;
    case DIGITAL:
        trigger = wait_for_digital_trigger(edge, trigger_value, bits_of_interest, lowest);
        break;
    default:
        assert(0);
    }

    set_current_rebasable(false);

    start = 0;
    if (run_stop) {
        detected = get_sample_position();

        set_capturing_pin(true);  // we have triggered
        loopback_test_pattern();

        if (analog == ANALOG_CROSSED) {
            trigger = locate_analog_crossing(scope_same_epoch(armed, detected, CURRENT_REBASE), detected,
                                             edge, trigger_value);
        } else if (analog == ANALOG_HELD) {
            // CM1 compares rb1 (also sampled by adc3) against dac3, which gets the 10 bit level << 2
            wait_for_samples(detected+INTERLEAVE);
            trigger = scope_analog_held(get_adc_buffer(), get_adcbuffer_length(),
                                        scope_same_epoch(armed, detected, CURRENT_REBASE), detected,
                                        trigger_value << 2);
        } else if (trigger >= 0) {
            trigger = scope_same_epoch(trigger, detected, CURRENT_REBASE);
        } else {
            // auto timed out
            trigger = detected;
        }
        // N.B. trigger >= lowest, so the window does not start before the history we recorded
        start = trigger + delay_samples;
    }
    set_waiting_pin(false);  // we are no longer waiting for trigger

    wait_for_samples(start+CAPTURE_SAMPLES);
    // resume timer interrupts
    IEC0bits.T1IE = 1;

    stop_capture_scope();

    if (run_stop) {
        send_result(start);
    }

    run_stop = false;
    terminal_command_discard(false);

    capture_oc_release();
}
#include "main.h"
#include "fleascope-calc.h"
#include "scope-trigger.h"

static short dmabuffer[INTERLEAVE][2][DMA_HALF_SAMPLES];  // filled by adc dma hardware

static short adcbuffer[INTERLEAVE*BITS_BUFFER_SAMPLES];  // copied to from dmabuffer by adc dma isr

static short bitsbuffer[INTERLEAVE][BITS_BUFFER_SAMPLES];  // filled from PORTB by core dma hardware

// adcbuffer is an integral dmabuffer size so we don't need to checks for wraps mid-copy
CASSERT(LENGTHOF(adcbuffer)%LENGTHOF(dmabuffer[0][0]) == 0);

CASSERT(sizeof(bitsbuffer) == sizeof(adcbuffer));

// N.B. both of these can be larger than adcbuffer, as they wrap adcbuffer!
static volatile uint current;  // current location where dma isr is filling adcbuffer

static volatile uint currento;  // current % LENGTHOF(adcbuffer) maintained for performance

// while set, the isr keeps current from wrapping; positions held meanwhile need scope_same_epoch()
static volatile bool current_rebasable;

// rebasing by a multiple of LENGTHOF(adcbuffer) keeps currento and every ring index valid; going
// from 2*CURRENT_REBASE down to CURRENT_REBASE keeps current far above any pretrigger history and
// below INT_MAX, so sample positions fit an int
CASSERT(CURRENT_REBASE == LENGTHOF(adcbuffer)*65536);
CASSERT(ADC_CHUNK_SAMPLES == INTERLEAVE*LENGTHOF(dmabuffer[0][0]));
CASSERT(SCOPE_MAX_PRETRIGGER < LENGTHOF(adcbuffer));


// accumulate dmabuffer into adcbuffer
void
__ISR(_ADC_DMA_VECTOR, IPL7SRS)
scope_isr(void)
{
    short *o;
    short *lasto;
    uint32 adcdstat;
    const short *i0, *i1, *i2, *i3, *i4;

    // read ADCDSTAT once
    adcdstat = ADCDSTAT;

    // dmabuffer A and B can't both be full!
    assert((adcdstat & (_ADCDSTAT_RAF4_MASK|_ADCDSTAT_RBF4_MASK)) != (_ADCDSTAT_RAF4_MASK|_ADCDSTAT_RBF4_MASK));

    // if either dmabuffer is full
    if (adcdstat & (_ADCDSTAT_RAF4_MASK|_ADCDSTAT_RBF4_MASK)) {
        // if dmabuffer A is full...
        if (adcdstat & _ADCDSTAT_RAF4_MASK) {
            // get dmabuffer A input addresses
            i0 = dmabuffer[0][0];
            i1 = dmabuffer[1][0];
            i2 = dmabuffer[2][0];
            i3 = dmabuffer[3][0];
            i4 = dmabuffer[4][0];
        } else {
            // get dmabuffer B input addresses
            i0 = dmabuffer[0][1];
            i1 = dmabuffer[1][1];
            i2 = dmabuffer[2][1];
            i3 = dmabuffer[3][1];
            i4 = dmabuffer[4][1];
        }

        // get adcbuffer output address
        // N.B. adding and maintaining currento is a bit faster than adding (current % LENGTHOF(adcbuffer));
        o = adcbuffer + currento;
        lasto = o + INTERLEAVE*LENGTHOF(dmabuffer[0][0]);

        // copy from dmabuffer to adcbuffer
        while (o < lasto) {
            *o++ = *i0++;
            *o++ = *i1++;
            *o++ = *i2++;
            *o++ = *i3++;
            *o++ = *i4++;
        }

        current += INTERLEAVE*LENGTHOF(dmabuffer[0][0]);
        currento += INTERLEAVE*LENGTHOF(dmabuffer[0][0]);
        if (currento == LENGTHOF(adcbuffer)) {
            currento = 0;
        }
        if (current_rebasable && current >= 2U*CURRENT_REBASE) {
            current -= CURRENT_REBASE;
        }
    }

    IFS3bits.AD1FCBTIF = 0; // Clear the ADC DMA Interrupt
}

void reset_buffers(void)
{
    current = 0;
    currento = 0;
}

uint get_current(void)
{
    return current;
}

void set_current_rebasable(bool rebasable)
{
    current_rebasable = rebasable;
}

// number of samples taken so far (at Timer3 period granularity), including those not yet copied
// to adcbuffer; valid while current_rebasable keeps current below INT_MAX
int get_sample_position(void)
{
    uint c;
    int periods;

    // read a consistent pair; scope_isr may advance current in between
    do {
        c = current;
        periods = (int)(DCH4DPTR/sizeof(bitsbuffer[4][0]));
    } while (c != current);

    return scope_samples_taken((int)c, periods, (int)LENGTHOF(adcbuffer));
}

short(* get_bits_buffer(void))[BITS_BUFFER_SAMPLES]
{
    return bitsbuffer;
}

short* get_adc_buffer(void)
{
    return adcbuffer;
}

int get_bitbuffer_length(void)
{
    return LENGTHOF(bitsbuffer[0]);
}

int get_adcbuffer_length(void)
{
    return LENGTHOF(adcbuffer);
}

// trigger timestamps: TMR5 when the first trigger event since arming happened, copied by dma
// channels 6 (change notice B) and 7 (comparator 1); see scope-trigger.h
static volatile unsigned short stamps[2];

// dma channel n copies TMR5 into stamps[i] once, when irq's flag is set
#define STAMP_DMA(n, irq, i) \
    do { \
        DCH##n##SSA = (uint32)KVA_TO_PA(&TMR5); \
        DCH##n##SSIZ = 2; \
        DCH##n##DSA = (uint32)KVA_TO_PA(&stamps[i]); \
        DCH##n##DSIZ = 2; \
        DCH##n##CSIZ = 2; \
        DCH##n##ECONbits.CHSIRQ = (irq); \
        DCH##n##ECONbits.SIRQEN = 1; \
        DCH##n##CONbits.CHPRI = 3;  /* as the sampling channels, so it is not held off */ \
        DCH##n##CONbits.CHAEN = 0;  /* one transfer per arming */ \
    } while (0)

// Run the timestamp timer: Timer 5 free-running at SYSCLK/STAMP_PRESCALE.
void stamp_timer_start(void)
{
    T5CON = 0;
    TMR5 = 0;
    PR5 = 0xffff;
    T5CON = (uint32)timer_b_tckps(STAMP_PRESCALE) << _T5CON_TCKPS_POSITION;
    T5CONSET = _T5CON_ON_MASK;
}

int stamp_timer(void)
{
    return (int)TMR5;
}

// Stamp the next change notice B event: the flag must be clear when the
// channel is enabled, as the dma starts on the flag being set.
void stamp_arm_digital(void)
{
    DCH6CONbits.CHEN = 0;
    DCH6INTCLR = 0xff;
    IFS1CLR = _IFS1_CNBIF_MASK;
    DCH6CONbits.CHEN = 1;
}

// Stamp the next comparator 1 event.
void stamp_arm_analog(void)
{
    DCH7CONbits.CHEN = 0;
    DCH7INTCLR = 0xff;
    IFS1CLR = _IFS1_CMP1IF_MASK;
    DCH7CONbits.CHEN = 1;
}

// the timer value at the event since arming, or -1
int stamp_get_digital(void)
{
    return DCH6INTbits.CHBCIF ? stamps[0] : -1;
}

int stamp_get_analog(void)
{
    return DCH7INTbits.CHBCIF ? stamps[1] : -1;
}

void stamp_stop(void)
{
    DCH6CONbits.CHEN = 0;
    DCH7CONbits.CHEN = 0;
    T5CONCLR = _T5CON_ON_MASK;
}

// test-pattern outputs A0..A8 and the waiting/capturing indicators E2/E3
void
declare_scope_pins(void)
{
    int i;

    for (i = 0; i < 9; i++) {
        pin_declare(PIN_A0+i, pin_type_digital_output);
    }

    pin_declare(PIN_E2, pin_type_digital_output);
    pin_declare(PIN_E3, pin_type_digital_output);
}

// one-time peripheral module disable (PMD) configuration
void
configure_pmd_once(void)
{
    static int once;

    if (! once) {
        once = 1;
        /* unlock system for clock configuration */
        SYSKEY_UNLOCK();

        CFGCONbits.PMDLOCK = 0;

        PMD1 = 0x00000310;  // EEMD CTMUMD DAC1
        PMD2 = 0x0013001a;  // OPA5MD OPA2MD OPA1MD, CMP5MD C4MPMD CMP2MD
        PMD3 = 0xfbc0ffff;  // all OC/IC except OC11MD OC6MD OC5MD OC4MD OC3MD OC2MD OC1MD
        PMD4 = 0x0fff01e8;  // all PWM/T except T5 (trigger timestamps) T3 T2 T1
        PMD5 = 0xf20f3f3f;  // all CAN/USB/I2C/SPI/U except USB1
        PMD6 = 0x0f0d0300;  // all QE/PMP/REFO except REFO3 REFO4

        CFGCONbits.PMDLOCK = 1;

        /* Lock system since done with clock configuration */
        SYSKEY_LOCK();
    }
}

// Configure dma channel n to copy PORTB into bitsbuffer[n], one 2 byte cell
// per irq event, block after block.
#define BITS_DMA_PORTB(n, irq) \
    do { \
        DCH##n##SSIZ = 2;  /* source buffer size */ \
        DCH##n##SSA = (uint32)KVA_TO_PA(&PORTB);  /* source address */ \
        DCH##n##DSIZ = sizeof(bitsbuffer[n]);  /* dest buffer size */ \
        DCH##n##DSA = (uint32)KVA_TO_PA(bitsbuffer[n]);  /* dest address */ \
        DCH##n##CSIZ = 2;  /* 2 byte cell transfer on event */ \
        DCH##n##ECONbits.CHSIRQ = (irq); \
        DCH##n##ECONbits.SIRQEN = 1; \
        DCH##n##CONbits.CHPRI = 3;  /* higher prio than wave */ \
        DCH##n##CONbits.CHAEN = 1;  /* run block after block! */ \
    } while (0)

void
scope_initialize(void)
{
    // configure analog capture
    // N.B. this is called after adc_initialize()

    // enable OPA3
    PMD2bits.OPA3MD = 0;
    CM3CONbits.ENPGA = 1;  // unity gain
    CM3CONbits.OPAON = 1;

    ADCCON1bits.ON = 0;  // turn off adc
    while (ADCCON1bits.ON); // Wait until ADC is fully disabled

    // calibrate dedicated adcs 0-4
    ADC0CFG = DEVADC0;
    ADC1CFG = DEVADC1;
    ADC2CFG = DEVADC2;
    ADC3CFG = DEVADC3;
    ADC4CFG = DEVADC4;

    // configure adc DMA
    ADCCON1bits.DMABL = ADC_DMABL;  // ADC Buffer length = DMA_HALF_SAMPLES samples
    ADCDMAB = KVA_TO_PA(dmabuffer);

    // configure dedicated adcs
    ADC0TIMEbits.SELRES = 3;  // 12 bit conversion
    ADC0TIMEbits.BCHEN = 1;  // DMA enable
    ADC0TIMEbits.ADCDIV = 1;  // TAD = 2*TQ (16.67ns)
    ADC0TIMEbits.SAMC = 1;  // sample time = 3*TAD (since we have enough time at 3.6 Msps)
    ADC1TIME = ADC0TIME;
    ADC2TIME = ADC0TIME;
    ADC3TIME = ADC0TIME;
    ADC4TIME = ADC0TIME;

    ADCANCONbits.ANEN0 = 1;  // Enable ADC0 analog bias/logic
    ADCANCONbits.ANEN1 = 1;  // Enable ADC0 analog bias/logic
    ADCANCONbits.ANEN2 = 1;  // Enable ADC0 analog bias/logic
    ADCANCONbits.ANEN3 = 1;  // Enable ADC0 analog bias/logic
    ADCANCONbits.ANEN4 = 1;  // Enable ADC0 analog bias/logic

    // OC compare timing is set per mode by each setup_capture_timer():
    // scope staggers OC1..OC4 at n/INTERLEAVE of T3, stream fires them together
    ADCTRG1bits.TRGSRC0 = 0x10;  // OC1 triggers adc0
    ADCTRG1bits.TRGSRC1 = 0x11;  // OC2 triggers adc1
    ADCTRG1bits.TRGSRC2 = 0x12;  // OC3 triggers adc2
    ADCTRG1bits.TRGSRC3 = 0x13;  // OC4 triggers adc3
    ADCTRG2bits.TRGSRC4 = 0x06;  // TMR3 triggers adc4 at 100% of T3

    ADCCON1bits.ON = 1;  // turn on adc

    while(!ADCCON2bits.BGVRRDY);  // Wait until the reference voltage is ready
    while(ADCCON2bits.REFFLT);  // Wait if there is a fault with the reference voltage

    while(!ADCANCONbits.WKRDY0);  // Wait until ADC is ready
    while(!ADCANCONbits.WKRDY1);  // Wait until ADC is ready
    while(!ADCANCONbits.WKRDY2);  // Wait until ADC is ready
    while(!ADCANCONbits.WKRDY3);  // Wait until ADC is ready
    while(!ADCANCONbits.WKRDY4);  // Wait until ADC is ready

    // N.B. ports ABC setup in scope.c; ports EG setup in pin.c
    ADCTRGMODEbits.SH4ALT = 2;  // adc4 reads from AN9/RA11

    TRISA = 0x0803;             // adc0 reads from AN0/RA0
    ANSELA = 0x0803;            // adc1 reads from AN1/RA1
    CNPUA = ~ANSELA;            // keep inputs at low power

    TRISB = 0xffff;             // adc2 reads from AN2/RB0
    ANSELB = 0x0003;            // adc3 reads from AN3/RB1
    //CNPUB = ~ANSELB;          // do not enable pullups for logic analyzer inputs!

    CNPUB = 0x0080;             // enable pullup only for a0(not AN0)/RB7

    // Let the pull-up charge the pin before reading it. Two Nop()s (17 ns)
    // were not enough when a0 starts at 0 V: scope drives it low as an
    // output, so a reset or upgrade right after a capture read it as
    // grounded and came up in WinUSB mode, without a serial port. 1 ms is far
    // longer than the pull-up needs. Interrupts are still off here, so delay()
    // busy-waits with the loop count main() just calibrated.
    delay(1);

    force_winusb = ! (PORTB & 0x0080);  // if pin a0(not AN0)/RB7 is grounded, force winusb instead of CDC/ACM for samsung phones

    TRISC = 0xffff;
    ANSELC = 0x0005;            // oa3in+ is RC2; oa3out is RC0
    CNPUC = ~ANSELC;            // keep inputs at low power

    ADCDSTATbits.RAFIEN4 = 1;  // enable buffer full int for final (adc4) interleave A buffer
    ADCDSTATbits.RBFIEN4 = 1;  // enable buffer full int for final (adc4) interleave B buffer
    IFS3bits.AD1FCBTIF = 0;  // Clear DMA Buffer full interrupt flag
    IPC26bits.AD1FCBTIP = 7;  // Set DMA Buffer full interrupt priority
    IPC26bits.AD1FCBTIS = 0;  // Set DMA Buffer full interrupt sub-priority
    IEC3bits.AD1FCBTIE = 1;  // Enable DMA Buffer full interrupt

    // configure digital capture

    DMACONbits.ON = 1;

    BITS_DMA_PORTB(0, 7);  // OC1 is event
    BITS_DMA_PORTB(1, 12);  // OC2 is event
    BITS_DMA_PORTB(2, 17);  // OC3 is event
    BITS_DMA_PORTB(3, 22);  // OC4 is event
    BITS_DMA_PORTB(4, 14);  // TMR3 is event

    STAMP_DMA(6, _CHANGE_NOTICE_B_VECTOR, 0);  // irq numbers equal vector numbers
    STAMP_DMA(7, _COMPARATOR_1_VECTOR, 1);
}

// scraped from flea-scope measuring fg-100!
// $q=@(80, 97, 170, 238, 295, 310, 322, 325, 332, 334, 332, 336, 339, 347, 350, 361, 372, 378, 402, 422, 445,
//     463, 491, 514, 530, 535, 534, 524, 506, 472, 444, 408, 388, 362, 346, 339, 326, 318, 323, 321, 325,
//     325, 329, 338, 343, 347, 347, 342, 340, 339, 335, 331, 331, 332, 328, 325, 325, 328, 320, 316, 314,
//     313, 311, 311, 311, 307, 314, 310, 311, 310, 307, 305, 307, 311, 313, 324, 336, 337, 347, 338, 339,
//     326, 317, 321, 313, 296, 279, 272, 270, 274, 273, 269, 255, 262, 354, 675, 938, 926, 635, 208)
// $n=0; $a="";
// foreach ($i in $q) {
//     $a = $a + ($i*4) + ", "
//     $n++;
//     if (($n%20) -eq 0) { $a; $a="" };
// }; $a

static short ekg[] = {
    320, 388, 680, 952, 1180, 1240, 1288, 1300, 1328, 1336, 1328, 1344, 1356, 1388, 1400, 1444, 1488, 1512, 1608, 1688,
    1780, 1852, 1964, 2056, 2120, 2140, 2136, 2096, 2024, 1888, 1776, 1632, 1552, 1448, 1384, 1356, 1304, 1272, 1292, 1284,
    1300, 1300, 1316, 1352, 1372, 1388, 1388, 1368, 1360, 1356, 1340, 1324, 1324, 1328, 1312, 1300, 1300, 1312, 1280, 1264,
    1256, 1252, 1244, 1244, 1244, 1228, 1256, 1240, 1244, 1240, 1228, 1220, 1228, 1244, 1252, 1296, 1344, 1348, 1388, 1352,
    1356, 1304, 1268, 1284, 1252, 1184, 1116, 1088, 1080, 1096, 1092, 1076, 1020, 1048, 1416, 2700, 3752, 3704, 2540, 832,
};

// $a=""; $p=100; $pp=4095*.98; for ($i = 0; $i -lt $p; $i++) {
//     $rad = 2*[Math]::pi/$p*$i;
//     $s = [Math]::Sin($rad);
//     $d=[Math]::Floor($s*($pp/2) + $pp/2 + (4095-$pp)/2);
//     $a = $a + $d + ", "
//     if ((($i+1)%20) -eq 0) { $a; $a="" };
// }; $a

static short sine[] = {
    2047, 2173, 2298, 2423, 2546, 2667, 2786, 2901, 3014, 3122, 3226, 3326, 3421, 3510, 3593, 3670, 3741, 3805, 3863, 3913,
    3955, 3991, 4018, 4038, 4050, 4054, 4050, 4038, 4018, 3991, 3955, 3913, 3863, 3805, 3741, 3670, 3593, 3510, 3421, 3326,
    3226, 3122, 3014, 2901, 2786, 2667, 2546, 2423, 2298, 2173, 2047, 1921, 1796, 1671, 1548, 1427, 1308, 1193, 1080, 972,
    868, 768, 673, 584, 501, 424, 353, 289, 231, 181, 139, 103, 76, 56, 44, 40, 44, 56, 76, 103,
    139, 181, 231, 289, 353, 424, 501, 584, 673, 768, 868, 972, 1080, 1193, 1308, 1427, 1548, 1671, 1796, 1921,
};

// $a=""; $p=100; $pp=4095*.98; for ($i = 0; $i -lt $p; $i++) {
//     if ($i -lt $p/2) {
//         $d=[Math]::Floor($i/($p/2-1)*$pp + (4095-$pp)/2);
//     } else {
//         $d=[Math]::Floor((($p-1)-$i)/($p/2-1)*$pp + (4095-$pp)/2);
//     };
//     $a = $a + $d + ", ";
//     if ((($i+1)%20) -eq 0) { $a; $a="" };
// }; $a

static short triangle[] = {
    40, 122, 204, 286, 368, 450, 532, 614, 696, 778, 859, 941, 1023, 1105, 1187, 1269, 1351, 1433, 1515, 1597,
    1678, 1760, 1842, 1924, 2006, 2088, 2170, 2252, 2334, 2416, 2497, 2579, 2661, 2743, 2825, 2907, 2989, 3071, 3153, 3235,
    3316, 3398, 3480, 3562, 3644, 3726, 3808, 3890, 3972, 4054, 4054, 3972, 3890, 3808, 3726, 3644, 3562, 3480, 3398, 3316,
    3235, 3153, 3071, 2989, 2907, 2825, 2743, 2661, 2579, 2497, 2416, 2334, 2252, 2170, 2088, 2006, 1924, 1842, 1760, 1678,
    1597, 1515, 1433, 1351, 1269, 1187, 1105, 1023, 941, 859, 778, 696, 614, 532, 450, 368, 286, 204, 122, 40,
};

#define WAVES  100

// Stops the waveform on RC10; the pin keeps its last level.
void
wave_off(void)
{
    delay(500);  // as wave(), so stopping takes as long as it always did

    T2CONCLR = _T2CON_ON_MASK;
    while (T2CONbits.ON);    // Wait until Timer2 is fully stopped
}

// Starts shape at hz on RC10. Returns false without touching the hardware,
// so the running waveform keeps going, when hz is outside the shape's range.
bool
wave(WaveShape shape, int hz)
{
    int t;
    int ps;
    int min;
    int max;
    bool square;
    volatile short *dacdat;

    square = shape == WAVE_SQUARE;
    if (square) {
        min = 10;
        max = 4000000;  // 4 MHz
    } else {
        min = 2;
        max = 40000;  // 40 kHz
    }
    if (shape >= WAVE_COUNT || hz < min || hz > max) {
        return false;
    }

    wave_off();  // this always takes a while!

    if (square) {
        // square wave
        // prepare OC11
        DAC2CONbits.ON = 0;  // no CDAC2 on RC10
        while(DAC2CONbits.ON);
        RPC10R = 9;  // OC11 on RC10

        // turn dma off
        DCH5CONbits.CHEN = 0;

    } else {
        // arbitrary waveforms -- ekg, sine, triangle wave
        // prepare dac2
        RPC10R = 0;  // no OC11 on RC10
        DAC2CONbits.ON = 1;  // CDAC2 on RC10
        hz *= WAVES;  // WAVES samples per waveform
    }

    if (hz > 2000) {
        ps = 1;
    } else if (hz > 200) {
        ps = 16;
    } else {
        ps = 256;
    }
    t = (int)(bus_frequency/(uint32)hz/(uint32)ps);
    assert(t > 1 && t < 0x10000);  // 16 bit register

    TMR2 = 0;
    PR2 = (uint32)(t-1);
    T2CON = timer_b_tckps(ps) << _T2CON_TCKPS_POSITION;  // 1:ps prescale

    if (square) {
        // square wave
        OC11CONbits.ON = 0;
        while(OC11CONbits.ON);  // Wait until OC11 is fully disabled
        OC11CONbits.OCTSEL = 0;  // timer 2
        OC11CONbits.OCM = 5;  // initial low, continuous high pulses
        OC11R = (uint32)(t/2+1);
        OC11RS = 1;
        OC11CONbits.ON = 1;

    } else {
        // ekg, sine, triangle wave
        DAC2CONbits.ON = 0;
        while(DAC2CONbits.ON);
        DAC2CONbits.DACDAT = 0;  // input to 12 bit register
        DAC2CONbits.REFSEL = 3;  // Positive reference voltage = AVDD
        DAC2CONbits.DACOE = 1;  // enable DAC2OUT on CDAC2/RC10
        DAC2CONbits.ON = 1;  // CDAC2 on RC10

        dacdat = (volatile short *)&DAC2CON;
        dacdat++;  // dacdat is high word of dac2con;

        switch (shape) {
        case WAVE_EKG:
            DCH5SSIZ = sizeof(ekg);  // source buffer size
            DCH5SSA = (uint32)KVA_TO_PA(ekg);  // source address
            break;
        case WAVE_SINE:
            DCH5SSIZ = sizeof(sine);  // source buffer size
            DCH5SSA = (uint32)KVA_TO_PA(sine);  // source address
            break;
        case WAVE_TRIANGLE:
            DCH5SSIZ = sizeof(triangle);  // source buffer size
            DCH5SSA = (uint32)KVA_TO_PA(triangle);  // source address
            break;
        case WAVE_SQUARE:  // handled above
        case WAVE_COUNT:  // refused above
            return false;
        default:  // -Wswitch-default; -Wswitch-enum still flags a missing case
            assert(0);
            return false;
        }

        // turn dma on
        DCH5DSIZ = 2;  // dest buffer size
        DCH5DSA = (uint32)KVA_TO_PA(dacdat);  // dest address
        DCH5CSIZ = 2;  // 2 byte cell transfer on event
        DCH5ECONbits.CHSIRQ = 9;  // TMR2 is event
        DCH5ECONbits.SIRQEN = 1;
        DCH5CONbits.CHAEN = 1;  // run block after block!
        DCH5CONbits.CHEN = 1;
    }

    T2CONSET = _T2CON_ON_MASK;
    return true;
}

void set_capturing_pin(bool capturing)
{
    pin_set(PIN_E2, pin_type_digital_output, capturing);
}

void set_waiting_pin(bool waiting)
{
    pin_set(PIN_E3, pin_type_digital_output, waiting);
}

// Arm run_stop, then ack the capture's command line and discard host input
// until terminal_command_discard(false). run_stop is set before the ack, so
// a Ctrl-C arriving once the host sees the ack is not overwritten.
void capture_begin(void)
{
    run_stop = 1;
    main_command = NULL;
    terminal_command_ack_discard();
}

// Clock, pin and route setup for an analog capture: unroute OC1-OC6 from their
// output pins while the OCs act as internal ADC triggers. With trigger (scope),
// also make a0-a8 outputs for the post-trigger test pattern and raise the
// waiting indicator pin. Without (stream), leave a0-a8 alone and clear the
// waiting pin, which main() lights at boot. Undone by capture_oc_release().
void capture_board_claim(bool trigger)
{
    configure_pmd_once();

    if (trigger) {
        declare_scope_pins();
    } else {
        pin_declare(PIN_E2, pin_type_digital_output);
        pin_declare(PIN_E3, pin_type_digital_output);
    }

    set_capturing_pin(false);
    set_waiting_pin(trigger);

    pin_oc_unroute();
}

// Turn OC1..OC4 (adc triggers) off, route OC1-OC6 back to their output
// pins and drop the capturing/waiting indicator pins.
void capture_oc_release(void)
{
    // N.B. turn OCs off before reassigning to pins!
    OC_OFF(1, while(OC1CONbits.ON));
    OC_OFF(2, while(OC2CONbits.ON));
    OC_OFF(3, while(OC3CONbits.ON));
    OC_OFF(4, while(OC4CONbits.ON));

    pin_oc_route();

    set_capturing_pin(false);  // we are no longer capturing
    set_waiting_pin(false);  // we are no longer waiting for trigger
}

void stop_T3(void)
{
   T3CONCLR = _T3CON_ON_MASK;
   while(T3CONbits.ON);
}

void start_T3(void)
{
    T3CONSET = _T3CON_ON_MASK;
}

// enable adc dma and all 5 interleaved adcs; dma first so no result is missed
void enable_adc_dma(void)
{
    ADCDSTATbits.DMAEN = 1;
    ADCCON3bits.DIGEN0 = 1;      // Enable ADC
    ADCCON3bits.DIGEN1 = 1;      // Enable ADC
    ADCCON3bits.DIGEN2 = 1;      // Enable ADC
    ADCCON3bits.DIGEN3 = 1;      // Enable ADC
    ADCCON3bits.DIGEN4 = 1;      // Enable ADC
}

// reverse of enable_adc_dma: stop the adcs, then their dma
void disable_adc_dma(void)
{
    ADCCON3bits.DIGEN0 = 0;      // Disable ADC
    ADCCON3bits.DIGEN1 = 0;      // Disable ADC
    ADCCON3bits.DIGEN2 = 0;      // Disable ADC
    ADCCON3bits.DIGEN3 = 0;      // Disable ADC
    ADCCON3bits.DIGEN4 = 0;      // Disable ADC
    ADCDSTATbits.DMAEN = 0;
}
#define MSPS  18  // approximate target sample rate
#define INTERLEAVE  5  // we interleave results from 5 adcs

// capture buffer geometry; every buffer type below must agree on these
#define ADC_DMABL  7  // ADCCON1bits.DMABL: dma buffer holds 2^ADC_DMABL samples per adc
#define DMA_HALF_SAMPLES  (1 << ADC_DMABL)  // samples per adc in each dmabuffer half
#define BITS_BUFFER_SAMPLES  (2*DMA_HALF_SAMPLES*10)  // samples per adc in bitsbuffer (ten full dmabuffers)
#define ADC_CHUNK_SAMPLES  (INTERLEAVE*DMA_HALF_SAMPLES)  // samples scope_isr copies into adcbuffer at once
// while rebasable, scope_isr steps current back by this (a multiple of the adcbuffer ring) to
// keep it from wrapping; see scope_same_epoch()
#define CURRENT_REBASE  (INTERLEAVE*BITS_BUFFER_SAMPLES*65536)

// Turn output compare n off; settle runs after the module is turned off,
// before anything reuses it (reprogramming it or rerouting its pin).
#define OC_OFF(n, settle) \
    do { \
        OC##n##CONbits.ON = 0; \
        settle; \
    } while (0)

// Configure output compare n as an adc trigger on timer 3: initial low,
// continuous high pulses from compare value r to rs. settle runs after the
// module is turned off and before it is reprogrammed.
#define OC_PULSE_T3(n, r, rs, settle) \
    do { \
        OC_OFF(n, settle); \
        OC##n##CONbits.OCTSEL = 1;  /* timer 3 */ \
        OC##n##CONbits.OCM = 5;  /* initial low, continuous high pulses */ \
        OC##n##R = (r); \
        OC##n##RS = (rs); \
        OC##n##CONbits.ON = 1; \
    } while (0)

typedef enum {
    WAVE_SQUARE,
    WAVE_EKG,
    WAVE_SINE,
    WAVE_TRIANGLE,
    WAVE_COUNT
} WaveShape;

// interrupt handler for the adc dma buffers; not called directly
void
scope_isr(void);

bool wave(WaveShape shape, int hz);
void wave_off(void);
void scope_initialize(void);
void configure_pmd_once(void);
void declare_scope_pins(void);
void reset_buffers(void);
uint get_current(void);
void set_current_rebasable(bool rebasable);
int get_sample_position(void);
void stamp_timer_start(void);
int stamp_timer(void);
void stamp_arm_digital(void);
void stamp_arm_analog(void);
int stamp_get_digital(void);
int stamp_get_analog(void);
void stamp_stop(void);
short(* get_bits_buffer(void))[BITS_BUFFER_SAMPLES];
short* get_adc_buffer(void);
void start_T3(void);
void stop_T3(void);
void enable_adc_dma(void);
void disable_adc_dma(void);
void set_capturing_pin(bool capturing);
void set_waiting_pin(bool waiting);
void capture_begin(void);
void capture_board_claim(bool trigger);
void capture_oc_release(void);
int get_bitbuffer_length(void);
int get_adcbuffer_length(void);

// *** pin.h **********************************************************

// the heartbeat LED pin, or PIN_UNASSIGNED
extern byte pin_heartbeat;

// N.B. pins marked with *** may affect system operation
enum pin_number {  // skeleton may extend this
    PIN_A0,
    PIN_A1,
    PIN_A2,
    PIN_A3,
    PIN_A4,
    PIN_A5,
    PIN_A6,
    PIN_A7,
    PIN_A8,
    PIN_B0,
    PIN_B1,
    PIN_B2,
    PIN_B3,
    PIN_B4,
    PIN_B5,
    PIN_B6,
    PIN_B7,
    PIN_B8,
    PIN_E1,
    PIN_E2,
    PIN_E3,
    PIN_S1,
    PIN_UNASSIGNED,
    PIN_LAST
};

#define PIN_MAX  255  // do not change; PIN_MAX/PIN_LAST may not exceed 255!!!


// this function makes a pin a digital output, without pull-up
void
pin_declare(IN int pin_number);

// this function sets a digital output pin to value
void
pin_set(IN int pin_number, IN int32 value);

extern void
pin_initialize(void);


// *** pin.c **********************************************************
// this file implements basic I/O pin controls.

#include "main.h"

// the heartbeat LED pin; PIN_E1 unless overridden in flash
byte pin_heartbeat = PIN_E1;

// the PIC32 port and bit of each pin
static const struct pin_port_bit {
    char port;
    byte bit;
} pin_port_bits[] = {
    {'B', 7},  // a0
    {'E', 12}, {'E', 13}, {'E', 14}, {'E', 15},  // a1-a4
    {'G', 9}, {'G', 8}, {'G', 7}, {'G', 6},  // a5-a8
    {'B', 4}, {'B', 5}, {'B', 6},  // b0-b2
    {'B', 10}, {'B', 11}, {'B', 12}, {'B', 13}, {'B', 14}, {'B', 15},  // b3-b8
    {'C', 6},  // e1
    {'A', 4}, {'A', 10},  // e2-e3
    {'C', 7},  // s1
};

// this function returns the PIC32 port of a pin, and its bit in *offset;
// 0 for an invalid pin
static
char
pin_port(IN int pin_number, uint32 *offset)
{
    if (pin_number < 0 || pin_number >= PIN_UNASSIGNED) {
        assert(0);
        *offset = 0;
        return 0;
    }
    *offset = pin_port_bits[pin_number].bit;
    return pin_port_bits[pin_number].port;
}

// this function makes a pin a digital output, without pull-up
void
pin_declare(IN int pin_number)
{
    uint32 offset;

    if (pin_number == PIN_UNASSIGNED) {
        return;
    }

    switch (pin_port(pin_number, &offset)) {
        case 'A':
            CNPUACLR = 1 << offset;
            ANSELACLR = 1 << offset;
            TRISACLR = 1 << offset;
            break;
        case 'B':
            CNPUBCLR = 1 << offset;
            ANSELBCLR = 1 << offset;
            TRISBCLR = 1 << offset;
            break;
        case 'C':
            CNPUCCLR = 1 << offset;
            ANSELCCLR = 1 << offset;
            TRISCCLR = 1 << offset;
            break;
        case 'E':
            CNPUECLR = 1 << offset;
            ANSELECLR = 1 << offset;
            TRISECLR = 1 << offset;
            break;
        case 'G':
            CNPUGCLR = 1 << offset;
            ANSELGCLR = 1 << offset;
            TRISGCLR = 1 << offset;
            break;
        default:
            break;
    }
}

// this function sets a digital output pin to value
void
pin_set(IN int pin_number, IN int32 value)
{
    uint32 offset;

    if (pin_number == PIN_UNASSIGNED) {
        return;
    }

    // set the PIC32 pin to value
    switch (pin_port(pin_number, &offset)) {
        case 'A':
            if (value) {
                LATASET = 1 << offset;
            } else {
                LATACLR = 1 << offset;
            }
            break;
        case 'B':
            if (value) {
                LATBSET = 1 << offset;
            } else {
                LATBCLR = 1 << offset;
            }
            break;
        case 'C':
            if (value) {
                LATCSET = 1 << offset;
            } else {
                LATCCLR = 1 << offset;
            }
            break;
        case 'E':
            if (value) {
                LATESET = 1 << offset;
            } else {
                LATECLR = 1 << offset;
            }
            break;
        case 'G':
            if (value) {
                LATGSET = 1 << offset;
            } else {
                LATGCLR = 1 << offset;
            }
            break;
        default:
            break;
    }
}

extern void
pin_initialize(void)
{
    int32 pin;

    cassert(PIN_LAST <= PIN_MAX);
    cassert(LENGTHOF(pin_port_bits) == PIN_UNASSIGNED);

    // the pin mapping the removed I2C and QSPI drivers restored here; kept so
    // boot leaves the pins as before (revisit on hardware). Not OC2/OC4 to
    // a7/a6 (RG7/RG8): those are adc triggers, pulsing during every capture.
    I2C1CONbits.ON = false;
    SPI2CON = 0;
    RPB4R = 4;  // SDO2 -> RB4
    SDI2R = 1;  // RB5 -> SDI2
    SS2R = 3;  // RB10 -> SS2

    // N.B. ports ABC setup in fleascope-hal.c; ports EG (a1-a8) here, as digital inputs
    //      without pull-ups: they are user-facing, and a 7-22 kOhm pull-up biases circuits
    //      wired to them, as it did on the port B inputs (bug #3, I2C). Their pull-ups were
    //      first removed in 2.27e because they upset the shared ADC scan of a1-a8, which no
    //      longer exists.
    TRISE = 0xffff;
    ANSELE = 0x0000;

    TRISG = 0xffff;
    ANSELG = 0x0000;

    // load the heartbeat pin from flash (parameter word 6, once the safemode pin, is reserved)
    pin = params_get(PARAM_ASSIGNMENTS_BEGIN);
    if (pin >= 0 && pin < PIN_LAST) {
        pin_heartbeat = (byte)pin;
    }
    pin_declare(pin_heartbeat);
}


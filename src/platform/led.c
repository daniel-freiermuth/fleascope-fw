// *** led.c **********************************************************
// this file implements basic LED controls.

#include "main.h"

static int led_count;
static int last_led_count;


void
led_unknown_progress(void)
{
    led_count++;
}

// this function turns the LED on or off.
static
void
led_set(int on)
{
    pin_set(pin_assignments[pin_assignment_heartbeat], pin_type_digital_output, on);
}

void
led_timer_poll(void)
{
    static int calls;

    calls++;

    // normal led processing
    if (led_count != last_led_count) {
        led_set(calls%2);  // blink fast
        last_led_count = led_count;
    } else {
        led_set((calls/4)%2);  // blink slow
    }
}


// this function displays a diagnostic code on a LED, forever, one blink group
// per digit of value in the given base, starting from top_divisor.
static
void
led_blink_code(uint32 value, uint32 base, uint32 top_divisor)
{
    uint32 i;
    uint32 j;
    int inv;

    if (debugger_attached) {
        asm_halt();
    } else {
        splx(7);

        inv = 0;
        for (;;) {
            for (i = top_divisor; i > 0; i /= base) {
                if (value < i) {
                    continue;
                }
                j = (value/i)%base;
                if (! j) {
                    j = base;
                }
                while (j--) {
                    led_set(1^inv);
                    delay(200);
                    led_set(0^inv);
                    delay(200);
                }
                delay(1000);
            }
            delay(3000);
            inv = ! inv;
            led_set(0^inv);
            delay(3000);
        }
    }
}

// this function displays a decimal diagnostic code on a LED.
void
led_line(int line)
{
    led_blink_code((uint32)line, 10, 1000);
}

// this function displays a hexadecimal diagnostic code on a LED.
void
led_hex(uint32 hex)
{
    led_blink_code(hex, 16, 0x10000000);
}


// this function initializes the led module.
void
led_initialize(void)
{
    pin_assign(pin_assignment_heartbeat, pin_assignments[pin_assignment_heartbeat]);
    pin_set(pin_assignments[pin_assignment_heartbeat], pin_type_digital_output, true);
}


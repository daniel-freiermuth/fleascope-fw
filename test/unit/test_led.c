// SPDX-License-Identifier: Parity-7.0.0
// Host unit tests for the crash blink codes of src/platform/led.c: led_hex()
// shows the CP0 Cause register from the exception handlers, one blink group
// per hex digit (a zero digit blinks 16 times), and led_line() a decimal line
// number. Cause bit 31 (BD) is set when the faulting instruction is in a
// branch delay slot.
//
// led.c is compiled into this test with the heartbeat pin faked. The blink
// code repeats forever; the test leaves it with longjmp() at the 3-second
// pause that ends the first round.

#include <setjmp.h>
#include <stdint.h>
#include <string.h>

#include "unity.h"

#include "main.h"  // test/host/main.h

// ---- what led.c uses from the firmware's main.h, pin.h and util.h

#define IN
#define asm_halt()  // NULL

#include "pin.h"
// led_unknown_progress() is declared in test/host/main.h, too
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "led.h"
#pragma GCC diagnostic pop

bool debugger_attached;
byte pin_assignments[pin_assignment_max];

static jmp_buf round_end;

static int groups[16];  // blinks per digit in the first round
static int ngroups;
static int blinks;

int
splx(int level)
{
    (void)level;
    return 0;
}

void
pin_assign(int assign, int pin)
{
    (void)assign;
    (void)pin;
}

void
pin_set(IN int pin_number, IN int pin_type, IN int32 value)
{
    (void)pin_number;
    (void)pin_type;
    if (value) {
        blinks++;
    }
}

// 1000 ms ends a digit's blink group, 3000 ms the round
void
delay(int32 ms)
{
    if (ms == 1000) {
        TEST_ASSERT_LESS_THAN_INT(16, ngroups);
        groups[ngroups++] = blinks;
        blinks = 0;
    } else if (ms == 3000) {
        longjmp(round_end, 1);
    }
}

#include "led.c"  // src/platform/led.c

void
setUp(void)
{
    memset(groups, 0, sizeof(groups));
    ngroups = 0;
    blinks = 0;
}

void
tearDown(void)
{
}

// Cause with BD set and ExcCode 7 (data bus error): all 8 digits blink
static void
test_hex_with_bit_31_set_blinks_every_digit(void)
{
    static const int expected[] = { 8, 16, 16, 16, 16, 16, 1, 12 };

    if (! setjmp(round_end)) {
        led_hex(0x8000001Cu);
    }
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ngroups);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, groups, LENGTHOF(expected));
}

// leading zero digits are not shown
static void
test_hex_skips_leading_zero_digits(void)
{
    static const int expected[] = { 1, 12 };

    if (! setjmp(round_end)) {
        led_hex(0x1C);
    }
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ngroups);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, groups, LENGTHOF(expected));
}

static void
test_line_blinks_decimal_digits(void)
{
    static const int expected[] = { 2, 10, 7 };

    if (! setjmp(round_end)) {
        led_line(207);
    }
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ngroups);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, groups, LENGTHOF(expected));
}

int
main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_hex_with_bit_31_set_blinks_every_digit);
    RUN_TEST(test_hex_skips_leading_zero_digits);
    RUN_TEST(test_line_blinks_decimal_digits);
    return UNITY_END();
}

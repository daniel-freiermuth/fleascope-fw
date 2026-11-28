// SPDX-License-Identifier: Parity-7.0.0
// Host unit tests for src/platform/led.c: the diagnostic codes the crash
// paths blink on the heartbeat LED. led_hex() shows the CP0 Cause register
// from the exception handlers in src/main.c, led_line() the source line of a
// failed assert(). Each digit is a group of short blinks (a zero digit blinks
// base times), groups are separated by a 1 s pause, and the code ends with a
// 3 s pause before the LED inverts and the code repeats forever.
//
// led.c is compiled into this test. The fake delay() counts the blinks of
// each digit and ends the run at the first 3 s pause, after one full code.

#include <setjmp.h>
#include <string.h>

#include "unity.h"

#include "main.h"  // test/host/main.h

// ---- what led.c uses from the firmware's main.h

#define IN
#define asm_halt()  TEST_FAIL_MESSAGE("halted for a debugger")

#include "pin.h"

// led.h's functions but led_unknown_progress(), which test/host/main.h declares
void
led_timer_poll(void);

void
led_line(int line);

void
led_hex(uint32 hex);

void
led_initialize(void);

bool debugger_attached;
byte pin_assignments[pin_assignment_max];

#include "../../src/platform/led.c"

// ---- fakes

static int digits[16];  // blinks of each digit shown so far
static int ndigits;
static int blinks;      // delay(200)s of the digit being shown, two per blink
static int level;
static jmp_buf code_done;

int
splx(int level_in)
{
    int old = level;

    level = level_in;
    return old;
}

void
pin_set(IN int pin_number, IN int pin_type, IN int32 value)
{
    (void)pin_number;
    (void)pin_type;
    (void)value;
}

void
pin_assign(int assign, int pin)
{
    (void)assign;
    (void)pin;
}

void
delay(int32 ms)
{
    switch (ms) {
        case 200:
            blinks++;
            break;
        case 1000:
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, blinks%2, "blink not finished");
            TEST_ASSERT_LESS_THAN_INT_MESSAGE((int)LENGTHOF(digits), ndigits, "too many digits");
            digits[ndigits++] = blinks/2;
            blinks = 0;
            break;
        case 3000:
            TEST_ASSERT_EQUAL_INT_MESSAGE(0, blinks, "digit without a pause");
            longjmp(code_done, 1);
        default:
            TEST_FAIL_MESSAGE("unexpected delay");
    }
}

void
setUp(void)
{
    memset(digits, 0, sizeof(digits));
    ndigits = 0;
    blinks = 0;
    level = 0;
}

void
tearDown(void)
{
}

#define SHOW(call)  do { if (! setjmp(code_done)) { call; TEST_FAIL_MESSAGE("code did not end"); } } while (0)

// ---- tests

// a Cause without BD: ExcCode 4 (address error on load) shows as 1, 0
static void
test_hex_shows_cause_from_its_top_nonzero_digit(void)
{
    static const int expected[] = { 1, 16 };

    SHOW(led_hex(0x00000010u));
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ndigits);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, digits, LENGTHOF(expected));
}

// Cause.BD (bit 31) is set when the faulting instruction is in a branch delay
// slot; the code still shows every digit, ExcCode included
static void
test_hex_shows_cause_with_branch_delay_bit(void)
{
    static const int expected[] = { 8, 16, 16, 16, 16, 16, 1, 16 };

    SHOW(led_hex(0x80000010u));
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ndigits);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, digits, LENGTHOF(expected));
    TEST_ASSERT_EQUAL_INT(7, level);
}

static void
test_hex_shows_all_eight_digits(void)
{
    static const int expected[] = { 15, 15, 15, 15, 15, 15, 15, 15 };

    SHOW(led_hex(0xFFFFFFFFu));
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ndigits);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, digits, LENGTHOF(expected));
}

static void
test_line_shows_decimal_digits(void)
{
    static const int expected[] = { 1, 10, 3 };

    SHOW(led_line(103));
    TEST_ASSERT_EQUAL_INT(LENGTHOF(expected), ndigits);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, digits, LENGTHOF(expected));
}

int
main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_hex_shows_cause_from_its_top_nonzero_digit);
    RUN_TEST(test_hex_shows_cause_with_branch_delay_bit);
    RUN_TEST(test_hex_shows_all_eight_digits);
    RUN_TEST(test_line_shows_decimal_digits);
    return UNITY_END();
}

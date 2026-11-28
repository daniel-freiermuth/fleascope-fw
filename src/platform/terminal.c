#include "main.h"

bool terminal_echo = true;

static terminal_command_cbfn command_cbfn;
static terminal_ctrlc_cbfn ctrlc_cbfn;

static bool discard;
static char command[BASIC_INPUT_LINE_SIZE];

// this buffer holds the extra command characters provided by the inbound
// transport beyond the end of the current comamnd.
static char extra[64];

static byte hist_in;
static byte hist_out;
static bool hist_first = true;

#define NHIST  8
#define HISTWRAP(x)  (((unsigned)(x))%NHIST)
static char history[NHIST][BASIC_INPUT_LINE_SIZE];

static int ki;
static char keys[8];
static int cursor;

// this buffer holds the tail of the line that still has to be reprinted
// after we insert characters in the middle of the line
static char tail[BASIC_INPUT_LINE_SIZE];

// this buffer holds characters queued by an isr to be echoed later by
// terminal_poll().
static char echo[BASIC_INPUT_LINE_SIZE*2];

// where the screen's cursor was in the line when echo was last empty
static int echo_origin;

// a piece of echo did not fit: the rest of the packet's echo is dropped and
// the line is redrawn by echo_redraw() once the packet is done
static bool echo_lost;

// queue s[0..n) to be echoed. keys that arrive before terminal_poll() runs
// can queue more than echo holds; then this piece and every later one is
// dropped, so the screen never shows a line the command does not hold.
static void
echo_addn(const char *s, size_t n)
{
    size_t len = strlen(echo);

    if (echo_lost) {
        return;
    }
    if (len + n < sizeof(echo)) {
        memcpy(echo+len, s, n);
        echo[len+n] = '\0';
    } else {
        echo_lost = true;
    }
}

// append s to the pending echo buffer
static void
echo_append(const char *s)
{
    echo_addn(s, strlen(s));
}

void
terminal_print(const byte *buffer, int length)
{
    assert(gpl() == 0);

    led_unknown_progress();

    if (cdcacm_attached && cdcacm_active) {
        cdcacm_print(buffer, length);
    }
}

// *** line editor ***

enum keys {
    KEY_RIGHT,
    KEY_LEFT,
    KEY_UP,
    KEY_DOWN,
    KEY_HOME,
    KEY_END,
    KEY_BS,
    KEY_BS_DEL,
    KEY_DEL
};

struct keycode {
    char keys[7];
    byte code;
};

static const struct keycode keycodes[] = {
    { "\033[C", KEY_RIGHT },
    { "\033[D", KEY_LEFT },
    { "\033[A", KEY_UP },
    { "\033[B", KEY_DOWN },
    { "\033[H", KEY_HOME },
    { "\033[1~", KEY_HOME },
    { "\033[K", KEY_END },
    { "\033[4~", KEY_END },
    { "\010", KEY_BS },
    { "\177", KEY_BS_DEL },  // ambiguous
    { "\033[3~", KEY_DEL },

    // Everything prior to this line is indexed by "enum keys" values.
    // Aliases for keys must follow this line.

    { "\006", KEY_RIGHT }, // ctrl-f
    { "\002", KEY_LEFT }, // ctrl-b
    { "\020", KEY_UP }, // ctrl-p
    { "\016", KEY_DOWN }, // ctrl-n
    { "\001", KEY_HOME }, // ctrl-a
    { "\005", KEY_END } // ctrl-e
};

#define KEYS_RIGHT  "\033[%dC"
#define KEYS_LEFT  "\033[%dD"
#define KEY_DELETE  "\033[P"
#define KEY_CLEAR  "\033[K"

// move the terminal cursor back to column 0 of the command line
static void
echo_cursor_home(void)
{
    char seq[16];

    if (cursor) {
        snprintf(seq, sizeof(seq), KEYS_LEFT, cursor);
        echo_append(seq);
        cursor = 0;
    }
}

// replace the queued echo with a redraw of the whole line, after echo_lost.
// none of echo has reached the screen, so it still shows the line as it was
// at echo_origin. the redraw is at most 5+3+71+5 bytes, so it always fits.
// end leaves the cursor at the end of the line, as Enter does.
static void
echo_redraw(bool end)
{
    char seq[16];
    int len;

    echo[0] = '\0';
    echo_lost = false;
    if (echo_origin) {
        snprintf(seq, sizeof(seq), KEYS_LEFT, echo_origin);
        echo_append(seq);
    }
    echo_append(KEY_CLEAR);
    echo_append(command);
    len = (int)strlen(command);
    if (! end && len != cursor) {
        snprintf(seq, sizeof(seq), KEYS_LEFT, len-cursor);
        echo_append(seq);
    }
}

// reprint the tail left by an insert and move the cursor back, so the
// screen shows the whole line before the next key acts on it
static void
echo_tail(void)
{
    char seq[16];

    if (tail[0]) {
        echo_append(tail);
        snprintf(seq, sizeof(seq), KEYS_LEFT, (int)strlen(tail));
        echo_append(seq);
        tail[0] = '\0';
    }
}

// this function implements the command line editing functionality
// of the console, by accumulating one character at a time from the
// console.
static
void
accumulate(char c)
{
    int i;
    int n;
    char seq[16];
    int orig;
    int again;

    assert(gpl() >= SPL_USB || gpl() >= SPL_IRQ4);

    if (c == '\003' || c == '\025') { // Clear line on ctrl-c or ctrl-u.
        echo_tail();
        echo_cursor_home();
        echo_append(KEY_CLEAR);
        command[0] = '\0';
        ki = 0;
        return;
    }

    do {
        again = false;

        keys[ki++] = c;
        keys[ki] = '\0';
        assert((size_t)ki < sizeof(keys));

        for (i = 0; i < (int)LENGTHOF(keycodes); i++) {
            if (! strncmp(keycodes[i].keys, keys, (size_t)ki)) {
                // potential match
                if (keycodes[i].keys[ki]) {
                    // partial match
                    return;
                }

                // full match
                echo_tail();
                switch (keycodes[i].code) {
                    case KEY_RIGHT:
                        if ((size_t)cursor < strlen(command)) {
                            echo_append(keycodes[KEY_RIGHT].keys);
                            cursor++;
                        }
                        break;
                    case KEY_LEFT:
                        if (cursor) {
                            echo_append(keycodes[KEY_LEFT].keys);
                            cursor--;
                        }
                        break;

                    case KEY_UP:
                    case KEY_DOWN:
                        if (keycodes[i].code == KEY_UP) {
                            if (hist_first) {
                                hist_out = HISTWRAP(hist_in-1);
                            } else {
                                hist_out = HISTWRAP(hist_out-1);
                            }
                        } else {
                            hist_out = HISTWRAP(hist_out+1);
                        }
                        hist_first = false;
                        for (n = 0; n < NHIST; n++) {
                            if (history[hist_out][0]) {
                                break;
                            }
                            if (keycodes[i].code == KEY_UP) {
                                hist_out = HISTWRAP(hist_out-1);
                            } else {
                                hist_out = HISTWRAP(hist_out+1);
                            }
                        }
                        if (n != NHIST) {
                            echo_cursor_home();
                            echo_append(KEY_CLEAR);
                            strcpy(command, history[hist_out]);

                            // reprint the line
                            echo_append(command);
                            cursor = (int)strlen(command);
                        }
                        break;
                    case KEY_HOME:
                        echo_cursor_home();
                        break;
                    case KEY_END:
                        if ((int)strlen(command) != cursor) {
                            snprintf(seq, sizeof(seq), KEYS_RIGHT, (int)strlen(command)-cursor);
                            echo_append(seq);
                            cursor = (int)strlen(command);
                        }
                        break;
                    case KEY_BS_DEL:
                    case KEY_BS:
                        if (cursor) {
                            echo_append(keycodes[KEY_LEFT].keys);
                            echo_append(KEY_DELETE);
                            cursor--;
                            memmove(command+cursor, command+cursor+1, sizeof(command)-(size_t)cursor-1);
                        }
                        break;
                    case KEY_DEL:
                        if (command[cursor]) {
                            echo_append(KEY_DELETE);
                            memmove(command+cursor, command+cursor+1, sizeof(command)-(size_t)cursor-1);
                        }
                        break;
                    default:
                        assert(0);
                        break;
                }
                ki = 0;
                return;
            }
        }

        // no match

        // if we had already accumulated characters...
        if (ki > 1) {
            // we'll have to go around again
            ki--;
            again = true;
        }

        // process printable characters
        orig = cursor;
        for (i = 0; i < ki; i++) {
            if (isprint(keys[i])) {
                n = (int)strlen(command);
                if ((size_t)n < sizeof(command)-1) {
                    memmove(command+cursor+1, command+cursor, (size_t)(n+1-cursor));
                    command[cursor] = keys[i];
                    cursor++;
                    assert((size_t)cursor <= sizeof(command)-1);
                }
            }
        }

        if (cursor > orig) {
            // print the new characters
            echo_addn(command+orig, (size_t)(cursor-orig));

            // N.B. the remainder of the line still needs to be reprinted!
            strcpy(tail, command+cursor);
        }

        ki = 0;
    } while (again);
}

// N.B. if this routine returns false, cdcacm will drop the ball and we'll
// call cdcacm_command_ack() later to pick it up again.
static bool
terminal_receive_internal(byte *buffer, int length)
{
    int i;
    int j;
    char c;
    static byte term;

    led_unknown_progress();

    // allow \n or \r to terminate lines, but not both
    j = 0;
    for (i = 0; i < length; i++) {
        c = (char)buffer[i];
        if (c == '\n' || c == '\r') {
            if (! term || term == (byte)c) {
                buffer[j] = '\r';
                j++;
            }
            if (! term) {
                term = (byte)c;
            } else {
                term = 0;
            }
        } else {
            buffer[j] = (byte)c;
            j++;
            term = 0;
        }
    }
    // N.B. we just rewrote buffer and may have shortened length!
    length = j;


    // accumulate commands
    for (j = 0; j < length; j++) {
        if (buffer[j] == '\003') {
            assert(ctrlc_cbfn);
            ctrlc_cbfn();
        }

        // discard here
        if (! discard) {
            if (buffer[j] == '\r') {
                // this is a delayed reprint
                echo_append(tail);
                tail[0] = '\0';
                if (echo_lost) {
                    echo_redraw(true);
                }

                if (strcmp(history[HISTWRAP(hist_in-1)], command) != 0) {
                    strcpy(history[hist_in], command);
                    hist_in = HISTWRAP(hist_in+1);
                }

                // save extra for later; buffer is extra itself when
                // terminal_command_ack() parses it, so the copy may overlap
                assert(length >= j+1);
                memmove(extra, buffer+j+1, (size_t)(length-(j+1)));
                extra[length-(j+1)] = '\0';

                assert(command_cbfn);
                command_cbfn(command);

                // wait for terminal_command_ack();
                return false;
            } else {
                accumulate((char)buffer[j]);
            }
        }
    }

    // this is a delayed reprint
    echo_tail();
    if (echo_lost) {
        echo_redraw(false);
    }

    return true;
}

bool
terminal_receive(byte *buffer, int length)
{
    return terminal_receive_internal(buffer, length);
}

// this function causes us to discard typed characters while a capture
// is running, except Ctrl-C.
void
terminal_command_discard(bool discard_in)
{
    discard = discard_in;
}

// this function acknowledges receipt of an FTDI command from upper
// level code.
void
terminal_command_ack(bool edit)
{
    int x;
    bool boo;

    ki = 0;
    hist_first = true;

    if (! edit) {
        memset(command, 0, sizeof(command));
        cursor = 0;
    } else {
        printf("%s", command);
        cursor = (int)strlen(command);
    }
    echo_origin = cursor;

    // if we had extra left over from last time...
    if (extra[0]) {
        // process it now
        x = splx(5);
        boo = terminal_receive_internal((byte *)extra, (int)strlen(extra));
        splx(x);
        if (! boo) {
            // we just issued another command
            return;
        }
    }

    cdcacm_command_ack();
}

// this function acknowledges a capture command's line and discards what
// the host sends until terminal_command_discard(false), except Ctrl-C.
// discard is set first, so a line that came in the same packet as the
// capture's is dropped instead of becoming the next command, and the
// endpoint is re-armed, so Ctrl-C reaches the capture.
void
terminal_command_ack_discard(void)
{
    discard = true;
    terminal_command_ack(false);
}

// this function is called by upper level code in response to an
// FTDI command error.
void
terminal_command_error(int offset)
{
    int i;
    char buffer[2+BASIC_INPUT_LINE_SIZE+1];

    assert(offset < BASIC_INPUT_LINE_SIZE);
    // assert() compiles away in release builds; keep the caret inside buffer anyway.
    if (offset >= BASIC_INPUT_LINE_SIZE) {
        offset = BASIC_INPUT_LINE_SIZE-1;
    }

    offset += 2;  // prompt -- revisit, this is decided elsewhere!

    if (offset >= 10) {
        strcpy(buffer, "error -");
        for (i = 7; i < offset; i++) {
            buffer[i] = ' ';
        }
        buffer[i++] = '^';
        assert((size_t)i < sizeof(buffer));
        // cppcheck-suppress arrayIndexOutOfBoundsCond ; offset <= BASIC_INPUT_LINE_SIZE-1+2 above, so i <= sizeof(buffer)-1
        buffer[i] = '\0';
    } else {
        for (i = 0; i < offset; i++) {
            buffer[i] = ' ';
        }
        buffer[i++] = '^';
        assert((size_t)i < sizeof(buffer));
        // cppcheck-suppress arrayIndexOutOfBoundsCond ; offset <= BASIC_INPUT_LINE_SIZE-1+2 above, so i <= sizeof(buffer)-1
        buffer[i] = '\0';
        strcat(buffer, " - error");
    }
    printf("%s\n", buffer);
}

// deliver any pending echo characters the isr stack accumulated
// or forward characters from terminal_receive_internal().
void
terminal_poll(void)
{
    int x;
    char copy[BASIC_INPUT_LINE_SIZE*2];

    assert(gpl() == 0);

    x = splx(5);
    strcpy(copy, echo);
    assert(strlen(copy) < sizeof(copy));
    echo[0] = '\0';
    echo_origin = cursor;
    splx(x);

    if (terminal_echo && copy[0]) {
        terminal_print((byte *)copy, (int)strlen(copy));
    }


    os_yield();
}

void
terminal_register(terminal_command_cbfn command_in, terminal_ctrlc_cbfn ctrlc)
{
    command_cbfn = command_in;
    ctrlc_cbfn = ctrlc;
}

// SPDX-License-Identifier: Parity-7.0.0
// Host unit tests for the EP0 control-transfer state machine in usb_isr()
// (src/platform/usb.c), the only code between the host and every reply:
// splitting a data stage into packets, truncating it to wLength, ending it
// with a zero-length packet (0b2bb72), OUT data stages, SET_ADDRESS timing,
// data toggles, SET_CONFIGURATION and the bulk data toggles it restarts,
// SET_FEATURE(ENDPOINT_HALT), the STALLs of a halted endpoint and
// CLEAR_FEATURE and SET_CONFIGURATION ending them,
// GET_CONFIGURATION, GET_INTERFACE and GET_STATUS in and out of the
// configured state, the recipients GET_STATUS takes and its wLength,
// bus reset, output across a suspend and resume and a second suspend, the
// hostname and serial number patched into the '@' and '#' string
// descriptor templates, class
// and vendor data stages kept inside EP0's data_buffer whatever wLength the
// host sends, the STALL of a standard, class or vendor request the
// device does not support and of every class or vendor request before the
// device is configured; a SETUP or an OUT status stage while an IN data or
// status stage is pending; and the byte count of a bulk OUT packet that
// usb_isr() hands to cdcacm.
//
// usb.c is compiled into this test with the USB controller simulated. The
// test plays the controller and the host: a token uses the buffer descriptor
// the controller's own ping-pong pointer selects, must find it armed (OWN)
// by the driver, writes back the byte count and PID like the controller and
// runs usb_isr() once. An IN token on an unarmed descriptor is a NAK; a
// token on an armed descriptor with BSTALL is a STALL, which leaves the
// descriptor as it was, sets that endpoint's EPSTALL (U1EPn) and interrupts
// with STALLIF,
// except a SETUP, which the controller takes into it like any other. The
// real cdcacm.c (from the host library) registers the descriptors and the
// class callbacks, so the replies are the ones the firmware sends.
//
// The buffer descriptors hold 32-bit addresses that usb.c casts from
// pointers through int; the Makefile links this test without PIE, so usb.c's
// statics lie below 2 GiB and those casts are exact. U1IR's write-1-to-clear
// is not modeled: each simulated interrupt sets it to the pending flags.

#include <stdint.h>
#include <string.h>

#include "unity.h"

#include "main.h"  // test/host/main.h

#define PACKET_SIZE  64  // EP0's, from cdcacm.c's device descriptor

// ---- what usb.c uses from the firmware's main.h, util.h, timer.h and the XC32 headers

#define __ISR(vector, ipl)
#define MAX(a, b)  ((a) > (b) ? (a) : (b))
#define cassert(predicate)  do { _Static_assert(predicate, #predicate); } while (0)
#define debug_only(x)  do { (x); } while (0)
#define TF_LITTLE(x)  (x)
#define KVA_TO_PA(v)  ((uint32)(v))
#define PA_TO_KVA0(pa)  ((void *)(uintptr)(pa))

// PIC32MK0512GPK064 register bits, as p32mk0512gpk064.h (DFP 1.10.264) defines them
#define _IFS1_USB1IF_MASK        0x00000004
#define _U1OTGCON_OTGEN_MASK     0x00000004
#define _U1OTGCON_DPPULUP_MASK   0x00000080
#define _U1IR_URSTIF_MASK        0x00000001
#define _U1IR_TRNIF_MASK         0x00000008
#define _U1IR_IDLEIF_MASK        0x00000010
#define _U1IR_STALLIF_MASK       0x00000080
#define _U1IE_URSTIE_MASK        0x00000001
#define _U1IE_TRNIE_MASK         0x00000008
#define _U1IE_IDLEIE_MASK        0x00000010
#define _U1IE_STALLIE_MASK       0x00000080
#define _U1STAT_PPBI_MASK        0x00000004
#define _U1STAT_DIR_MASK         0x00000008
#define _U1CON_USBEN_MASK        0x00000001
#define _U1CON_PPBRST_MASK       0x00000002
#define _U1CON_TOKBUSY_MASK      0x00000020
#define _U1EP0_EPHSHK_MASK       0x00000001
#define _U1EP0_EPSTALL_MASK      0x00000002
#define _U1EP0_EPTXEN_MASK       0x00000004
#define _U1EP0_EPRXEN_MASK       0x00000008
#define _U1EP0_EPCONDIS_MASK     0x00000010

static volatile uint32 U1IR, U1IE, U1CON, U1OTGCON, U1ADDR, U1STAT;
static volatile uint32 U1EP0, U1EP1, U1EP2, U1EP3;
static volatile uint32 U1BDTP1, U1BDTP2, U1BDTP3;
static volatile uint32 IFS1CLR;
static volatile struct { uint32 USBPWR; } U1PWRCbits;
static volatile struct { uint32 USB1IE; } IEC1bits;
static volatile struct { uint32 USB1IP, USB1IS; } IPC8bits;
static const uint32 DEVSN0 = 0x0badf00du, DEVSN1 = 0x89abcdefu, DEVSN2 = 0, DEVSN3 = 0x01234567u;

static volatile int32 ticks;

// ---- fakes for what usb.c and cdcacm.c call

volatile int32 msecs;

static const char *hostname;

const char *
params_get_name(void)
{
    return hostname;
}

void
led_unknown_progress(void)
{
}

int
gpl(void)
{
    return 0;
}

// runs once, the next time interrupts are enabled: an interrupt that was
// pending while the code under test ran at splx(5)
static void (*on_unmask)(void);

int
splx(int level)
{
    void (*isr)(void) = on_unmask;

    if (! level && isr) {
        on_unmask = NULL;
        isr();
    }
    return 0;
}

void
delay(int32 ms)
{
    (void)ms;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpointer-to-int-cast"
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"
#pragma GCC diagnostic ignored "-Wconversion"
#include "usb.c"  // src/platform/usb.c
#pragma GCC diagnostic pop

// ---- the controller and the host

static bool odd_bd[ENDPOINTS][2];  // the controller's ping-pong pointers, [endpoint][tx]

static volatile struct bdt *
current_bd(int endpoint, int tx)
{
    return MYBDT(endpoint, tx, odd_bd[endpoint][tx]);
}

static bool
armed(int endpoint, int tx)
{
    return current_bd(endpoint, tx)->flags & BD_FLAGS_OWN;
}

static bool
stalled(int endpoint, int tx)
{
    return armed(endpoint, tx) && (current_bd(endpoint, tx)->flags & BD_FLAGS_STALL);
}

// the endpoint control register U1EPn
static volatile uint32 *
ep_register(int endpoint)
{
    static volatile uint32 *const registers[ENDPOINTS] = { &U1EP0, &U1EP1, &U1EP2, &U1EP3 };

    return registers[endpoint];
}

// a token found its descriptor stalled: the controller answers STALL,
// leaves the descriptor armed as it was, sets the endpoint's EPSTALL
// (PIC32 FRM section 27, BSTALL) and interrupts; EP0's is cleared by the
// isr, a halted endpoint's stays until its halt is cleared
static void
stall(int endpoint, int tx)
{
    TEST_ASSERT_TRUE_MESSAGE(stalled(endpoint, tx), tx ? "IN token not STALLed" : "OUT token not STALLed");
    *ep_register(endpoint) |= _U1EP0_EPSTALL_MASK;
    U1IR = _U1IR_STALLIF_MASK;
    usb_isr();
    if (! endpoint) {
        TEST_ASSERT_FALSE_MESSAGE(U1EP0 & _U1EP0_EPSTALL_MASK, "EP0 stall status not cleared");
    }
    TEST_ASSERT_TRUE_MESSAGE(stalled(endpoint, tx), "stall ended before the next SETUP");
}

// the token on the current descriptor completed: write it back; returns the
// U1STAT the controller queues for it
static uint32
write_back(int endpoint, int tx, int pid, int bc)
{
    volatile struct bdt *bd;
    uint32 stat;

    bd = current_bd(endpoint, tx);
    bd->flags = BD_FLAGS_BC_ENC(bc)|(bd->flags & BD_FLAGS_DATA)|(pid << 2);
    stat = (uint32)(endpoint << 4)|(tx ? _U1STAT_DIR_MASK : 0)|(odd_bd[endpoint][tx] ? _U1STAT_PPBI_MASK : 0);
    odd_bd[endpoint][tx] = ! odd_bd[endpoint][tx];
    return stat;
}

static void
interrupt(uint32 stat)
{
    U1STAT = stat;
    U1IR = _U1IR_TRNIF_MASK;
    usb_isr();
}

// the token on the current descriptor completed: write it back and interrupt
static void
complete(int endpoint, int tx, int pid, int bc)
{
    interrupt(write_back(endpoint, tx, pid, bc));
}

// what the device sent for one IN token
struct packet {
    int length;
    bool data1;
    byte bytes[PACKET_SIZE];
};

static void
host_in(int endpoint, struct packet *packet)
{
    volatile struct bdt *bd;

    TEST_ASSERT_TRUE_MESSAGE(armed(endpoint, 1), "IN token NAKed");
    TEST_ASSERT_FALSE_MESSAGE(stalled(endpoint, 1), "IN token STALLed");
    bd = current_bd(endpoint, 1);
    packet->length = BD_FLAGS_BC_DEC(bd->flags);
    packet->data1 = bd->flags & BD_FLAGS_DATA;
    TEST_ASSERT_LESS_OR_EQUAL_INT(PACKET_SIZE, packet->length);
    if (packet->length) {
        memcpy(packet->bytes, bd->buffer, (size_t)packet->length);
    }
    complete(endpoint, 1, TOKEN_IN, packet->length);
}

// sends an OUT packet; returns the data toggle the device armed it with
static bool
host_out(int endpoint, const byte *bytes, int length)
{
    volatile struct bdt *bd;
    bool data1;

    TEST_ASSERT_TRUE_MESSAGE(armed(endpoint, 0), "OUT token NAKed");
    TEST_ASSERT_FALSE_MESSAGE(stalled(endpoint, 0), "OUT token STALLed");
    bd = current_bd(endpoint, 0);
    TEST_ASSERT_LESS_OR_EQUAL_INT(BD_FLAGS_BC_DEC(bd->flags), length);
    data1 = bd->flags & BD_FLAGS_DATA;
    if (length) {
        memcpy(bd->buffer, bytes, (size_t)length);
    }
    complete(endpoint, 0, TOKEN_OUT, length);
    return data1;
}

// sends an OUT packet longer than the device armed for, the way the PIC32
// FRM (DS61126F, section 27) has the controller take it: the data is
// truncated to the armed byte count, but the packet is accepted; bc is
// written back as the length on the wire, the worst case for the device
static void
host_out_overlong(int endpoint, const byte *bytes, int length)
{
    volatile struct bdt *bd;

    TEST_ASSERT_TRUE_MESSAGE(armed(endpoint, 0), "OUT token NAKed");
    bd = current_bd(endpoint, 0);
    TEST_ASSERT_GREATER_THAN_INT(BD_FLAGS_BC_DEC(bd->flags), length);
    memcpy(bd->buffer, bytes, (size_t)BD_FLAGS_BC_DEC(bd->flags));
    complete(endpoint, 0, TOKEN_OUT, length);
}

// EP0's OUT descriptor takes the next SETUP: 8 bytes into setup_buffer, DATA0
// or, without DTS, either toggle
static void
assert_setup_descriptor(void)
{
    volatile struct bdt *bd;

    TEST_ASSERT_TRUE_MESSAGE(armed(0, 0), "no SETUP armed");
    bd = current_bd(0, 0);
    TEST_ASSERT_EQUAL_INT(SETUP_SIZE, BD_FLAGS_BC_DEC(bd->flags));
    TEST_ASSERT_FALSE_MESSAGE((bd->flags & BD_FLAGS_DTS) && (bd->flags & BD_FLAGS_DATA), "SETUP not armed with DATA0");
    TEST_ASSERT_EQUAL_PTR(&setup_buffer, bd->buffer);
}

// EP0 is armed for the next SETUP, and for nothing else
static void
assert_setup_armed(void)
{
    assert_setup_descriptor();
    TEST_ASSERT_FALSE_MESSAGE(stalled(0, 0), "SETUP armed stalled");
    TEST_ASSERT_FALSE_MESSAGE(armed(0, 1), "IN armed while waiting for a SETUP");
}

// EP0 rejected the request (a Request Error): the data or status stage the
// host tries next is STALLed, in either direction, and the next SETUP is
// taken
static void
assert_ep0_stalled(void)
{
    assert_setup_descriptor();
    TEST_ASSERT_TRUE_MESSAGE(stalled(0, 0), "OUT not STALLed");
    TEST_ASSERT_TRUE_MESSAGE(stalled(0, 1), "IN not STALLed");
}

// a SETUP goes into EP0's OUT descriptor; returns the U1STAT of it
static uint32
write_back_setup(const struct setup *setup)
{
    assert_setup_descriptor();
    memcpy(current_bd(0, 0)->buffer, setup, sizeof(*setup));
    U1CON |= _U1CON_TOKBUSY_MASK;  // the controller stops processing tokens after a SETUP
    return write_back(0, 0, TOKEN_SETUP, SETUP_SIZE);
}

static void
interrupt_setup(uint32 stat)
{
    interrupt(stat);
    TEST_ASSERT_FALSE_MESSAGE(U1CON & _U1CON_TOKBUSY_MASK, "token processing not resumed after SETUP");
}

static void
host_setup(byte requesttype, byte request, uint16 value, uint16 index, uint16 length)
{
    struct setup setup = { requesttype, request, value, index, length };

    if (stalled(0, 0)) {
        assert_ep0_stalled();
    } else {
        assert_setup_armed();
    }
    interrupt_setup(write_back_setup(&setup));
}

// the host gives up on a control transfer whose IN data or status stage is
// pending, and sends the SETUP of the next one
static void
host_setup_abandoning(byte requesttype, byte request, uint16 value, uint16 index, uint16 length)
{
    struct setup setup = { requesttype, request, value, index, length };

    TEST_ASSERT_TRUE_MESSAGE(armed(0, 1), "no IN stage pending");
    TEST_ASSERT_FALSE_MESSAGE(stalled(0, 0), "SETUP armed stalled");
    interrupt_setup(write_back_setup(&setup));
}

static void
host_reset(void)
{
    memset(odd_bd, 0, sizeof(odd_bd));  // the driver's PPBRST
    U1IR = _U1IR_URSTIF_MASK;
    usb_isr();
}

// the last control transfer's data stage and status stage
static struct packet packets[4];
static int npackets;
static byte reply[sizeof(packets)/sizeof(packets[0])*PACKET_SIZE];
static int nreply;
static bool status_data1;

// IN tokens until the device NAKs, the way a host reads a data stage it
// does not know the length of
static void
data_stage_in(void)
{
    npackets = nreply = 0;
    while (armed(0, 1)) {
        TEST_ASSERT_LESS_THAN_INT_MESSAGE(LENGTHOF(packets), npackets, "data stage does not end");
        host_in(0, &packets[npackets]);
        memcpy(reply+nreply, packets[npackets].bytes, (size_t)packets[npackets].length);
        nreply += packets[npackets].length;
        npackets++;
    }
}

static void
status_stage_out(void)
{
    int flags;

    TEST_ASSERT_TRUE_MESSAGE(armed(0, 0), "no OUT status stage armed");
    flags = current_bd(0, 0)->flags;
    // the device takes a DATA1 packet: it expects that toggle, or either
    status_data1 = (flags & BD_FLAGS_DATA) || ! (flags & BD_FLAGS_DTS);
    host_out(0, NULL, 0);
    assert_setup_armed();
}

static void
status_stage_in(void)
{
    struct packet packet;

    host_in(0, &packet);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, packet.length, "IN status stage is not a zero-length packet");
    status_data1 = packet.data1;
    assert_setup_armed();
}

static void
control_read(byte requesttype, byte request, uint16 value, uint16 index, uint16 length)
{
    host_setup(requesttype, request, value, index, length);
    data_stage_in();
    status_stage_out();
}

static void
get_descriptor(byte type, byte index, uint16 length)
{
    control_read(0x80, REQUEST_GET_DESCRIPTOR, (uint16)(type << 8 | index), 0, length);
}

// the host enumerates the device: SET_ADDRESS, then SET_CONFIGURATION(1);
// class requests go to an interface, which exists only from then on
static void
configure(void)
{
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    status_stage_in();
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
}

// ---- the class callback cdcacm registered, recorded

static usb_control_cbfn cdcacm_control;
static int control_calls;
static int control_length;
static byte control_data[sizeof(endpoints[0].data_buffer)];

static int
record_control(const struct setup *setup, byte *buffer, int length)
{
    control_calls++;
    control_length = length;
    if (! (setup->requesttype & 0x80) && length) {
        memcpy(control_data, buffer, (size_t)length);
    }
    return cdcacm_control(setup, buffer, length);
}

static int receive_calls;
static int receive_length;
static byte receive_data[PACKET_SIZE];

static bool
on_receive(byte *buffer, int length)
{
    receive_calls++;
    receive_length = length;
    if (length <= (int)sizeof(receive_data)) {
        memcpy(receive_data, buffer, (size_t)length);
    }
    return true;
}

void
setUp(void)
{
    TEST_ASSERT_TRUE_MESSAGE((uintptr)&endpoints < 0x80000000u, "test_usb must be linked without PIE");

    hostname = "Flea-Scope";
    control_calls = 0;
    receive_calls = 0;

    usb_initialize();
    cdcacm_register(on_receive);
    cdcacm_control = control_transfer_cbfn;
    control_transfer_cbfn = record_control;
    host_reset();
}

void
tearDown(void)
{
}

// ---- tests

// a 31-character hostname makes the product string exactly 64 bytes: the
// host asked for more, so a zero-length packet must end the data stage or
// the host waits for its control timeout (0b2bb72)
static void
test_full_packet_reply_shorter_than_wlength_ends_with_zlp(void)
{
    hostname = "abcdefghijklmnopqrstuvwxyz01234";

    get_descriptor(STRING_DESCRIPTOR, 2, 255);

    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packets[0].length);
    TEST_ASSERT_EQUAL_INT(0, packets[1].length);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_FALSE(packets[1].data1);
    TEST_ASSERT_EQUAL_INT(64, reply[0]);
    TEST_ASSERT_EQUAL_INT(STRING_DESCRIPTOR, reply[1]);
    for (int i = 0; i < 31; i++) {
        TEST_ASSERT_EQUAL_INT(hostname[i], reply[2+2*i]);
        TEST_ASSERT_EQUAL_INT(0, reply[3+2*i]);
    }
}

// the host asked for exactly 64 bytes: it moves to the status stage after
// the full packet, so a zero-length packet would be one it never reads
static void
test_full_packet_reply_of_exactly_wlength_has_no_zlp(void)
{
    hostname = "abcdefghijklmnopqrstuvwxyz01234";

    get_descriptor(STRING_DESCRIPTOR, 2, 64);

    TEST_ASSERT_EQUAL_INT(1, npackets);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packets[0].length);
}

// the 67-byte configuration descriptor is a full packet and a short one; the
// short packet ends the data stage
static void
test_configuration_descriptor_is_split_into_64_and_3_bytes(void)
{
    get_descriptor(CONFIGURATION_DESCRIPTOR, 0, 255);

    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packets[0].length);
    TEST_ASSERT_EQUAL_INT(3, packets[1].length);
    TEST_ASSERT_EQUAL_INT(67, configuration_descriptor_length);
    TEST_ASSERT_EQUAL_INT(67, reply[2]);  // wTotalLength
    TEST_ASSERT_EQUAL_MEMORY(configuration_descriptor, reply, 67);
}

// hosts read the first 8 bytes of the device descriptor and the first 9 of
// the configuration descriptor before the rest; the reply stops at wLength
static void
test_wlength_shorter_than_the_descriptor_truncates_the_reply(void)
{
    get_descriptor(DEVICE_DESCRIPTOR, 0, 8);
    TEST_ASSERT_EQUAL_INT(1, npackets);
    TEST_ASSERT_EQUAL_INT(8, nreply);
    TEST_ASSERT_EQUAL_MEMORY(device_descriptor, reply, 8);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, reply[7]);  // bMaxPacketSize0

    get_descriptor(CONFIGURATION_DESCRIPTOR, 0, 9);
    TEST_ASSERT_EQUAL_INT(1, npackets);
    TEST_ASSERT_EQUAL_INT(9, nreply);
    TEST_ASSERT_EQUAL_MEMORY(configuration_descriptor, reply, 9);
}

// a data stage starts with DATA1 and alternates; the status stage is DATA1;
// the next SETUP is armed with DATA0, whatever the previous transfer's
// packet count left the toggle at
static void
test_data_toggles_restart_for_every_control_transfer(void)
{
    get_descriptor(CONFIGURATION_DESCRIPTOR, 0, 255);
    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_FALSE(packets[1].data1);
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(1, npackets);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(CONFIGURATION_DESCRIPTOR, 0, 255);
    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_FALSE(packets[1].data1);
    TEST_ASSERT_TRUE(status_data1);
}

// the SET_ADDRESS status stage still goes to address 0: the new address
// takes effect only once it completes, and only once
static void
test_set_address_takes_effect_after_its_status_stage(void)
{
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);
}

// in the address state a new non-zero address replaces the old one, and
// address 0 returns the device to the default state (USB 2.0 9.4.6)
static void
test_set_address_in_the_address_state_replaces_the_address(void)
{
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);

    host_setup(0x00, REQUEST_SET_ADDRESS, 40, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT32(40, U1ADDR);

    host_setup(0x00, REQUEST_SET_ADDRESS, 0, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(40, U1ADDR);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);
}

// a bus reset cuts off a SET_ADDRESS before its status stage: the device is
// back in the default state at address 0 (USB 2.0 9.1.1.3), and the address
// that never took effect must not take effect at a later status stage either
static void
test_set_address_cut_off_by_a_bus_reset_is_dropped(void)
{
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    host_reset();
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);
}

// SET_LINE_CODING's 7 bytes reach cdcacm only after the OUT data stage, then
// the device answers with an IN status stage; GET_LINE_CODING reads them back
static void
test_set_line_coding_reaches_cdcacm_after_its_data_stage(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 1, 2, 7 };  // 115200 2 stop even 7 bit

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(0, control_calls);
    TEST_ASSERT_FALSE(armed(0, 1));

    TEST_ASSERT_TRUE(host_out(0, coding, sizeof(coding)));  // DATA1
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(coding), control_length);
    TEST_ASSERT_EQUAL_MEMORY(coding, control_data, sizeof(coding));

    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// an OUT data stage longer than a packet is received into one buffer and
// handed over once, after its last packet
static void
test_out_data_stage_over_two_packets_is_handed_over_whole(void)
{
    byte command[70];

    for (int i = 0; i < (int)sizeof(command); i++) {
        command[i] = (byte)(i+1);
    }

    configure();
    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, sizeof(command));
    TEST_ASSERT_TRUE(host_out(0, command, PACKET_SIZE));  // DATA1
    TEST_ASSERT_EQUAL_INT(0, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(command)-PACKET_SIZE, BD_FLAGS_BC_DEC(current_bd(0, 0)->flags));

    TEST_ASSERT_FALSE(host_out(0, command+PACKET_SIZE, sizeof(command)-PACKET_SIZE));  // DATA0
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(command), control_length);
    TEST_ASSERT_EQUAL_MEMORY(command, control_data, sizeof(command));

    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
}

static void
test_set_configuration_attaches_cdcacm(void)
{
    uint32 count;

    TEST_ASSERT_FALSE(cdcacm_attached);
    count = cdcacm_attached_count;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    TEST_ASSERT_TRUE(cdcacm_attached);
    TEST_ASSERT_EQUAL_UINT32(count+1, cdcacm_attached_count);
}

// a bus reset in the middle of a data stage detaches cdcacm, forgets the
// half-sent reply and the address, and waits for a SETUP again
static void
test_bus_reset_detaches_and_rearms_setup(void)
{
    static const byte command[1] = { '\r' };
    struct packet packet;

    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    status_stage_in();
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, command, sizeof(command));
    TEST_ASSERT_TRUE(cdcacm_attached);
    TEST_ASSERT_TRUE(cdcacm_active);

    host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
    host_in(0, &packet);
    TEST_ASSERT_TRUE(armed(0, 1));  // the last 3 bytes

    host_reset();

    TEST_ASSERT_FALSE(cdcacm_attached);
    TEST_ASSERT_FALSE(cdcacm_active);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);
    assert_setup_armed();

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_MEMORY(device_descriptor, reply, 18);
}

// ---- the '@' (hostname) and '#' (serial number) string templates
//
// USB 2.0 9.4.3 and 9.6.7: the reply to a read of wLength bytes is the first
// wLength bytes of the descriptor, and bLength (byte 0) is the whole
// descriptor's length, so a host may read 2 bytes and then bLength bytes
// (macOS always does; Linux usb_string_sub falls back to it)

#define STRING_MANUFACTURER  1
#define STRING_PRODUCT       2
#define STRING_SERIAL        3

// the UTF-16LE string descriptor of s
static int
expected_string(const char *s, byte *descriptor)
{
    int n;

    n = 2;
    for (; *s; s++) {
        descriptor[n++] = (byte)*s;
        descriptor[n++] = 0;
    }
    descriptor[0] = (byte)n;
    descriptor[1] = STRING_DESCRIPTOR;
    return n;
}

// a 2-byte read reports the length of the patched descriptor; reading that
// many bytes then returns the whole hostname
static void
test_product_length_probe_then_read(void)
{
    byte expected[256];
    int length;

    hostname = "a-twenty-char-name-x";
    length = expected_string(hostname, expected);
    TEST_ASSERT_EQUAL_INT(42, length);

    get_descriptor(STRING_DESCRIPTOR, STRING_PRODUCT, 2);
    TEST_ASSERT_EQUAL_INT(2, nreply);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, reply, 2);

    get_descriptor(STRING_DESCRIPTOR, STRING_PRODUCT, reply[0]);
    TEST_ASSERT_EQUAL_INT(length, nreply);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, reply, length);
}

// the longest hostname (31 characters) probes as the full 64 bytes
static void
test_product_length_probe_of_longest_hostname(void)
{
    byte expected[256];

    hostname = "abcdefghijklmnopqrstuvwxyz01234";
    TEST_ASSERT_EQUAL_INT(64, expected_string(hostname, expected));

    get_descriptor(STRING_DESCRIPTOR, STRING_PRODUCT, 2);
    TEST_ASSERT_EQUAL_INT(2, nreply);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, reply, 2);
}

// a 1-byte read is the first byte of the patched descriptor
static void
test_product_one_byte_read(void)
{
    get_descriptor(STRING_DESCRIPTOR, STRING_PRODUCT, 1);
    TEST_ASSERT_EQUAL_INT(1, nreply);
    TEST_ASSERT_EQUAL_INT(2+2*strlen("Flea-Scope"), reply[0]);
}

// the serial number replaces the '#' template, also in a 2-byte read
static void
test_serial_length_probe_then_read(void)
{
    byte expected[256];
    int length;

    length = expected_string(usb_serial, expected);
    TEST_ASSERT_EQUAL_INT(50, length);

    get_descriptor(STRING_DESCRIPTOR, STRING_SERIAL, 2);
    TEST_ASSERT_EQUAL_INT(2, nreply);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, reply, 2);

    get_descriptor(STRING_DESCRIPTOR, STRING_SERIAL, reply[0]);
    TEST_ASSERT_EQUAL_INT(length, nreply);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(expected, reply, length);
}

// a string without a template is returned as it is, even when the previous
// reply left '#' where its first character would be
static void
test_plain_string_is_not_patched(void)
{
    hostname = "#abc";
    get_descriptor(STRING_DESCRIPTOR, STRING_PRODUCT, 255);
    TEST_ASSERT_EQUAL_INT(10, nreply);
    TEST_ASSERT_EQUAL_INT('#', reply[2]);

    get_descriptor(STRING_DESCRIPTOR, STRING_MANUFACTURER, 2);
    TEST_ASSERT_EQUAL_INT(2, nreply);
    TEST_ASSERT_EQUAL_INT(54, reply[0]);  // "github.com/rtestardi/pages"
    TEST_ASSERT_EQUAL_INT(STRING_DESCRIPTOR, reply[1]);
}

// ---- class and vendor data stages longer than EP0's data_buffer

// the state of the interrupt and bulk endpoints follows EP0's data_buffer in
// endpoints[]: a data stage that runs past the buffer lands there
static struct endpoint other_endpoints[ENDPOINTS-1];

static void
save_other_endpoints(void)
{
    memcpy(other_endpoints, endpoints+1, sizeof(other_endpoints));
}

static void
assert_other_endpoints_unchanged(void)
{
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(other_endpoints, endpoints+1, sizeof(other_endpoints), "endpoints 1..3 overwritten");
}

// a class OUT data stage that fills data_buffer exactly still reaches the
// class callback, whole
static void
test_class_out_data_up_to_the_buffer_reaches_the_callback(void)
{
    byte command[sizeof(endpoints[0].data_buffer)];

    for (int i = 0; i < (int)sizeof(command); i++) {
        command[i] = (byte)(i+1);
    }
    configure();
    save_other_endpoints();

    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, sizeof(command));
    host_out(0, command, PACKET_SIZE);
    TEST_ASSERT_EQUAL_INT(0, control_calls);
    host_out(0, command+PACKET_SIZE, sizeof(command)-PACKET_SIZE);
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(command), control_length);
    TEST_ASSERT_EQUAL_MEMORY(command, control_data, sizeof(command));

    status_stage_in();
    assert_other_endpoints_unchanged();
}

// a class OUT request with wLength 255: every packet stays in data_buffer,
// the data the buffer cannot hold is dropped, the class callback gets the
// request without it, the status stage completes and the next request is
// taken
static void
test_class_out_longer_than_the_buffer_is_dropped(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0, 0, 8 };  // 115200 8N1
    byte command[255];

    memset(command, 0xee, sizeof(command));
    configure();
    save_other_endpoints();

    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, sizeof(command));
    for (int offset = 0; offset < (int)sizeof(command); offset += PACKET_SIZE) {
        host_out(0, command+offset, MIN(PACKET_SIZE, (int)sizeof(command)-offset));
        assert_other_endpoints_unchanged();
    }
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(0, control_length);
    status_stage_in();

    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(2, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(coding), control_length);
    TEST_ASSERT_EQUAL_MEMORY(coding, control_data, sizeof(coding));
    status_stage_in();
    assert_other_endpoints_unchanged();
}

// a class OUT request with wLength shorter than a packet: EP0 is armed for
// wLength, not a full packet, so a host that sends more than it announced
// can't push data_offset past data_length and the next packet past
// data_buffer
static void
test_class_out_shorter_than_a_packet_is_armed_for_wlength(void)
{
    static const byte command[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };

    configure();
    save_other_endpoints();

    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, sizeof(command));
    TEST_ASSERT_TRUE_MESSAGE(armed(0, 0), "no OUT data stage armed");
    TEST_ASSERT_EQUAL_INT_MESSAGE(sizeof(command), BD_FLAGS_BC_DEC(current_bd(0, 0)->flags), "OUT data stage armed for more than wLength");

    host_out(0, command, sizeof(command));
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(command), control_length);
    TEST_ASSERT_EQUAL_MEMORY(command, control_data, sizeof(command));
    status_stage_in();
    assert_other_endpoints_unchanged();
}

// a host that sends more than its wLength in the data stage: the device
// takes wLength of it, hands that to the class callback and runs the status
// stage, whatever byte count the controller writes back
static void
test_class_out_past_wlength_takes_wlength(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 0, 0, 8 };  // 115200 8N1
    byte command[PACKET_SIZE];

    for (int i = 0; i < (int)sizeof(command); i++) {
        command[i] = (byte)(i+1);
    }
    configure();
    save_other_endpoints();

    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, 10);
    host_out_overlong(0, command, sizeof(command));
    assert_other_endpoints_unchanged();
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(10, control_length);
    TEST_ASSERT_EQUAL_MEMORY(command, control_data, 10);
    status_stage_in();

    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(2, control_calls);
    TEST_ASSERT_EQUAL_MEMORY(coding, control_data, sizeof(coding));
    status_stage_in();
    assert_other_endpoints_unchanged();
}

// a host that sends one packet longer than a full packet in an 80-byte data
// stage: only the packet's armed 64 bytes count, so the stage waits for the
// rest instead of handing the class callback bytes the host never delivered
static void
test_class_out_packet_past_packetsize_counts_what_was_armed(void)
{
    byte command[sizeof(endpoints[0].data_buffer)];

    for (int i = 0; i < (int)sizeof(command); i++) {
        command[i] = (byte)(i+1);
    }
    configure();
    memset(endpoints[0].data_buffer, 0x55, sizeof(endpoints[0].data_buffer));  // a previous transfer's leftovers
    save_other_endpoints();

    host_setup(0x21, 0x00 /*SEND_ENCAPSULATED_COMMAND*/, 0, 0, sizeof(command));
    host_out_overlong(0, command, sizeof(command));
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, control_calls, "data stage ended on bytes never received");
    host_out(0, command+PACKET_SIZE, sizeof(command)-PACKET_SIZE);
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(command), control_length);
    TEST_ASSERT_EQUAL_MEMORY(command, control_data, sizeof(command));
    status_stage_in();
    assert_other_endpoints_unchanged();
}

// a non-compliant host sends an OUT packet where the device waits for a
// SETUP, after an OUT data stage and after a request without one: it is
// dropped, the class callback is not called with it as a setup, and EP0
// waits for a SETUP again
static void
test_out_packet_in_place_of_a_setup_is_dropped(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 1, 2, 7 };  // 115200 2 stop even 7 bit
    static const byte forged[SETUP_SIZE] = { 0x21, 0x22 /*SET_CONTROL_LINE_STATE*/, 3, 0, 0, 0, 0, 0 };

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();
    TEST_ASSERT_EQUAL_INT(1, control_calls);

    host_out(0, forged, sizeof(forged));
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    assert_setup_armed();

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(0, forged, sizeof(forged));
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    assert_setup_armed();

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// SET_LINE_CODING with wLength 0: there is no data stage and no buffer, so
// cdcacm keeps the line coding it had (a 7-byte copy would read NULL)
static void
test_set_line_coding_without_data_keeps_the_coding(void)
{
    static const byte coding[7] = { 0x80, 0x25, 0x00, 0x00, 0, 1, 7 };  // 9600 7O1

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();

    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(2, control_calls);
    TEST_ASSERT_EQUAL_INT(0, control_length);
    status_stage_in();

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// SET_LINE_CODING with wLength 3: data_buffer holds 3 bytes from the host
// and a previous transfer's leftovers after them, so cdcacm keeps the line
// coding it had instead of taking 7 bytes from it
static void
test_set_line_coding_shorter_than_a_coding_keeps_the_coding(void)
{
    static const byte coding[7] = { 0x00, 0x4b, 0x00, 0x00, 0, 2, 8 };  // 19200 8E1
    static const byte partial[3] = { 0x00, 0xc2, 0x01 };

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();
    memset(endpoints[0].data_buffer, 0x55, sizeof(endpoints[0].data_buffer));  // a previous transfer's leftovers

    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(partial));
    host_out(0, partial, sizeof(partial));
    TEST_ASSERT_EQUAL_INT(2, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(partial), control_length);
    status_stage_in();

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// GET_LINE_CODING with wLength 0: there is no data stage, so the transfer
// ends with its IN status stage
static void
test_get_line_coding_with_wlength_0_has_no_data_stage(void)
{
    configure();
    host_setup(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 0);
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
}

// GET_LINE_CODING with wLength past a coding: the reply is the 7-byte
// coding, not the rest of data_buffer's leftovers from a previous transfer
static void
test_get_line_coding_longer_than_a_coding_replies_only_the_coding(void)
{
    static const byte coding[7] = { 0x00, 0x4b, 0x00, 0x00, 0, 2, 8 };  // 19200 8E1

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();
    memset(endpoints[0].data_buffer, 0x55, sizeof(endpoints[0].data_buffer));  // a previous transfer's leftovers

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 64);
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// GET_LINE_CODING with wLength 3: the host gets the coding's first 3 bytes
static void
test_get_line_coding_shorter_than_a_coding_replies_its_start(void)
{
    static const byte coding[7] = { 0x00, 0x4b, 0x00, 0x00, 0, 2, 8 };  // 19200 8E1

    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();

    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 3);
    TEST_ASSERT_EQUAL_INT(3, nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, 3);
}

// a class IN request with wLength 255: cdcacm's GET_ENCAPSULATED_RESPONSE
// gets no more than data_buffer holds, more than a packet, and clears it
// all; the host gets those zeros back, no more, and EP0 takes the next
// request
static void
test_class_in_longer_than_the_buffer_stays_in_it(void)
{
    static const byte zeros[sizeof(endpoints[0].data_buffer)];

    configure();
    save_other_endpoints();
    memset(endpoints[0].data_buffer, 0x55, sizeof(endpoints[0].data_buffer));  // a previous transfer's leftovers

    control_read(0xa1, 0x01 /*GET_ENCAPSULATED_RESPONSE*/, 0, 0, 255);

    assert_other_endpoints_unchanged();
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(endpoints[0].data_buffer), control_length);
    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_EQUAL_INT(sizeof(endpoints[0].data_buffer), nreply);
    TEST_ASSERT_EQUAL_MEMORY(zeros, reply, sizeof(zeros));

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
}

// GET_ENCAPSULATED_RESPONSE with wLength 65, one byte past a packet: a
// reply of 65 zeros, in a full packet and a 1-byte one
static void
test_get_encapsulated_response_past_a_packet_is_cleared(void)
{
    static const byte zeros[PACKET_SIZE+1];

    configure();
    memset(endpoints[0].data_buffer, 0x55, sizeof(endpoints[0].data_buffer));  // a previous transfer's leftovers

    control_read(0xa1, 0x01 /*GET_ENCAPSULATED_RESPONSE*/, 0, 0, PACKET_SIZE+1);

    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE+1, control_length);
    TEST_ASSERT_EQUAL_INT(2, npackets);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE+1, nreply);
    TEST_ASSERT_EQUAL_MEMORY(zeros, reply, sizeof(zeros));
}

// ---- bulk OUT packets

// a host that sends a bulk OUT packet longer than the endpoint's 64-byte
// wMaxPacketSize: cdcacm gets the 64 bytes the packet was armed for, never
// the byte count the controller writes back, and the next packet as it is
static void
test_bulk_out_packet_past_packetsize_hands_over_what_was_armed(void)
{
    static const byte line[] = "ok\r";
    byte data[200];

    for (int i = 0; i < (int)sizeof(data); i++) {
        data[i] = (byte)(i+1);
    }

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_TRUE_MESSAGE(armed(bulk_out_ep, 0), "no bulk OUT armed");
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, BD_FLAGS_BC_DEC(current_bd(bulk_out_ep, 0)->flags));

    host_out_overlong(bulk_out_ep, data, sizeof(data));
    TEST_ASSERT_EQUAL_INT(1, receive_calls);
    TEST_ASSERT_EQUAL_INT_MESSAGE(PACKET_SIZE, receive_length, "receive callback handed bytes never received");
    TEST_ASSERT_EQUAL_MEMORY(data, receive_data, PACKET_SIZE);

    host_out(bulk_out_ep, line, sizeof(line)-1);
    TEST_ASSERT_EQUAL_INT(2, receive_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(line)-1, receive_length);
    TEST_ASSERT_EQUAL_MEMORY(line, receive_data, sizeof(line)-1);
}

// ---- CLEAR_FEATURE(ENDPOINT_HALT)

// the host clears a halt to recover a bulk endpoint (or resets the pipe:
// WinUsb_ResetPipe, libusb_clear_halt): its data toggle restarts at DATA0
// (USB 2.0 9.4.5), the request is acknowledged, and the bulk OUT packet
// cdcacm had already armed takes the host's next packet, DATA0, and then
// DATA1
static void
test_clear_endpoint_halt_resets_the_endpoints_toggles(void)
{
    static const byte line[] = "ok\r";

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, line, sizeof(line)-1);
    TEST_ASSERT_EQUAL_INT(BD_FLAGS_DATA, endpoints[bulk_out_ep].toggle[0]);

    host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, bulk_out_ep, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
    TEST_ASSERT_EQUAL_INT(0, endpoints[bulk_out_ep].toggle[0]);
    TEST_ASSERT_EQUAL_INT(0, endpoints[bulk_out_ep].toggle[1]);

    TEST_ASSERT_FALSE_MESSAGE(host_out(bulk_out_ep, line, sizeof(line)-1), "first bulk OUT after CLEAR_FEATURE armed with DATA1");
    TEST_ASSERT_EQUAL_INT(2, receive_calls);
    TEST_ASSERT_TRUE_MESSAGE(host_out(bulk_out_ep, line, sizeof(line)-1), "bulk OUT toggles do not alternate");
}

// clearing the halt of bulk IN restarts it at DATA0 too: the packets armed
// before it go out as DATA0 and then DATA1
static void
test_clear_endpoint_halt_restarts_bulk_in_at_data0(void)
{
    static const byte command[1] = { '\r' };
    byte line[PACKET_SIZE+3];
    struct packet packet;

    memset(line, 'x', sizeof(line));

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    // cdcacm prints only once the host has sent a packet
    host_out(bulk_out_ep, command, sizeof(command));
    cdcacm_print(line, 1);
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_FALSE(packet.data1);

    // two packets armed, DATA1 and DATA0
    cdcacm_print(line, sizeof(line));

    host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, 0x80|bulk_in_ep, 0);
    status_stage_in();

    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packet.length);
    TEST_ASSERT_FALSE_MESSAGE(packet.data1, "first bulk IN after CLEAR_FEATURE sent as DATA1");
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(3, packet.length);
    TEST_ASSERT_TRUE_MESSAGE(packet.data1, "bulk IN toggles do not alternate");
}

// wIndex comes from the host: an endpoint number past the device's table
// (4..15, IN or OUT) must not be written through, in any build, and is a
// Request Error
static void
test_clear_endpoint_halt_of_an_endpoint_past_the_table_writes_nothing(void)
{
    static const uint16 indexes[] = { ENDPOINTS, 0x8f, 0x0f, 0x80|ENDPOINTS };
    struct endpoint before[ENDPOINTS];
    byte in_ep, out_ep, i_ep;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    memcpy(before, endpoints, sizeof(before));
    in_ep = bulk_in_ep;
    out_ep = bulk_out_ep;
    i_ep = int_ep;

    for (int i = 0; i < (int)LENGTHOF(indexes); i++) {
        host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, indexes[i], 0);
        // a Request Error (USB 2.0 9.4.1): the status stage is STALLed
        assert_ep0_stalled();
        stall(0, 1);
        // EP0's own state moves with every transfer; the others stay put
        TEST_ASSERT_EQUAL_MEMORY(before+1, endpoints+1, sizeof(before)-sizeof(before[0]));
    }
    TEST_ASSERT_EQUAL_INT(in_ep, bulk_in_ep);
    TEST_ASSERT_EQUAL_INT(out_ep, bulk_out_ep);
    TEST_ASSERT_EQUAL_INT(i_ep, int_ep);

    // EP0 still answers
    get_descriptor(DEVICE_DESCRIPTOR, 0, 8);
    TEST_ASSERT_EQUAL_INT(8, nreply);
}

// an endpoint is its number and its direction: wIndex naming a number the
// device has in the other direction (bulk OUT 2, bulk IN 3, interrupt OUT 1)
// or with reserved bits set is an endpoint the device does not have, a
// Request Error, and must not reset the real endpoint's toggles
static void
test_clear_endpoint_halt_of_the_wrong_direction_writes_nothing(void)
{
    uint16 indexes[] = {
        0x80|bulk_out_ep, bulk_in_ep, int_ep,
        0x90|bulk_out_ep, 0x0100|bulk_out_ep, 0x0100|0x80|bulk_in_ep,
    };
    struct endpoint before[ENDPOINTS];

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    // the bulk toggles are DATA1, so a reset would show
    host_out(bulk_out_ep, (const byte *)"x", 1);
    TEST_ASSERT_EQUAL_INT(BD_FLAGS_DATA, endpoints[bulk_out_ep].toggle[0]);
    memcpy(before, endpoints, sizeof(before));

    for (int i = 0; i < (int)LENGTHOF(indexes); i++) {
        host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, indexes[i], 0);
        TEST_ASSERT_EQUAL_MEMORY(before+1, endpoints+1, sizeof(before)-sizeof(before[0]));
        TEST_ASSERT_TRUE_MESSAGE(stalled(0, 1), "status stage not STALLed");
        assert_ep0_stalled();
        stall(0, 1);
    }
}

// until the device is configured, an endpoint other than EP0 is a Request
// Error (USB 2.0 9.4.1): in the address state, after SET_ADDRESS alone and
// again after SET_CONFIGURATION(0), CLEAR_FEATURE(ENDPOINT_HALT) of a bulk or
// interrupt endpoint is STALLed and writes nothing, and of EP0 is acknowledged
static void
test_clear_endpoint_halt_of_an_endpoint_unconfigured_is_stalled(void)
{
    uint16 indexes[] = { bulk_out_ep, 0x80|bulk_in_ep, 0x80|int_ep };
    struct endpoint before[ENDPOINTS];

    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    status_stage_in();

    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
            status_stage_in();
            host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
            status_stage_in();
        }
        memcpy(before, endpoints, sizeof(before));
        for (int i = 0; i < (int)LENGTHOF(indexes); i++) {
            host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, indexes[i], 0);
            TEST_ASSERT_EQUAL_MEMORY(before+1, endpoints+1, sizeof(before)-sizeof(before[0]));
            TEST_ASSERT_TRUE_MESSAGE(stalled(0, 1), "status stage not STALLed");
            assert_ep0_stalled();
            stall(0, 1);
        }

        host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, 0x00, 0);
        status_stage_in();
        TEST_ASSERT_TRUE(status_data1);

        // EP0 still answers
        get_descriptor(DEVICE_DESCRIPTOR, 0, 8);
        TEST_ASSERT_EQUAL_INT(8, nreply);
    }
}

// clearing a halt on EP0 must not touch the toggles of the control transfer
// it arrives on: its status stage is still DATA1
static void
test_clear_endpoint_halt_of_ep0_keeps_the_control_toggles(void)
{
    host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, 0x80, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 8);
    TEST_ASSERT_EQUAL_INT(8, nreply);
}

// ---- Request Errors (USB 2.0 9.2.7): the device STALLs a standard request
// it does not support, instead of acknowledging it, and takes the next one

#define REQUEST_SET_DESCRIPTOR 0x07
#define REQUEST_SET_INTERFACE  0x0b
#define REQUEST_SYNCH_FRAME    0x0c

static const struct setup rejected[] = {
    // no data stage: the IN status stage is STALLed
    { 0x00, REQUEST_SET_FEATURE, 1 /*DEVICE_REMOTE_WAKEUP*/, 0, 0 },
    { 0x02, REQUEST_SET_FEATURE, 0 /*ENDPOINT_HALT*/, 0x81, 0 /*not configured*/ },
    { 0x01, REQUEST_SET_INTERFACE, 0, 0, 0 },
    { 0x00, REQUEST_CLEAR_FEATURE, 1 /*DEVICE_REMOTE_WAKEUP*/, 0, 0 },
    { 0x01, REQUEST_CLEAR_FEATURE, 0, 0, 0 },
    { 0x02, REQUEST_CLEAR_FEATURE, 1 /*not ENDPOINT_HALT*/, 0x81, 0 },
    { 0x00, REQUEST_SET_CONFIGURATION, 2, 0, 0 },
    { 0x00, 0x02 /*reserved*/, 0, 0, 0 },
    // an IN data stage: its first IN token is STALLed
    { 0x80, 0x0d /*unknown*/, 0, 0, 4 },
    { 0x80, REQUEST_GET_DESCRIPTOR, 6 << 8 /*DEVICE_QUALIFIER*/, 0, 10 },
    { 0x80, REQUEST_GET_DESCRIPTOR, 7 << 8 /*OTHER_SPEED_CONFIGURATION*/, 0, 9 },
    { 0x80, REQUEST_GET_DESCRIPTOR, 10 << 8 /*DEBUG, lsusb -v*/, 0, 4 },
    { 0x80, REQUEST_GET_DESCRIPTOR, STRING_DESCRIPTOR << 8 | 4 /*one past the last*/, 0, 255 },
    { 0x80, REQUEST_GET_DESCRIPTOR, STRING_DESCRIPTOR << 8 | 0xee, 0, 255 },
    { 0x81, REQUEST_GET_INTERFACE, 0, 0, 1 /*not configured*/ },
    { 0x81, REQUEST_GET_STATUS, 0, 0, 2 /*not configured*/ },
    { 0x82, REQUEST_GET_STATUS, 0, 0x82, 2 /*not configured*/ },
    { 0x82, REQUEST_GET_STATUS, 0, 0x03, 2 /*not configured*/ },
    { 0x80, REQUEST_GET_STATUS, 1 /*wValue not 0*/, 0, 2 },
    { 0x80, REQUEST_GET_STATUS, 0, 1 /*device wIndex not 0*/, 2 },
    { 0x83, REQUEST_GET_STATUS, 0, 0, 2 /*other recipient*/ },
    { 0x81, REQUEST_GET_CONFIGURATION, 0, 0, 1 /*of an interface*/ },
    { 0x82, REQUEST_GET_CONFIGURATION, 0, 0x82, 1 /*of an endpoint*/ },
    { 0x82, REQUEST_SYNCH_FRAME, 0, 0x81, 2 },
    // an OUT data stage: its first OUT token is STALLed
    { 0x00, REQUEST_SET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18 },
    { 0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, 0x81, 2 },
};

// EP0 rejected a request: the stage the host tries next, IN (tx) or OUT, is
// STALLed, again when the host retries it, and EP0 then answers
// GET_DESCRIPTOR in full, with its usual toggles
static void
assert_stalled_then_recovers(int tx)
{
    assert_ep0_stalled();
    stall(0, tx);
    // a host that retries the stage gets the STALL again
    stall(0, tx);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_MEMORY(device_descriptor, reply, 18);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_TRUE(status_data1);
}

// every rejected request is STALLed in the direction of its next stage
static void
test_unsupported_standard_requests_are_stalled(void)
{
    const struct setup *s;

    for (int i = 0; i < (int)LENGTHOF(rejected); i++) {
        s = &rejected[i];
        host_setup(s->requesttype, s->request, s->value, s->index, s->length);
        assert_stalled_then_recovers(! s->length || (s->requesttype & 0x80));
    }
}

// class and vendor requests cdcacm does not support: a vendor request, a
// class request it does not know, one to another recipient or interface, or
// one in the direction its request does not have
static const struct setup rejected_by_cdcacm[] = {
    // no data stage: the IN status stage is STALLed
    { 0x40, 0x01 /*vendor*/, 0, 0, 0 },
    { 0x41, 0x01 /*vendor*/, 0, 0, 0 },
    { 0x21, 0x7f /*unknown*/, 0, 0, 0 },
    { 0x20, 0x22 /*SET_CONTROL_LINE_STATE, to the device*/, 3, 0, 0 },
    { 0x21, 0x22 /*SET_CONTROL_LINE_STATE, to interface 1*/, 3, 1, 0 },
    { 0x61, 0x22 /*SET_CONTROL_LINE_STATE, reserved type*/, 3, 0, 0 },
    { 0x21, 0x21 /*GET_LINE_CODING, OUT: no buffer to fill*/, 0, 0, 0 },
    // an IN data stage: its first IN token is STALLed
    { 0xc0, 0x01 /*vendor*/, 0, 0, 4 },
    { 0xc1, 0x21 /*vendor*/, 0, 0, 7 },
    { 0xa1, 0x7f /*unknown*/, 0, 0, 2 },
    { 0xa1, 0x21 /*GET_LINE_CODING, of interface 1*/, 0, 1, 7 },
    { 0xa1, 0x20 /*SET_LINE_CODING, IN*/, 0, 0, 7 },
    { 0xa1, 0x00 /*SEND_ENCAPSULATED_COMMAND, IN*/, 0, 0, 4 },
    { 0xa1, 0x22 /*SET_CONTROL_LINE_STATE, IN*/, 0, 0, 2 },
    { 0xa1, 0x23 /*SEND_BREAK, IN*/, 0, 0, 2 },
};

// each is STALLed in the direction of its next stage, in place of a host
// controlled assert or a zero-length IN data stage
static void
test_unsupported_class_and_vendor_requests_are_stalled(void)
{
    const struct setup *s;

    configure();
    for (int i = 0; i < (int)LENGTHOF(rejected_by_cdcacm); i++) {
        s = &rejected_by_cdcacm[i];
        control_calls = 0;
        host_setup(s->requesttype, s->request, s->value, s->index, s->length);
        TEST_ASSERT_EQUAL_INT(1, control_calls);
        assert_stalled_then_recovers(1);
    }
}

// a class or vendor OUT request with a data stage reaches the callback only
// after its data, also one longer than data_buffer, whose data is dropped:
// the data stage is taken, and its IN status stage STALLed
static void
test_unsupported_out_requests_with_data_stall_their_status_stage(void)
{
    static const byte data[100] = { 1, 2, 3, 4, 5, 6, 7 };
    static const struct setup out[] = {
        { 0x40, 0x01 /*vendor*/, 0, 0, 7 },
        { 0x21, 0x7f /*unknown*/, 0, 0, 7 },
        { 0x21, 0x20 /*SET_LINE_CODING, to interface 1*/, 0, 1, 7 },
        { 0x40, 0x01 /*vendor, past data_buffer*/, 0, 0, sizeof(data) },
        { 0x21, 0x7f /*unknown, past data_buffer*/, 0, 0, sizeof(data) },
    };
    const struct setup *s;

    configure();
    for (int i = 0; i < (int)LENGTHOF(out); i++) {
        s = &out[i];
        control_calls = 0;
        host_setup(s->requesttype, s->request, s->value, s->index, s->length);
        for (int offset = 0; offset < s->length; offset += PACKET_SIZE) {
            TEST_ASSERT_EQUAL_INT(0, control_calls);
            host_out(0, data+offset, MIN(PACKET_SIZE, s->length-offset));
        }
        TEST_ASSERT_EQUAL_INT(1, control_calls);
        assert_stalled_then_recovers(1);
    }

    // the line coding is the one it was
    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 7);
    TEST_ASSERT_EQUAL_INT(7, nreply);
    TEST_ASSERT_NOT_EQUAL(0, memcmp(data, reply, 7));
}

// a class or vendor request before the device is configured, after
// SET_ADDRESS alone and after SET_CONFIGURATION(0), goes to an interface
// that does not exist (USB 2.0 9.4.1): it is STALLed in the direction of its
// next stage, an OUT data stage included, without reaching cdcacm, so the
// line coding stays as it was, and EP0 then answers GET_DESCRIPTOR
static void
test_class_requests_unconfigured_are_stalled(void)
{
    static const byte coding[7] = { 0x00, 0x4b, 0x00, 0x00, 0, 2, 8 };  // 19200 8E1
    static const struct setup unconfigured[] = {
        { 0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, 7 },
        { 0x21, 0x20 /*SET_LINE_CODING, no data*/, 0, 0, 0 },
        { 0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 7 },
        { 0x21, 0x22 /*SET_CONTROL_LINE_STATE*/, 3, 0, 0 },
        { 0x21, 0x23 /*SEND_BREAK*/, 0, 0, 0 },
        { 0x40, 0x01 /*vendor*/, 0, 0, 0 },
    };
    const struct setup *s;

    // the coding to keep, set while configured
    configure();
    host_setup(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    host_out(0, coding, sizeof(coding));
    status_stage_in();

    for (int pass = 0; pass < 2; pass++) {
        if (! pass) {
            // the address state after a bus reset and SET_ADDRESS alone
            host_reset();
            host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
            status_stage_in();
        } else {
            configure();
            host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
            status_stage_in();
        }
        for (int i = 0; i < (int)LENGTHOF(unconfigured); i++) {
            s = &unconfigured[i];
            control_calls = 0;
            host_setup(s->requesttype, s->request, s->value, s->index, s->length);
            TEST_ASSERT_EQUAL_INT(0, control_calls);
            // an OUT data stage is STALLed, not received
            assert_stalled_then_recovers(! s->length || (s->requesttype & 0x80));
            TEST_ASSERT_EQUAL_INT(0, control_calls);
        }
    }

    // configured again, the class requests are answered, with the coding
    // set before
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    control_calls = 0;
    control_read(0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(coding), nreply);
    TEST_ASSERT_EQUAL_MEMORY(coding, reply, sizeof(coding));
}

// a SETUP right after a rejected one, before any token of its stages, is
// taken, and a request with no data stage then completes normally
static void
test_setup_right_after_a_rejection_is_taken(void)
{
    host_setup(0x00, REQUEST_SET_FEATURE, 1 /*DEVICE_REMOTE_WAKEUP*/, 0, 0);
    assert_ep0_stalled();

    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);
}

// ---- a control transfer the host ends early (USB 2.0 5.5.5, 8.5.3): a host
// that cancels one or times out sends the next SETUP at any time

// the SETUP of GET_DESCRIPTOR(DEVICE) was taken in place of the rest of the
// transfer before it: it is answered in full, with its usual toggles, and
// EP0 takes the transfer after it
static void
assert_device_descriptor_follows(void)
{
    data_stage_in();
    TEST_ASSERT_EQUAL_INT(1, npackets);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_MEMORY(device_descriptor, reply, 18);
    TEST_ASSERT_TRUE(packets[0].data1);
    status_stage_out();
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(CONFIGURATION_DESCRIPTOR, 0, 255);
    TEST_ASSERT_EQUAL_INT(67, nreply);
    TEST_ASSERT_TRUE(packets[0].data1);
    TEST_ASSERT_FALSE(packets[1].data1);
}

// a SETUP is taken before the first and before the last packet of an IN data
// stage, of a standard and of a class request, and the packet still armed is
// not sent in place of the new reply
static void
test_setup_during_an_in_data_stage_abandons_it(void)
{
    static const struct setup reads[] = {
        { 0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255 },
        { 0xa1, 0x01 /*GET_ENCAPSULATED_RESPONSE*/, 0, 0, PACKET_SIZE+1 },
    };
    const struct setup *s;
    struct packet packet;

    configure();
    for (int i = 0; i < (int)LENGTHOF(reads); i++) {
        s = &reads[i];
        for (int read = 0; read < 2; read++) {
            host_setup(s->requesttype, s->request, s->value, s->index, s->length);
            if (read) {
                host_in(0, &packet);
                TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packet.length);
            }
            host_setup_abandoning(0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18);
            assert_device_descriptor_follows();
        }
    }
}

// the host read all the data but sends no OUT status stage
static void
test_setup_in_place_of_an_out_status_stage_is_taken(void)
{
    host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
    data_stage_in();
    TEST_ASSERT_EQUAL_INT(67, nreply);

    host_setup(0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18);
    assert_device_descriptor_follows();
}

// a SETUP is taken while an IN status stage is pending: of a standard and of
// a class request without a data stage, of reads with wLength 0, and after
// an OUT data stage
static void
test_setup_before_an_in_status_stage_abandons_it(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 1, 2, 7 };  // 115200 2 stop even 7 bit
    static const struct setup requests[] = {
        { 0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0 },
        { 0x80, REQUEST_GET_CONFIGURATION, 0, 0, 0 },
        { 0x21, 0x22 /*SET_CONTROL_LINE_STATE*/, 3, 0, 0 },
        { 0xa1, 0x21 /*GET_LINE_CODING*/, 0, 0, 0 },
        { 0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding) },
    };
    const struct setup *s;

    configure();
    for (int i = 0; i < (int)LENGTHOF(requests); i++) {
        s = &requests[i];
        host_setup(s->requesttype, s->request, s->value, s->index, s->length);
        if (s->length) {
            host_out(0, coding, sizeof(coding));
        }
        host_setup_abandoning(0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18);
        assert_device_descriptor_follows();
    }
}

// a request with an OUT data stage is taken in place of an IN data stage:
// its data starts with DATA1, whatever toggle the SETUP left behind, and
// reaches cdcacm
static void
test_out_data_stage_after_an_abandoned_in_data_stage_starts_with_data1(void)
{
    static const byte coding[7] = { 0x00, 0xc2, 0x01, 0x00, 1, 2, 7 };  // 115200 2 stop even 7 bit

    configure();
    host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
    host_setup_abandoning(0x21, 0x20 /*SET_LINE_CODING*/, 0, 0, sizeof(coding));
    TEST_ASSERT_FALSE_MESSAGE(armed(0, 1), "abandoned IN packet still armed");

    TEST_ASSERT_TRUE_MESSAGE(host_out(0, coding, sizeof(coding)), "OUT data stage not armed with DATA1");
    TEST_ASSERT_EQUAL_INT(1, control_calls);
    TEST_ASSERT_EQUAL_INT(sizeof(coding), control_length);
    TEST_ASSERT_EQUAL_MEMORY(coding, control_data, sizeof(coding));
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
}

// a request the device rejects is STALLed as usual in place of a pending IN
// data or status stage
static void
test_rejected_setup_during_an_in_stage_is_stalled(void)
{
    host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
    host_setup_abandoning(0x80, REQUEST_GET_DESCRIPTOR, 6 << 8 /*DEVICE_QUALIFIER*/, 0, 10);
    assert_stalled_then_recovers(1);

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    host_setup_abandoning(0x00, REQUEST_SET_FEATURE, 1 /*DEVICE_REMOTE_WAKEUP*/, 0, 0);
    assert_stalled_then_recovers(1);
}

// a SET_ADDRESS abandoned before its status stage never takes effect, not at
// the status stage of a later transfer either (USB 2.0 9.4.6)
static void
test_set_address_abandoned_before_its_status_stage_is_dropped(void)
{
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    host_setup_abandoning(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);
}

// a host may end an IN data stage early with the OUT status stage: the rest
// of the data is not sent, and EP0 waits for a SETUP
static void
test_out_status_stage_during_an_in_data_stage_ends_it(void)
{
    struct packet packet;

    for (int read = 0; read < 2; read++) {
        host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
        if (read) {
            host_in(0, &packet);
        }
        TEST_ASSERT_TRUE(armed(0, 1));
        status_stage_out();
        TEST_ASSERT_TRUE(status_data1);

        host_setup(0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18);
        assert_device_descriptor_follows();
    }
}

// an OUT packet where the IN status stage is pending is dropped: it is no
// status stage, so the address does not change yet, and the IN status stage
// and the next SETUP still follow
static void
test_out_packet_during_an_in_status_stage_is_dropped(void)
{
    static const byte forged[SETUP_SIZE] = { 0x21, 0x22 /*SET_CONTROL_LINE_STATE*/, 3, 0, 0, 0, 0, 0 };

    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    host_out(0, forged, sizeof(forged));
    TEST_ASSERT_EQUAL_INT(0, control_calls);
    TEST_ASSERT_EQUAL_UINT32(0, U1ADDR);

    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
}

// the controller queues completed tokens: an IN packet and the SETUP after
// it may both have completed before the isr runs for the first of them, and
// the SETUP received must survive that
static void
test_setup_completed_before_the_isr_saw_the_in_packet_is_taken(void)
{
    static const struct setup device = { 0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18 };
    uint32 in;
    uint32 setup;

    // an IN status stage, which also takes effect
    host_setup(0x00, REQUEST_SET_ADDRESS, 23, 0, 0);
    in = write_back(0, 1, TOKEN_IN, 0);
    setup = write_back_setup(&device);
    interrupt(in);
    interrupt_setup(setup);
    TEST_ASSERT_EQUAL_UINT32(23, U1ADDR);
    assert_device_descriptor_follows();

    // a packet in the middle of an IN data stage
    host_setup(0x80, REQUEST_GET_DESCRIPTOR, CONFIGURATION_DESCRIPTOR << 8, 0, 255);
    in = write_back(0, 1, TOKEN_IN, PACKET_SIZE);
    setup = write_back_setup(&device);
    interrupt(in);
    interrupt_setup(setup);
    assert_device_descriptor_follows();

    // the last packet of an IN data stage
    host_setup(0x80, REQUEST_GET_DESCRIPTOR, DEVICE_DESCRIPTOR << 8, 0, 18);
    in = write_back(0, 1, TOKEN_IN, 18);
    setup = write_back_setup(&device);
    interrupt(in);
    interrupt_setup(setup);
    assert_device_descriptor_follows();
}

// SET_CONFIGURATION(0) returns the device to the address state: cdcacm is
// detached, and the request is acknowledged; SET_CONFIGURATION(1) attaches
// it again
static void
test_set_configuration_0_detaches_cdcacm(void)
{
    static const byte command[1] = { '\r' };
    uint32 count;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, command, sizeof(command));
    TEST_ASSERT_TRUE(cdcacm_attached);
    TEST_ASSERT_TRUE(cdcacm_active);
    count = cdcacm_attached_count;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
    TEST_ASSERT_FALSE(cdcacm_attached);
    TEST_ASSERT_FALSE(cdcacm_active);
    TEST_ASSERT_EQUAL_UINT32(count, cdcacm_attached_count);

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(cdcacm_attached);
    TEST_ASSERT_EQUAL_UINT32(count+1, cdcacm_attached_count);
}

// output printed while cdcacm has no reader, after SET_CONFIGURATION(0) and
// after a SET_CONFIGURATION(1) the host has not sent a packet since, is lost:
// terminal_print(), the path of every printf(), must count it in
// cdcacm_dropped(), which stream relies on to stop instead of sending samples
// after an unmarked gap
static void
test_print_without_a_reader_is_counted_as_dropped(void)
{
    static const byte command[1] = { '\r' };
    static const byte samples[PACKET_SIZE] = { 0 };
    uint32 before;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, command, sizeof(command));
    before = cdcacm_dropped();

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
    status_stage_in();
    terminal_print(samples, sizeof(samples));
    TEST_ASSERT_EQUAL_UINT32(before+1, cdcacm_dropped());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    terminal_print(samples, sizeof(samples));
    TEST_ASSERT_EQUAL_UINT32(before+2, cdcacm_dropped());
    TEST_ASSERT_FALSE_MESSAGE(armed(bulk_in_ep, 1), "printed before the host sent a packet");

    host_reset();
    terminal_print(samples, sizeof(samples));
    TEST_ASSERT_EQUAL_UINT32(before+3, cdcacm_dropped());
}

// a bus reset while a print waits for space in the full bulk-IN ring wipes
// the ring: that print is lost as well, and counted, instead of going out
// first after the host configures the device again
static void
test_print_waiting_for_space_across_a_bus_reset_is_dropped(void)
{
    static const byte command[1] = { '\r' };
    byte samples[PACKET_SIZE];
    uint32 before;
    int i;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, command, sizeof(command));
    before = cdcacm_dropped();

    // fill the ring; the host reads nothing
    for (i = 0; i < 4; i++) {
        memset(samples, 'a'+i, sizeof(samples));
        terminal_print(samples, sizeof(samples));
    }
    TEST_ASSERT_EQUAL_UINT32(before, cdcacm_dropped());

    memset(samples, 'Z', sizeof(samples));
    on_unmask = host_reset;
    terminal_print(samples, sizeof(samples));
    TEST_ASSERT_NULL_MESSAGE(on_unmask, "the print did not wait for space");
    TEST_ASSERT_EQUAL_UINT32(before+1, cdcacm_dropped());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_FALSE_MESSAGE(armed(bulk_in_ep, 1), "a print from before the reset went out");
}

// the bus going idle (suspend) stops output until the host sends a packet
// again; a resume keeps the address and the configuration (USB 2.0
// 9.1.1.6), so the host sends no SET_CONFIGURATION, and the reply to its
// next command must go out
static void
test_print_after_suspend_and_resume_goes_out(void)
{
    static const byte command[1] = { '\r' };
    static const byte line[3] = { 'o', 'k', '\n' };
    struct packet packet;
    uint32 before;

    configure();
    host_out(bulk_out_ep, command, sizeof(command));
    before = cdcacm_dropped();

    U1IR = _U1IR_IDLEIF_MASK;
    usb_isr();
    terminal_print(line, sizeof(line));
    TEST_ASSERT_EQUAL_UINT32(before+1, cdcacm_dropped());
    TEST_ASSERT_FALSE_MESSAGE(armed(bulk_in_ep, 1), "printed while the bus was suspended");

    // resumed, without a bus reset: the host's next command
    host_out(bulk_out_ep, command, sizeof(command));
    terminal_print(line, sizeof(line));
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(before+1, cdcacm_dropped(), "reply after resume dropped");
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(sizeof(line), packet.length);
    TEST_ASSERT_EQUAL_MEMORY(line, packet.bytes, sizeof(line));
}

// the bus going idle again after a suspend and resume without a bus reset
// (a Linux cdc-acm runtime autosuspend each time the tty is closed, or
// repeated system sleeps) stops output again: the controller interrupts
// with IDLEIF only while IDLEIE is enabled (PIC32 FRM section 27), so the
// resume must enable it again
static void
test_print_after_a_second_suspend_is_dropped(void)
{
    static const byte command[1] = { '\r' };
    static const byte line[3] = { 'o', 'k', '\n' };
    uint32 before;

    configure();
    host_out(bulk_out_ep, command, sizeof(command));

    TEST_ASSERT_TRUE_MESSAGE(U1IE & _U1IE_IDLEIE_MASK, "first suspend raises no interrupt");
    U1IR = _U1IR_IDLEIF_MASK;
    usb_isr();

    // resumed, without a bus reset: the host's next command
    host_out(bulk_out_ep, command, sizeof(command));
    before = cdcacm_dropped();

    TEST_ASSERT_TRUE_MESSAGE(U1IE & _U1IE_IDLEIE_MASK, "second suspend raises no interrupt");
    U1IR = _U1IR_IDLEIF_MASK;
    usb_isr();
    terminal_print(line, sizeof(line));
    TEST_ASSERT_EQUAL_UINT32(before+1, cdcacm_dropped());
    TEST_ASSERT_FALSE_MESSAGE(armed(bulk_in_ep, 1), "printed while the bus was suspended again");
}

// configuring the device restarts the bulk endpoints at DATA0 (USB 2.0
// 9.1.1.5, 9.4.5), as the host does: after a detach and re-attach the
// host's first bulk OUT packet is DATA0, and the device must take it
static void
test_set_configuration_restarts_bulk_out_at_data0(void)
{
    static const byte command[1] = { '\r' };

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_FALSE(host_out(bulk_out_ep, command, sizeof(command)));

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
    status_stage_in();
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    TEST_ASSERT_FALSE_MESSAGE(host_out(bulk_out_ep, command, sizeof(command)), "first bulk OUT after SET_CONFIGURATION armed with DATA1");
    TEST_ASSERT_EQUAL_INT(2, receive_calls);
    TEST_ASSERT_TRUE_MESSAGE(host_out(bulk_out_ep, command, sizeof(command)), "bulk OUT toggles do not alternate");
}

// a host that sends SET_CONFIGURATION(1) again (libusb's set_configuration
// of the active configuration) restarts at DATA0 too: bulk IN packets armed
// before it go out as DATA0 and then DATA1
static void
test_set_configuration_again_restarts_bulk_in_at_data0(void)
{
    static const byte command[1] = { '\r' };
    byte line[PACKET_SIZE+3];
    struct packet packet;

    memset(line, 'x', sizeof(line));

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    // cdcacm prints only once the host has sent a packet
    host_out(bulk_out_ep, command, sizeof(command));
    cdcacm_print(line, 1);
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_FALSE(packet.data1);

    // two packets armed, DATA1 and DATA0
    cdcacm_print(line, sizeof(line));

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packet.length);
    TEST_ASSERT_FALSE_MESSAGE(packet.data1, "first bulk IN after SET_CONFIGURATION sent as DATA1");
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(3, packet.length);
    TEST_ASSERT_TRUE_MESSAGE(packet.data1, "bulk IN toggles do not alternate");
}

// SET_CONFIGURATION of a configuration the device does not have is STALLed
// and leaves cdcacm attached as it was
static void
test_set_configuration_of_an_unknown_configuration_keeps_cdcacm(void)
{
    uint32 count;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    count = cdcacm_attached_count;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 2, 0, 0);
    stall(0, 1);
    TEST_ASSERT_TRUE(cdcacm_attached);
    TEST_ASSERT_EQUAL_UINT32(count, cdcacm_attached_count);
}

// the configuration value GET_CONFIGURATION answers
static byte
get_configuration(void)
{
    control_read(0x80, REQUEST_GET_CONFIGURATION, 0, 0, 1);
    TEST_ASSERT_EQUAL_INT(1, nreply);
    return reply[0];
}

// GET_CONFIGURATION answers 0 until SET_CONFIGURATION(1) and again after
// SET_CONFIGURATION(0) or a bus reset (USB 2.0 9.4.2); a STALLed
// SET_CONFIGURATION and the bus going idle (suspend) keep the configuration
static void
test_get_configuration_follows_set_configuration(void)
{
    TEST_ASSERT_EQUAL_UINT8(0, get_configuration());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT8(1, get_configuration());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 2, 0, 0);
    stall(0, 1);
    TEST_ASSERT_EQUAL_UINT8(1, get_configuration());

    U1IR = _U1IR_IDLEIF_MASK;
    usb_isr();
    TEST_ASSERT_EQUAL_UINT8(1, get_configuration());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
    status_stage_in();
    TEST_ASSERT_EQUAL_UINT8(0, get_configuration());

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_reset();
    TEST_ASSERT_EQUAL_UINT8(0, get_configuration());
}

// in the configured state GET_INTERFACE of either interface of the
// configuration answers its alternate setting, 0 (USB 2.0 9.4.4)
static void
test_get_interface_of_a_configured_interface_is_alternate_0(void)
{
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    for (uint16 interface = 0; interface < 2; interface++) {
        control_read(0x81, REQUEST_GET_INTERFACE, 0, interface, 1);
        TEST_ASSERT_EQUAL_INT(1, nreply);
        TEST_ASSERT_EQUAL_UINT8(0, reply[0]);
        TEST_ASSERT_TRUE(packets[0].data1);
        TEST_ASSERT_TRUE(status_data1);
    }
}

// GET_INTERFACE of an interface the configuration does not have, or once
// SET_CONFIGURATION(0) leaves the configured state, is a Request Error
static void
test_get_interface_of_no_interface_or_unconfigured_is_stalled(void)
{
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    host_setup(0x81, REQUEST_GET_INTERFACE, 0, 2, 1);
    assert_stalled_then_recovers(1);
    host_setup(0x81, REQUEST_GET_INTERFACE, 0, 0x100, 1);
    assert_stalled_then_recovers(1);

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 0, 0, 0);
    status_stage_in();
    host_setup(0x81, REQUEST_GET_INTERFACE, 0, 0, 1);
    assert_stalled_then_recovers(1);
}

// GET_CONFIGURATION with wLength 0 has no data stage: the transfer ends with
// its IN status stage, and EP0 then answers in full
static void
test_get_configuration_with_wlength_0_has_no_data_stage(void)
{
    host_setup(0x80, REQUEST_GET_CONFIGURATION, 0, 0, 0);
    TEST_ASSERT_FALSE_MESSAGE(endpoints[0].data_pid == TOKEN_IN, "data stage started for wLength 0");
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);

    TEST_ASSERT_EQUAL_UINT8(0, get_configuration());
}

// ---- GET_STATUS (USB 2.0 9.4.5)

// in the configured state GET_STATUS of the device, of either interface and
// of every endpoint the device has answers {0, 0}; before it, of the device
// and EP0 in either direction
static void
test_get_status_of_a_recipient_the_device_has_is_0(void)
{
    static const struct { byte requesttype; uint16 index; bool configured; } asked[] = {
        { 0x80, 0, false }, { 0x82, 0x00, false }, { 0x82, 0x80, false },
        { 0x80, 0, true }, { 0x81, 0, true }, { 0x81, 1, true },
        { 0x82, 0x00, true }, { 0x82, 0x80, true }, { 0x82, 0x81, true },
        { 0x82, 0x82, true }, { 0x82, 0x03, true },
    };

    for (int i = 0; i < (int)LENGTHOF(asked); i++) {
        if (asked[i].configured && ! configuration_value) {
            host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
            status_stage_in();
        }
        control_read(asked[i].requesttype, REQUEST_GET_STATUS, 0, asked[i].index, 2);
        TEST_ASSERT_EQUAL_INT(2, nreply);
        TEST_ASSERT_EQUAL_UINT8(0, reply[0]);
        TEST_ASSERT_EQUAL_UINT8(0, reply[1]);
        TEST_ASSERT_TRUE(packets[0].data1);
        TEST_ASSERT_TRUE(status_data1);
    }
}

// in the configured state GET_STATUS of an interface or endpoint the
// configuration does not have, or of an endpoint in the direction it does
// not have, is a Request Error
static void
test_get_status_of_no_interface_or_endpoint_is_stalled(void)
{
    static const struct { byte requesttype; uint16 index; } asked[] = {
        { 0x81, 2 }, { 0x81, 0x100 },
        { 0x82, 0x84 }, { 0x82, 0x05 }, { 0x82, 0x02 }, { 0x82, 0x83 }, { 0x82, 0x01 },
        { 0x82, 0x0100|0x82 },
    };

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();

    for (int i = 0; i < (int)LENGTHOF(asked); i++) {
        host_setup(asked[i].requesttype, REQUEST_GET_STATUS, 0, asked[i].index, 2);
        assert_stalled_then_recovers(1);
    }
}

// GET_STATUS sends no more than wLength: 1 byte for wLength 1, and no data
// stage, only the IN status stage, for wLength 0
static void
test_get_status_is_cut_to_wlength(void)
{
    control_read(0x80, REQUEST_GET_STATUS, 0, 0, 1);
    TEST_ASSERT_EQUAL_INT(1, nreply);
    TEST_ASSERT_EQUAL_UINT8(0, reply[0]);

    host_setup(0x80, REQUEST_GET_STATUS, 0, 0, 0);
    TEST_ASSERT_FALSE_MESSAGE(endpoints[0].data_pid == TOKEN_IN, "data stage started for wLength 0");
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);

    get_descriptor(DEVICE_DESCRIPTOR, 0, 18);
    TEST_ASSERT_EQUAL_INT(18, nreply);
}

// ---- SET_FEATURE(ENDPOINT_HALT): required of every bulk and interrupt
// endpoint (USB 2.0 9.4.5)

// GET_STATUS of an endpoint: its first byte's bit 0 is the halt
static byte
endpoint_halted(uint16 index)
{
    control_read(0x82, REQUEST_GET_STATUS, 0, index, 2);
    TEST_ASSERT_EQUAL_INT(2, nreply);
    TEST_ASSERT_EQUAL_UINT8(0, reply[1]);
    return reply[0];
}

static void
host_set_halt(uint16 index)
{
    host_setup(0x02, REQUEST_SET_FEATURE, 0 /*ENDPOINT_HALT*/, index, 0);
    status_stage_in();
    TEST_ASSERT_TRUE(status_data1);
}

static void
host_clear_halt(uint16 index)
{
    host_setup(0x02, REQUEST_CLEAR_FEATURE, 0 /*ENDPOINT_HALT*/, index, 0);
    status_stage_in();
    TEST_ASSERT_FALSE_MESSAGE(*ep_register(index & 0x0f) & _U1EP0_EPSTALL_MASK, "endpoint stall status kept past the halt");
}

// a halted bulk IN STALLs every IN token, also with the packets cdcacm armed
// before and during the halt, which go out once the host clears it, from
// DATA0
static void
test_set_endpoint_halt_stalls_bulk_in_until_cleared(void)
{
    static const byte command[1] = { '\r' };
    byte line[PACKET_SIZE];
    struct packet packet;

    memset(line, 'x', sizeof(line));

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    // cdcacm prints only once the host has sent a packet
    host_out(bulk_out_ep, command, sizeof(command));
    cdcacm_print(line, 1);
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_FALSE(packet.data1);
    cdcacm_print(line, 1);

    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(0x80|bulk_in_ep));
    host_set_halt(0x80|bulk_in_ep);
    TEST_ASSERT_EQUAL_UINT8(1, endpoint_halted(0x80|bulk_in_ep));
    stall(bulk_in_ep, 1);
    // a packet armed while halted is STALLed too
    cdcacm_print(line, sizeof(line));
    stall(bulk_in_ep, 1);
    TEST_ASSERT_EQUAL_UINT8(1, endpoint_halted(0x80|bulk_in_ep));

    host_clear_halt(0x80|bulk_in_ep);
    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(0x80|bulk_in_ep));
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(1, packet.length);
    TEST_ASSERT_FALSE_MESSAGE(packet.data1, "first bulk IN after the halt sent as DATA1");
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(PACKET_SIZE, packet.length);
    TEST_ASSERT_TRUE(packet.data1);
}

// a packet cdcacm arms while bulk IN is halted with nothing armed takes the
// bd the host's next IN token uses, and is STALLed there until the halt is
// cleared
static void
test_packet_armed_while_bulk_in_is_halted_is_stalled(void)
{
    static const byte command[1] = { '\r' };
    static const byte line[] = "ok";
    struct packet packet;

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    // cdcacm prints only once the host has sent a packet
    host_out(bulk_out_ep, command, sizeof(command));
    TEST_ASSERT_FALSE(armed(bulk_in_ep, 1));

    host_set_halt(0x80|bulk_in_ep);
    stall(bulk_in_ep, 1);
    cdcacm_print(line, sizeof(line)-1);
    stall(bulk_in_ep, 1);

    host_clear_halt(0x80|bulk_in_ep);
    host_in(bulk_in_ep, &packet);
    TEST_ASSERT_EQUAL_INT(sizeof(line)-1, packet.length);
    TEST_ASSERT_EQUAL_MEMORY(line, packet.bytes, sizeof(line)-1);
    TEST_ASSERT_FALSE(packet.data1);
}

// a halted bulk OUT STALLs the host's packets, hands cdcacm none of them,
// and takes them again once the halt is cleared, from DATA0
static void
test_set_endpoint_halt_stalls_bulk_out_until_cleared(void)
{
    static const byte line[] = "ok\r";

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_out(bulk_out_ep, line, sizeof(line)-1);
    TEST_ASSERT_EQUAL_INT(1, receive_calls);

    host_set_halt(bulk_out_ep);
    TEST_ASSERT_EQUAL_UINT8(1, endpoint_halted(bulk_out_ep));
    stall(bulk_out_ep, 0);
    stall(bulk_out_ep, 0);
    TEST_ASSERT_EQUAL_INT(1, receive_calls);

    host_clear_halt(bulk_out_ep);
    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(bulk_out_ep));
    TEST_ASSERT_FALSE_MESSAGE(host_out(bulk_out_ep, line, sizeof(line)-1), "first bulk OUT after the halt armed with DATA1");
    TEST_ASSERT_EQUAL_INT(2, receive_calls);
    TEST_ASSERT_EQUAL_MEMORY(line, receive_data, sizeof(line)-1);
}

// the interrupt IN endpoint has nothing armed, so it NAKs; halted it STALLs,
// and once the halt is cleared it NAKs again
static void
test_set_endpoint_halt_stalls_interrupt_in_until_cleared(void)
{
    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_FALSE(armed(int_ep, 1));

    host_set_halt(0x80|int_ep);
    TEST_ASSERT_EQUAL_UINT8(1, endpoint_halted(0x80|int_ep));
    stall(int_ep, 1);

    host_clear_halt(0x80|int_ep);
    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(0x80|int_ep));
    TEST_ASSERT_FALSE_MESSAGE(armed(int_ep, 1), "interrupt IN armed after the halt");
    TEST_ASSERT_FALSE(armed(int_ep, 0));
}

// SET_CONFIGURATION clears every halt (USB 2.0 9.4.5), also of the same
// configuration
static void
test_set_configuration_clears_endpoint_halts(void)
{
    static const byte line[] = "ok\r";

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    host_set_halt(bulk_out_ep);
    host_set_halt(0x80|int_ep);
    stall(bulk_out_ep, 0);
    stall(int_ep, 1);

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    TEST_ASSERT_FALSE_MESSAGE(*ep_register(bulk_out_ep) & _U1EP0_EPSTALL_MASK, "bulk OUT stall status kept past SET_CONFIGURATION");
    TEST_ASSERT_FALSE_MESSAGE(*ep_register(int_ep) & _U1EP0_EPSTALL_MASK, "interrupt IN stall status kept past SET_CONFIGURATION");
    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(bulk_out_ep));
    TEST_ASSERT_EQUAL_UINT8(0, endpoint_halted(0x80|int_ep));
    TEST_ASSERT_FALSE(armed(int_ep, 1));
    TEST_ASSERT_FALSE(host_out(bulk_out_ep, line, sizeof(line)-1));
    TEST_ASSERT_EQUAL_INT(1, receive_calls);
}

// a halt of EP0 (neither required nor recommended), of an endpoint the
// device does not have, of another feature, or with a data stage is a
// Request Error and halts nothing
static void
test_set_endpoint_halt_of_no_bulk_or_interrupt_endpoint_is_stalled(void)
{
    const struct setup bad[] = {
        { 0x02, REQUEST_SET_FEATURE, 0, 0x00, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, 0x80, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, bulk_in_ep, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, 0x80|bulk_out_ep, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, 0x80|ENDPOINTS, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, 0x0100|bulk_out_ep, 0 },
        { 0x02, REQUEST_SET_FEATURE, 1, bulk_out_ep, 0 },
        { 0x00, REQUEST_SET_FEATURE, 0, bulk_out_ep, 0 },
        { 0x02, REQUEST_SET_FEATURE, 0, bulk_out_ep, 2 },
    };
    struct endpoint before[ENDPOINTS];

    host_setup(0x00, REQUEST_SET_CONFIGURATION, 1, 0, 0);
    status_stage_in();
    memcpy(before, endpoints, sizeof(before));

    for (int i = 0; i < (int)LENGTHOF(bad); i++) {
        host_setup(bad[i].requesttype, bad[i].request, bad[i].value, bad[i].index, bad[i].length);
        assert_stalled_then_recovers(! bad[i].length);
        TEST_ASSERT_EQUAL_MEMORY(before+1, endpoints+1, sizeof(before)-sizeof(before[0]));
    }
    TEST_ASSERT_FALSE(stalled(bulk_out_ep, 0));
}

int
main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_full_packet_reply_shorter_than_wlength_ends_with_zlp);
    RUN_TEST(test_full_packet_reply_of_exactly_wlength_has_no_zlp);
    RUN_TEST(test_configuration_descriptor_is_split_into_64_and_3_bytes);
    RUN_TEST(test_wlength_shorter_than_the_descriptor_truncates_the_reply);
    RUN_TEST(test_data_toggles_restart_for_every_control_transfer);
    RUN_TEST(test_set_address_takes_effect_after_its_status_stage);
    RUN_TEST(test_set_address_in_the_address_state_replaces_the_address);
    RUN_TEST(test_set_address_cut_off_by_a_bus_reset_is_dropped);
    RUN_TEST(test_set_line_coding_reaches_cdcacm_after_its_data_stage);
    RUN_TEST(test_out_data_stage_over_two_packets_is_handed_over_whole);
    RUN_TEST(test_set_configuration_attaches_cdcacm);
    RUN_TEST(test_bus_reset_detaches_and_rearms_setup);
    RUN_TEST(test_product_length_probe_then_read);
    RUN_TEST(test_product_length_probe_of_longest_hostname);
    RUN_TEST(test_product_one_byte_read);
    RUN_TEST(test_serial_length_probe_then_read);
    RUN_TEST(test_plain_string_is_not_patched);
    RUN_TEST(test_class_out_data_up_to_the_buffer_reaches_the_callback);
    RUN_TEST(test_class_out_longer_than_the_buffer_is_dropped);
    RUN_TEST(test_class_out_shorter_than_a_packet_is_armed_for_wlength);
    RUN_TEST(test_class_out_past_wlength_takes_wlength);
    RUN_TEST(test_class_out_packet_past_packetsize_counts_what_was_armed);
    RUN_TEST(test_out_packet_in_place_of_a_setup_is_dropped);
    RUN_TEST(test_set_line_coding_without_data_keeps_the_coding);
    RUN_TEST(test_set_line_coding_shorter_than_a_coding_keeps_the_coding);
    RUN_TEST(test_get_line_coding_with_wlength_0_has_no_data_stage);
    RUN_TEST(test_get_line_coding_longer_than_a_coding_replies_only_the_coding);
    RUN_TEST(test_get_line_coding_shorter_than_a_coding_replies_its_start);
    RUN_TEST(test_get_encapsulated_response_past_a_packet_is_cleared);
    RUN_TEST(test_class_in_longer_than_the_buffer_stays_in_it);
    RUN_TEST(test_bulk_out_packet_past_packetsize_hands_over_what_was_armed);
    RUN_TEST(test_clear_endpoint_halt_resets_the_endpoints_toggles);
    RUN_TEST(test_clear_endpoint_halt_restarts_bulk_in_at_data0);
    RUN_TEST(test_clear_endpoint_halt_of_an_endpoint_past_the_table_writes_nothing);
    RUN_TEST(test_clear_endpoint_halt_of_the_wrong_direction_writes_nothing);
    RUN_TEST(test_clear_endpoint_halt_of_ep0_keeps_the_control_toggles);
    RUN_TEST(test_clear_endpoint_halt_of_an_endpoint_unconfigured_is_stalled);
    RUN_TEST(test_unsupported_standard_requests_are_stalled);
    RUN_TEST(test_unsupported_class_and_vendor_requests_are_stalled);
    RUN_TEST(test_unsupported_out_requests_with_data_stall_their_status_stage);
    RUN_TEST(test_class_requests_unconfigured_are_stalled);
    RUN_TEST(test_setup_right_after_a_rejection_is_taken);
    RUN_TEST(test_setup_during_an_in_data_stage_abandons_it);
    RUN_TEST(test_setup_in_place_of_an_out_status_stage_is_taken);
    RUN_TEST(test_setup_before_an_in_status_stage_abandons_it);
    RUN_TEST(test_out_data_stage_after_an_abandoned_in_data_stage_starts_with_data1);
    RUN_TEST(test_rejected_setup_during_an_in_stage_is_stalled);
    RUN_TEST(test_set_address_abandoned_before_its_status_stage_is_dropped);
    RUN_TEST(test_out_status_stage_during_an_in_data_stage_ends_it);
    RUN_TEST(test_out_packet_during_an_in_status_stage_is_dropped);
    RUN_TEST(test_setup_completed_before_the_isr_saw_the_in_packet_is_taken);
    RUN_TEST(test_set_configuration_0_detaches_cdcacm);
    RUN_TEST(test_set_configuration_restarts_bulk_out_at_data0);
    RUN_TEST(test_set_configuration_again_restarts_bulk_in_at_data0);
    RUN_TEST(test_set_configuration_of_an_unknown_configuration_keeps_cdcacm);
    RUN_TEST(test_get_configuration_follows_set_configuration);
    RUN_TEST(test_get_interface_of_a_configured_interface_is_alternate_0);
    RUN_TEST(test_get_interface_of_no_interface_or_unconfigured_is_stalled);
    RUN_TEST(test_get_configuration_with_wlength_0_has_no_data_stage);
    RUN_TEST(test_get_status_of_a_recipient_the_device_has_is_0);
    RUN_TEST(test_get_status_of_no_interface_or_endpoint_is_stalled);
    RUN_TEST(test_get_status_is_cut_to_wlength);
    RUN_TEST(test_set_endpoint_halt_stalls_bulk_in_until_cleared);
    RUN_TEST(test_packet_armed_while_bulk_in_is_halted_is_stalled);
    RUN_TEST(test_set_endpoint_halt_stalls_bulk_out_until_cleared);
    RUN_TEST(test_set_endpoint_halt_stalls_interrupt_in_until_cleared);
    RUN_TEST(test_set_configuration_clears_endpoint_halts);
    RUN_TEST(test_set_endpoint_halt_of_no_bulk_or_interrupt_endpoint_is_stalled);
    RUN_TEST(test_print_without_a_reader_is_counted_as_dropped);
    RUN_TEST(test_print_waiting_for_space_across_a_bus_reset_is_dropped);
    RUN_TEST(test_print_after_suspend_and_resume_goes_out);
    RUN_TEST(test_print_after_a_second_suspend_is_dropped);
    return UNITY_END();
}

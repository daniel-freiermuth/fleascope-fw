// *** cdcacm.c *******************************************************
// N.B. as of v1.80, this file implements a CDC/ACM transport (on top
// of the usb driver module).
//
// prior to v1.80, this file implemented an FTDI transport (on top of
// the usb driver module).

#include "main.h"

bool force_winusb;

// FTDI: We have allocated 8 PIDs to you from A660 to A667 (hex).
//   The PIDs must be used with VID 0403.
//   (We use A660; Cale Fallgatter uses A661; Jim Donelson uses A667; Avrbootloader group uses A662.)
// MCHP: Sublicense of USB VID/PID Code (Thu 6/8/2023 11:10 AM)
//   The PID code assigned to you is:
//   VID: 0x04D8
//   PID: 0xE66E

// chrome://device-log

//#define CDCACM_VID  0x0403  // (FTDI) -- ?
#define CDCACM_VID  0x04D8  // (Microchip) -- chromebook binds usb serial (why?)
//#define CDCACM_VID  0x1b4f  // (SparkFun) -- works with chromebook (unbound)
//#define CDCACM_VID  0x2341  // (Arduino) -- works with chromebook (unbound)

//#define CDCACM_PID  0xA660  // (FTDI, Sparkfun)
#define CDCACM_PID  0xE66E  // (Microchip, SparkFun)

#define CDCACM_RID  0x0227

// XXX -- why do we need class 0x02 here?
static const byte cdcacm_device_descriptor[] = {
    18,  // length
    DEVICE_DESCRIPTOR,
    0x01, 0x01,  // 1.1
    0x02, 0x00,  // interface class (varied), subclass (varied)
    0x00,  // protocol
    CDCACM_PACKET_SIZE,  // packet size
    CDCACM_VID%0x100, CDCACM_VID/0x100, CDCACM_PID%0x100, CDCACM_PID/0x100,
    CDCACM_RID%0x100, CDCACM_RID/0x100,
    0x01,  // manufacturer (string)
    0x02,  // product (string)
    0x03,  // sn (string)
    0x01  // num configurations
};

// the cdcacm and winusb configuration descriptors differ only in the
// class/subclass of the comm interface
#define CDCACM_CONFIGURATION_DESCRIPTOR(comm_class, comm_subclass) \
    9,  /* length */ \
    CONFIGURATION_DESCRIPTOR, \
    67, 0,  /* total length */ \
    0x02,  /* num interfaces */ \
    0x01,  /* configuration value */ \
    0x00,  /* configuration (string) */ \
    0x80,  /* attributes */ \
    250,  /* 500 mA */ \
 \
    9,  /* length */ \
    INTERFACE_DESCRIPTOR, \
    0x00,  /* interface number */ \
    0x00,  /* alternate */ \
    0x01,  /* num endpoints */ \
    (comm_class), (comm_subclass),  /* interface class, subclass */ \
    0x01,  /* protocol (at) */ \
    0x00,  /* interface (string) */ \
 \
    5,  /* length */ \
    0x24,  /* header functional descriptor */ \
    0x00, \
    0x10, 0x01, \
 \
    5,  /* length */ \
    0x24,  /* call management functional descriptor */ \
    0x01, \
    0x00, \
    0x01, \
 \
    4,  /* length */ \
    0x24,  /* abstract control model descriptor */ \
    0x02, \
    0x00, \
 \
    5,  /* length */ \
    0x24,  /* union functional descriptor */ \
    0x06, \
    0x00,  /* comm */ \
    0x01,  /* data */ \
 \
    7,  /* length */ \
    ENDPOINT_DESCRIPTOR, \
    0x81,  /* endpoint IN address */ \
    0x03,  /* attributes: interrupt */ \
    0x08, 0x00,  /* packet size */ \
    0x10,  /* interval (ms) */ \
 \
    9,  /* length */ \
    INTERFACE_DESCRIPTOR, \
    0x01,  /* interface number */ \
    0x00,  /* alternate */ \
    0x02,  /* num endpoints */ \
    0x0a, 0x00,  /* interface class (data), subclass */ \
    0x00,  /* protocol */ \
    0x00,  /* interface (string) */ \
 \
    7,  /* length */ \
    ENDPOINT_DESCRIPTOR, \
    0x82,  /* endpoint IN address */ \
    0x02,  /* attributes: bulk */ \
    CDCACM_PACKET_SIZE & 0xff, CDCACM_PACKET_SIZE >> 8,  /* packet size */ \
    0x00,  /* interval (ms) */ \
 \
    7,  /* length */ \
    ENDPOINT_DESCRIPTOR, \
    0x03,  /* endpoint OUT address */ \
    0x02,  /* attributes: bulk */ \
    CDCACM_PACKET_SIZE & 0xff, CDCACM_PACKET_SIZE >> 8,  /* packet size */ \
    0x00  /* interval (ms) */

static const byte cdcacm_configuration_descriptor[] = {
    CDCACM_CONFIGURATION_DESCRIPTOR(0x02, 0x02)  // comm, acm
};

static const byte winusb_configuration_descriptor[] = {
    CDCACM_CONFIGURATION_DESCRIPTOR(0xff, 0x00)  // winusb
};

static const byte cdcacm_string_descriptor[] = {
    4,  // length
    STRING_DESCRIPTOR,
    0x09, 0x04,  // english (usa)

    54, // length
    STRING_DESCRIPTOR,
    'g', 0, 'i', 0, 't', 0, 'h', 0, 'u', 0, 'b', 0, '.', 0, 'c', 0, 'o', 0, 'm', 0, '/', 0,
    'r', 0, 't', 0, 'e', 0, 's', 0, 't', 0, 'a', 0, 'r', 0, 'd', 0, 'i', 0, '/', 0, 'p', 0, 'a', 0, 'g', 0, 'e', 0, 's', 0,

    24,  // length
    STRING_DESCRIPTOR,
    '@', 0, 'F', 0, 'l', 0, 'e', 0, 'a', 0, '-', 0, 'S', 0, 'c', 0, 'o', 0, 'p', 0, 'e', 0,

    52,  // length
    STRING_DESCRIPTOR,
    '#', 0, '0', 0, '0', 0, '0', 0, '0', 0, '1', 0, '1', 0, '1', 0, '1', 0, '2', 0, '2', 0, '2', 0, '2', 0, '3', 0, '3', 0, '3', 0, '3', 0, '4', 0, '4', 0, '4', 0, '4', 0, '5', 0, '5', 0, '5', 0, '5', 0,
};

bool cdcacm_active;

static cdcacm_receive_cbfn receive_cbfn;

static byte tx[CDCACM_PACKET_SIZE];  // packet from host

#define NRX  4

// full CDCACM_PACKET_SIZE-byte packets: the host's read completes when its buffer is full,
// not after every packet. A transfer that ends on a full packet is terminated
// with a zero-length packet.
static byte rx[NRX][CDCACM_PACKET_SIZE]; // packets to host
static int rx_length[NRX];

// rx[] is a ring: rx_out is the oldest buffer not yet sent, rx_next the next
// one to hand to the usb hardware, rx_in the open buffer prints append to
// (never armed while open). Up to two packets are armed at once, one per
// ping-pong buffer descriptor, so the next packet is ready the moment the
// current one completes. They complete in the order they were armed;
// armed_fifo[] records that order (buffer index, -1 for a zero-length packet)
// so the completion interrupt knows which buffer to release.
static byte rx_in;
static byte rx_out;
static byte rx_next;
static byte rx_armed;
static signed char armed_fifo[2];
static byte armed_head;
static bool zlp_owed;  // the last armed packet was full and nothing followed yet

static bool discard;  // true when we don't think anyone is listening

static uint32 dropped;  // cdcacm_print calls whose data was dropped

// arms packets until both buffer descriptors are busy. Called at splx(5) or
// from the usb isr.
static void
rx_arm(void)
{
    byte next;
    int length;

    while (rx_armed < 2) {
        length = rx_length[rx_next];
        if (length > 0) {
            if (rx_next == rx_in) {
                // close the open buffer; it needs a successor to open
                next = (byte)((rx_in+1)%NRX);
                if (next == rx_out) {
                    break;
                }
                assert(! rx_length[next]);
                rx_in = next;
            }
            usb_device_enqueue(bulk_in_ep, 1, rx[rx_next], length);
            armed_fifo[(armed_head+rx_armed)&1] = (signed char)rx_next;
            rx_armed++;
            rx_next = (byte)((rx_next+1)%NRX);
            zlp_owed = length == CDCACM_PACKET_SIZE;
        } else if (zlp_owed && ! rx_armed) {
            // the transfer ended on a full packet: end it explicitly
            usb_device_enqueue(bulk_in_ep, 1, rx[rx_next], 0);
            armed_fifo[(armed_head+rx_armed)&1] = -1;
            rx_armed++;
            zlp_owed = false;
        } else {
            break;
        }
    }
}


// this function waits for space to be available in the transport
// buffers and then prints the specified line to the CDCACM transport
// console.
void
cdcacm_print(const byte *buffer, int length)
{
    int closed;
    int need;
    int m;
    int32 start;
    int x;
    static uint32 attached_count;

    ASSERT(length);
    assert(gpl() == 0);

    if (! cdcacm_attached || ! cdcacm_active || discard) {
        // DISCARD here
        dropped++;
        return;
    }

    // revisit -- without this delays, we can get usb hangs on boot
    if (attached_count != cdcacm_attached_count) {
        delay(100);
        attached_count = cdcacm_attached_count;
    }


    x = splx(5);

    // wait until the empty buffers after rx_in can take what does not fit
    // into rx_in; the usb isr frees buffers as packets complete, so poll with
    // interrupts enabled. Give up after a second without a reader.
    start = msecs;
    for (;;) {
        // the host reset, deconfigured or reconfigured the device while we
        // waited (a reset wipes the ring): output is lost, so drop this too
        // instead of sending it after the gap
        if (! cdcacm_attached || ! cdcacm_active || attached_count != cdcacm_attached_count) {
            splx(x);
            dropped++;
            return;
        }
        closed = (rx_in+NRX-rx_out)%NRX;
        need = (rx_length[rx_in]+length-1)/CDCACM_PACKET_SIZE;
        if (NRX-1-closed >= need) {
            break;
        }
        splx(x);
        if (msecs-start > 1000) {
            discard = true;
            dropped++;
            return;
        }
        x = splx(5);
    }

    // while there is more data to send...
    do {
        // append to rx_in, opening the next buffer when it is full
        m = MIN(length, CDCACM_PACKET_SIZE-rx_length[rx_in]);
        memcpy(rx[rx_in]+rx_length[rx_in], buffer, (size_t)m);
        rx_length[rx_in] += m;

        buffer += m;
        length -= m;

        if (length) {
            assert(rx_length[rx_in] == CDCACM_PACKET_SIZE);
            rx_in = (byte)((rx_in+1)%NRX);
            assert(rx_in != rx_out);
            assert(! rx_length[rx_in]);
        }
    } while (length);

    rx_arm();

    splx(x);
}


/* Mandatory class specific requests. */
#define CDCRQ_SEND_ENCAPSULATED_COMMAND 0x0
#define CDCRQ_GET_ENCAPSULATED_RESPONSE 0x1

/* Optional class specific requests. Windows usbser.sys depends on these. */
#define CDCRQ_SET_LINE_CODING           0x20
#define CDCRQ_GET_LINE_CODING           0x21
#define CDCRQ_SET_CONTROL_LINE_STATE    0x22
#define CDCRQ_SEND_BREAK                0x23

#define FILL_LINE_CODING(bps, stops, parity, data_bits) \
  (bps) & 0xff, ((bps)>>8) & 0xff, ((bps)>>16) & 0xff, ((bps)>>24) & 0xff, (uint8)(stops), (uint8)(parity), (uint8)(data_bits)

static uint8 line_coding[7] = {
  FILL_LINE_CODING(115200, 0, 0, 8) /* Default is 115200 BPS and 8N1 format. */
};

// this function implements the CDCACM usb setup control transfer; the setup
// is the host's, so a request this function does not support, a vendor
// request, one to another recipient or in the direction its request does
// not have, is a Request Error, in every build
static int
cdcacm_control_transfer(const struct setup *setup, byte *buffer, int length)
{
    bool in;

    if ((setup->requesttype & 0x60) != (SETUP_TYPE_CLASS<<5)) {
        return USB_REQUEST_ERROR;
    }
    if ((setup->requesttype & 0x1f) != (SETUP_RECIP_INTERFACE<<0)) {
        return USB_REQUEST_ERROR;
    }
    if (setup->index != 0 /*comm*/) {
        return USB_REQUEST_ERROR;
    }
    in = setup->requesttype & 0x80;
    switch(setup->request) {
        case CDCRQ_SEND_ENCAPSULATED_COMMAND:
            if (in) {
                return USB_REQUEST_ERROR;
            }
            length = 0;
            break;
        case CDCRQ_GET_ENCAPSULATED_RESPONSE:
            if (! in) {
                return USB_REQUEST_ERROR;
            }
            // no response: wLength zeros, as many as usb_isr() hands over
            // (no more than its buffer holds, which is past a packet)
            memset(buffer, 0, (size_t)length);
            break;
        case CDCRQ_SET_LINE_CODING:
            if (in) {
                return USB_REQUEST_ERROR;
            }
            // only a 7-byte data stage is a line coding: a shorter one
            // (none at all: no buffer) leaves it as it was
            if (length == sizeof(line_coding)) {
                memcpy(line_coding, buffer, sizeof(line_coding));
            }
            length = 0;
            break;
        case CDCRQ_GET_LINE_CODING:
            if (! in) {
                return USB_REQUEST_ERROR;
            }
            // the reply is the coding, no longer than the host asked for:
            // the bytes past the coding would be a previous transfer's
            length = MIN(length, (int)sizeof(line_coding));
            memcpy(buffer, line_coding, (size_t)length);
            break;
        case CDCRQ_SET_CONTROL_LINE_STATE:
        case CDCRQ_SEND_BREAK:
            if (in) {
                return USB_REQUEST_ERROR;
            }
            length = 0;
            break;
        default:
            return USB_REQUEST_ERROR;
    }

    return length;
}


static bool waiting;

// this function acknowledges receipt of an CDCACM command from upper
// level code.
void
cdcacm_command_ack(void)
{
    int x;

    x = splx(5);

    if (waiting) {
        // start the tx ball rolling
        usb_device_enqueue(bulk_out_ep, 0, tx, sizeof(tx));
        waiting = false;
    }

    splx(x);
}


// number of cdcacm_print calls whose data was dropped, without a reader or
// while discarding; it only grows, so a caller that compares it before and
// after its prints sees a loss even if an OUT packet ended discard since
uint32
cdcacm_dropped(void)
{
    return dropped;
}

// this function implements the CDCACM usb bulk transfer.
static int
cdcacm_bulk_transfer(bool in, byte *buffer, int length)
{
    if (! in) {
        discard = false;

        cdcacm_active = true;

        // accumulate commands
        ASSERT(receive_cbfn);
        if (receive_cbfn(buffer, length)) {
            // keep the tx ball rolling
            usb_device_enqueue(bulk_out_ep, 0, tx, sizeof(tx));
        } else {
            // drop the ball
            waiting = true;
        }
    } else {
        int b;

        // the oldest armed packet went out
        assert(rx_armed > 0);
        b = armed_fifo[armed_head];  // NOLINT(bugprone-signed-char-misuse,cert-str34-c): a buffer index or -1 for a zero-length packet, not a character
        armed_head ^= 1;
        rx_armed--;
        if (b >= 0) {
            assert(b == rx_out);
            rx_length[b] = 0;
            rx_out = (byte)((b+1)%NRX);
        }

        // keep the rx ball rolling
        rx_arm();
    }

    return 0;
}


// this function is called by the usb driver when the USB device
// is reset.
static void
cdcacm_reset(void)
{
    int i;

    for (i = 0; i < NRX; i++) {
        rx_length[i] = 0;
    }
    rx_in = rx_out = rx_next = 0;
    rx_armed = 0;
    armed_head = 0;
    zlp_owed = false;

    // prepare for rx
    usb_device_enqueue(bulk_in_ep, -1, NULL, 0);
    usb_device_enqueue(int_ep, -1, NULL, 0);

    // start the tx ball rolling
    usb_device_enqueue(bulk_out_ep, 0, tx, sizeof(tx));
}

#if SODEBUG
static int
check(const byte *descriptor, int length)
{
    int i;
    int j;

    i = 0;
    j = 0;
    while (i < length) {
        i += descriptor[i];
        j++;
    }
    assert(i == length);
    return j;
}
#endif

// this function is called by upper level code to register callback
// functions.
void
cdcacm_register(cdcacm_receive_cbfn receive)
{
    int i;

    for (i = 0; i < NRX; i++) {
        rx_length[i] = 0;
    }

    receive_cbfn = receive;

    usb_register(cdcacm_reset, cdcacm_control_transfer, cdcacm_bulk_transfer);

    assert(check(cdcacm_device_descriptor, sizeof(cdcacm_device_descriptor)) == 1);
    usb_device_descriptor(cdcacm_device_descriptor, sizeof(cdcacm_device_descriptor));

    if (force_winusb) {
        assert(check(winusb_configuration_descriptor, sizeof(winusb_configuration_descriptor)) == 10);
        usb_configuration_descriptor(winusb_configuration_descriptor, sizeof(winusb_configuration_descriptor));
    } else {
        assert(check(cdcacm_configuration_descriptor, sizeof(cdcacm_configuration_descriptor)) == 10);
        usb_configuration_descriptor(cdcacm_configuration_descriptor, sizeof(cdcacm_configuration_descriptor));
    }

    assert(check(cdcacm_string_descriptor, sizeof(cdcacm_string_descriptor)) == 4);
    usb_string_descriptor(cdcacm_string_descriptor, sizeof(cdcacm_string_descriptor));
}

/*
From: FTDI Support
To: 'Rich Testardi at Home'
Sent: Monday, March 24, 2008 4:46 AM
Subject: RE: Custom PID?

Hello,

We only give out the PIDs in blocks.

We have allocated 8 PIDs to you from A660 to A667 (hex).

The PIDs must be used with VID 0403.

To reprogram the EEPROM use MPROG.

The help appendix of this utility will show you how to edit the driver for
your new identity.

http://www.ftdichip.com/Resources/Utilities/MProg3.0_Setup.exe

NOTE 1: Editing the driver for your new identity will invalidate any current
driver certification.

NOTE 2: It will be necessary for you to maintain your own edited driver
release for distribution to your customers.

Regards,

Gordon Lunn
Support Engineer

FTDI Ltd
373 Scotland Street
Glasgow
Scotland
UK
G5 8QB

Tel:     +44 (0) 141 429 2777
Fax:    +44 (0) 141 429 2758
Skype: ftdi.support2
Web:   www.ftdichip.com

-----Original Message-----
From: Rich Testardi at Home [mailto:rich@testardi.com]
Sent: 24 March 2008 06:45
To: Support1
Subject: Custom PID?

Hi,

I was wondering if I could get a custom PID to use with your VID?
(I just need one, not a block of 8, if that matters...  I just want
to be able to control the version of the driver for my hardware
independent of the version of the driver for two other FTDI chips
I already have connected to my development PC!)

Name: Rich Testardi
Company: Incipient, Inc.
Country: USA
E-Mail address: rich@testardi.com

Thank you!

-- Rich
*/

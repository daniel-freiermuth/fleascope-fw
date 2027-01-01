// *** usb.c **********************************************************
// this file implements a generic usb device driver; the FTDI transport
// sits on top of this module to implement a specific usb device.

#include "main.h"
#include "usb-calc.h"

#define PA_TO_KVA  PA_TO_KVA0

#define BULK_ATTRIBUTES  2
#define INTERRUPT_ATTRIBUTES  3

#define TOKEN_OUT  0x01
#define TOKEN_IN  0x09
#define TOKEN_SETUP  0x0d

#define BD_FLAGS_BC_ENC(x)  (((x) & 0x3ff) << 16)
#define BD_FLAGS_BC_DEC(y)  (((y) & 0x3ff0000) >> 16)
#define BD_FLAGS_OWN  0x80
#define BD_FLAGS_DATA  0x40
#define BD_FLAGS_DTS  0x08
#define BD_FLAGS_STALL  0x04  // BSTALL: STALL a token for this bd, which stays armed
#define BD_FLAGS_TOK_PID_DEC(y)  (((y) & 0x3c) >> 2)

#define MYBDT(endpoint, tx, odd)  (bdts+(endpoint)*4+(tx)*2+(odd))

#define BDT_RAM_SIZE  256

static struct bdt {
    int flags;
    byte *buffer;
} *bdts;  // 512 byte aligned in buffer

#define ENDPOINTS  4

static struct endpoint {
    byte toggle[2];  // rx [0] and tx [1] next packet data0 (0) or data1 (BD_FLAGS_DATA)
    byte bdtodd[2];  // rx [0] and tx [1] next bdt even (0) or odd (1)
    byte armed;  // tx packets handed to the hardware and not yet completed (endpoints > 0)
    byte rx_length;  // bytes the rx packet handed to the hardware was armed for (endpoints > 0)
    bool halted[2];  // rx [0] and tx [1] halted by SET_FEATURE(ENDPOINT_HALT) (endpoints > 0): every token is STALLed
    byte halt_bds[2];  // rx [0] and tx [1] bds the halt armed with no packet, to STALL (bit 0 even, bit 1 odd)
    byte packetsize;
    bool inter;

    byte data_pid;  // TOKEN_IN -> data to host; TOKEN_OUT -> data from host
    int data_offset;  // current offset in data stream
    int data_length;  // max offset in data stream
    byte data_buffer[80];  // data to or from host
} endpoints[ENDPOINTS];

byte bulk_in_ep;
byte bulk_out_ep;
byte int_ep;
static byte interfaces;  // the configuration's interfaces, numbered from 0

#if SODEBUG
volatile bool usb_in_isr;
static volatile int32 usb_in_ticks;
static volatile int32 usb_out_ticks;
static volatile int32 usb_max_ticks;
#endif

bool cdcacm_attached;  // set when cdcacm host is attached
uint32 cdcacm_attached_count;

char usb_serial[33];

// decode an endpoint descriptor: record its max packet size and return its endpoint number
static
byte
endpoint_from_descriptor(const byte *descriptor)
{
    byte ep;

    ep = (byte)(descriptor[2] & 0xf);  // bEndpointAddress
    assert(ep < LENGTHOF(endpoints));
    assert(descriptor[4]);  // wMaxPacketSize
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): ep < LENGTHOF(endpoints) is asserted above
    endpoints[ep].packetsize = descriptor[4];
    return ep;
}

static
void
parse_configuration(const byte *configuration, int size)
{
    int i;

    interfaces = 0;

    // extract the interface and bulk endpoint information
    for (i = 0; i < size; i += configuration[i]) {
        if (configuration[i+1] == INTERFACE_DESCRIPTOR) {
            // interfaces are numbered from 0 (USB 2.0 9.6.5), each with only
            // alternate setting 0: SET_INTERFACE is not supported, so 0 is
            // the one GET_INTERFACE answers
            assert(configuration[i+2] == interfaces);
            assert(! configuration[i+3]);
            interfaces++;
        } else if (configuration[i+1] == ENDPOINT_DESCRIPTOR) {
            if (configuration[i+3] == BULK_ATTRIBUTES) {
                if (configuration[i+2] & 0x80) {
                    bulk_in_ep = endpoint_from_descriptor(configuration+i);
                } else {
                    bulk_out_ep = endpoint_from_descriptor(configuration+i);
                }
            } else if (configuration[i+3] == INTERRUPT_ATTRIBUTES) {
                int_ep = endpoint_from_descriptor(configuration+i);
                endpoints[int_ep].inter = 1;
            }
        }
    }
    assert(i == size);
}

// *** device ***

static byte configuration_value;  // set by SET_CONFIGURATION; 0: not configured
static byte next_address;  // set after successful status
static bool next_address_pending;  // next_address, also 0, awaits the status stage

static const byte *device_descriptor;
static int device_descriptor_length;

static const byte *configuration_descriptor;
static int configuration_descriptor_length;

static const byte *string_descriptor;
static int string_descriptor_length;

static usb_reset_cbfn reset_cbfn;
static usb_control_cbfn control_transfer_cbfn;
static usb_bulk_cbfn bulk_transfer_cbfn;

// this function puts our state machine in a waiting state, waiting
// for a usb reset from the host.
static
void
usb_device_wait(void)
{
    // enable (only) usb reset interrupt
    U1IR = 0xff;
    U1IE = _U1IE_URSTIE_MASK;

    // enable usb device mode
    U1CON = _U1CON_USBEN_MASK;

    // enable usb pull up
    U1OTGCON = _U1OTGCON_DPPULUP_MASK|_U1OTGCON_OTGEN_MASK;
}

// this function puts our state machine into the default state,
// waiting for a "set configuration" command from the host.
static
void
usb_device_default(void)
{
    // default to address 0 on reset; a SET_ADDRESS the reset cut off before
    // its status stage never takes effect
    U1ADDR = (uint8)0;
    next_address_pending = false;
    configuration_value = 0;

    // enable usb device mode
    U1CON |= _U1CON_PPBRST_MASK;
    U1CON &= ~(uint32)_U1CON_PPBRST_MASK;

    memset(bdts, 0, BDT_RAM_SIZE);
    memset(endpoints, 0, sizeof(endpoints));

    assert(configuration_descriptor);

    // extract the maximum packet size from the device descriptor
    endpoints[0].packetsize = device_descriptor[7];

    // parse the configuration descriptor
    parse_configuration(configuration_descriptor, configuration_descriptor_length);

    // enable (also) usb sleep, token done and stall handshake interrupts
    U1IR = 0xff;
    U1IE |= _U1IE_IDLEIE_MASK|_U1IE_TRNIE_MASK|_U1IE_STALLIE_MASK;
}

// enqueue a packet to the usb engine for transfer to/from the host
void
usb_device_enqueue(int endpoint, int tx, byte *buffer, int length)  // NOLINT(readability-non-const-parameter): the usb engine writes rx packets into buffer
{
    int ep;
    bool odd;
    int flags;
    int armed;
    int toggle;
    int stall;
    volatile struct bdt *bdt;

    assert((unsigned)endpoint < LENGTHOF(endpoints));

    if (tx != -1) {
        _Pragma("GCC diagnostic push") _Pragma("GCC diagnostic ignored \"-Warray-bounds\"")  // transfer up to one packet at a time; with SODEBUG, GCC also follows a failed endpoint assert() into endpoints[]
        assert(endpoints[endpoint].packetsize);
        length = MIN(length, endpoints[endpoint].packetsize);
        _Pragma("GCC diagnostic pop")
        // find the next bdt entry to use; a tx packet armed while another
        // is pending (at most one, endpoints > 0) takes the other ping-pong
        // entry and the following data toggle
        armed = (endpoint && tx == 1) ? endpoints[endpoint].armed : 0;
        assert(armed < 2);
        odd = endpoints[endpoint].bdtodd[tx] ^ armed;
        toggle = endpoints[endpoint].toggle[tx];
        if (armed) {
            toggle = toggle ? 0 : BD_FLAGS_DATA;
        }

        // initialize the bdt entry
        bdt = MYBDT(endpoint, tx, odd);
        bdt->buffer = (byte *)TF_LITTLE(KVA_TO_PA((int)buffer));
        // a halted endpoint's packet takes the bd the halt armed to STALL,
        // and stays stalled until the halt is cleared
        stall = 0;
        if (endpoints[endpoint].halt_bds[tx] & (1 << odd)) {
            endpoints[endpoint].halt_bds[tx] = (byte)(endpoints[endpoint].halt_bds[tx] & ~(1 << odd));
            stall = BD_FLAGS_STALL;
        }
        flags = TF_LITTLE(bdt->flags);
        assert(! (flags & BD_FLAGS_OWN) || stall);
        (void)flags;  // only checked by assert(); the volatile bdt read stays
        assert(length <= endpoints[endpoint].packetsize);
        if (endpoint && tx == 1) {
            endpoints[endpoint].armed++;
        }
        if (endpoint && ! tx) {
            endpoints[endpoint].rx_length = (byte)length;
        }
        bdt->flags = TF_LITTLE(BD_FLAGS_BC_ENC(length)|BD_FLAGS_OWN|toggle|BD_FLAGS_DTS|stall);
    }

    ep = _U1EP0_EPHSHK_MASK|_U1EP0_EPTXEN_MASK|_U1EP0_EPRXEN_MASK;
    ep |= endpoint?_U1EP0_EPCONDIS_MASK:0;
    // enable the packet transfer
    switch (endpoint) {
        case 0:
            U1EP0 = (uint8)(ep);
            break;
        case 1:
            U1EP1 = (uint8)(ep);
            break;
        case 2:
            U1EP2 = (uint8)(ep);
            break;
        case 3:
            U1EP3 = (uint8)(ep);
            break;
        default:
            ASSERT(0);
            break;
    }
}

static struct setup setup_buffer __attribute__ ((aligned(4)));  // from host
CASSERT(sizeof(setup_buffer) == SETUP_SIZE);

// setup always uses data0; prepare to receive setup token
static
void
arm_setup_token(void)
{
    endpoints[0].toggle[0] = 0;

    usb_device_enqueue(0, 0, (byte *)&setup_buffer, sizeof(setup_buffer));
}

// a Request Error (USB 2.0 9.2.7, 8.5.3.4): STALL the data or status stage,
// whichever the host tries next and in either direction, and take the next
// SETUP into the stalled OUT bd, which the controller accepts and so ends
// the stall; the stalled IN bd is taken back when that SETUP arrives
static
void
stall_ep0(void)
{
    volatile struct bdt *bdt;

    bdt = MYBDT(0, 1, endpoints[0].bdtodd[1]);
    assert(! (TF_LITTLE(bdt->flags) & BD_FLAGS_OWN));
    bdt->flags = TF_LITTLE(BD_FLAGS_OWN|BD_FLAGS_STALL);

    bdt = MYBDT(0, 0, endpoints[0].bdtodd[0]);
    assert(! (TF_LITTLE(bdt->flags) & BD_FLAGS_OWN));
    bdt->buffer = (byte *)TF_LITTLE(KVA_TO_PA((int)&setup_buffer));
    bdt->flags = TF_LITTLE(BD_FLAGS_BC_ENC(sizeof(setup_buffer))|BD_FLAGS_OWN|BD_FLAGS_STALL|BD_FLAGS_DTS);
}

// send the first packet of a control IN data stage from data_buffer; from
// then on the host may end the stage at any time, with the OUT status stage
// (data1) or by giving up on the transfer and sending the next SETUP (data0;
// USB 2.0 5.5.5, 8.5.3): the OUT bd takes either, so without DTS
static
void
start_control_in(int endpoint)
{
    volatile struct bdt *bdt;

    bdt = MYBDT(0, 0, endpoints[0].bdtodd[0]);
    assert(! (TF_LITTLE(bdt->flags) & BD_FLAGS_OWN));
    bdt->buffer = (byte *)TF_LITTLE(KVA_TO_PA((int)&setup_buffer));
    bdt->flags = TF_LITTLE(BD_FLAGS_BC_ENC(sizeof(setup_buffer))|BD_FLAGS_OWN);

    // data phase starts with data1
    assert(endpoints[endpoint].toggle[1] == BD_FLAGS_DATA);
    usb_device_enqueue(0, 1, endpoints[endpoint].data_buffer, MIN(endpoints[endpoint].data_length, endpoints[endpoint].packetsize));
}

// prepare to transfer the IN status stage, and to receive the next SETUP
// already: a host that gives up on the transfer sends it instead
static
void
start_status_in(void)
{
    arm_setup_token();

    // status uses data1
    assert(endpoints[0].toggle[1] == BD_FLAGS_DATA);
    usb_device_enqueue(0, 1, NULL, 0);
}

// answer a standard IN request with the n bytes put in data_buffer, no more
// than wLength; wLength 0 has no data stage, only the IN status stage
static
void
reply_control_in(int endpoint, int n, uint16 length)
{
    if (! length) {
        start_status_in();
        return;
    }
    endpoints[endpoint].data_pid = TOKEN_IN;
    endpoints[endpoint].data_length = MIN(n, length);
    start_control_in(endpoint);
}

// whether GET_STATUS names a recipient the device has: the device itself;
// an interface of the configuration, once configured; EP0 in either
// direction, and the bulk and interrupt endpoints once configured (USB 2.0
// 9.4.5); wIndex is the host's, so only those exact values
static
bool
status_recipient_exists(byte requesttype, uint16 index)
{
    if (requesttype == 0x80) {
        return ! index;
    } else if (requesttype == 0x81) {
        return configuration_value && index < interfaces;
    } else if (requesttype == 0x82) {
        return index == 0x00 || index == 0x80 ||
               (configuration_value &&
                (index == (0x80|bulk_in_ep) || index == (0x80|int_ep) || index == bulk_out_ep));
    }
    return false;
}

// copy the descriptor GET_DESCRIPTOR asks for into data_buffer; false if
// the device has no such descriptor (a Request Error)
static
bool
handle_get_descriptor(int endpoint, uint16 value, uint16 length)
{
    endpoints[endpoint].data_pid = TOKEN_IN;

    if ((value >> 8) == DEVICE_DESCRIPTOR) {
        // #1
        assert(device_descriptor_length && (size_t)device_descriptor_length <= sizeof(endpoints[endpoint].data_buffer));
        endpoints[endpoint].data_length = MIN(device_descriptor_length, length);
        memcpy(endpoints[endpoint].data_buffer, device_descriptor, (size_t)endpoints[endpoint].data_length);
    } else if ((value >> 8) == CONFIGURATION_DESCRIPTOR) {
        // #2
        assert(configuration_descriptor_length && (size_t)configuration_descriptor_length <= sizeof(endpoints[endpoint].data_buffer));
        endpoints[endpoint].data_length = MIN(configuration_descriptor_length, length);
        memcpy(endpoints[endpoint].data_buffer, configuration_descriptor, (size_t)endpoints[endpoint].data_length);
    } else if ((value >> 8) == STRING_DESCRIPTOR) {
        // #4
        int j;
        const char *p;

        // find the string descriptor
        j = usb_string_descriptor_offset(string_descriptor, string_descriptor_length, value & 0xff);
        if (j == -1) {
            return false;
        } else {
            assert(string_descriptor[j]);
            endpoints[endpoint].data_length = MIN(string_descriptor[j], length);
            memcpy(endpoints[endpoint].data_buffer, string_descriptor+j, (size_t)endpoints[endpoint].data_length);
            // decide on the template, not data_buffer: a read shorter than 3 bytes copies no character
            if (string_descriptor[j] > 2 && (string_descriptor[j+2] == '@' || string_descriptor[j+2] == '#')) {
                if (string_descriptor[j+2] == '@') {
                    // patch in the hostname
                    p = params_get_name();
                } else {
                    // patch in the serial number
                    p = usb_serial;
                }
                endpoints[endpoint].data_buffer[0] = (byte)(2 + strlen(p)*2);
                endpoints[endpoint].data_length = MIN(endpoints[endpoint].data_buffer[0], length);
                for (j = 2; j < endpoints[endpoint].data_length; j += 2) {
                    endpoints[endpoint].data_buffer[j] = (byte)*p++;
                    endpoints[endpoint].data_buffer[j+1] = '\0';
                }
            }
        }
    } else {
        // DEVICE_QUALIFIER, OTHER_SPEED_CONFIGURATION, DEBUG, ...: a
        // full-speed-only device has none of them
        return false;
    }
    return true;
}

// restart an endpoint (not EP0) at DATA0, both directions: packets already
// armed are re-toggled in the order the controller takes them, DATA0 first
static
void
reset_endpoint_toggles(int endpoint)
{
    int i;
    int tx;
    int flags;
    int toggle;
    volatile struct bdt *bdt;

    for (tx = 0; tx < 2; tx++) {
        endpoints[endpoint].toggle[tx] = 0;

        // the next bdt entry first, then the other ping-pong entry
        toggle = 0;
        for (i = 0; i < 2; i++) {
            bdt = MYBDT(endpoint, tx, endpoints[endpoint].bdtodd[tx] ^ i);
            flags = TF_LITTLE(bdt->flags);
            if (! (flags & BD_FLAGS_OWN)) {
                break;
            }
            bdt->flags = TF_LITTLE((flags & ~BD_FLAGS_DATA)|toggle);
            toggle = BD_FLAGS_DATA;
        }
    }
}

// halt an endpoint (not EP0) in one direction (SET_FEATURE(ENDPOINT_HALT)):
// every token is STALLed until the halt is cleared (USB 2.0 9.4.5); a bd
// armed with a packet keeps it for then, an unarmed one is armed to STALL,
// and usb_device_enqueue() arms the packets that follow stalled too
static
void
halt_endpoint(int endpoint, int tx)
{
    int odd;
    int flags;
    volatile struct bdt *bdt;

    endpoints[endpoint].halted[tx] = true;
    for (odd = 0; odd < 2; odd++) {
        bdt = MYBDT(endpoint, tx, odd);
        flags = TF_LITTLE(bdt->flags);
        if (flags & BD_FLAGS_OWN) {
            bdt->flags = TF_LITTLE(flags|BD_FLAGS_STALL);
        } else {
            endpoints[endpoint].halt_bds[tx] = (byte)(endpoints[endpoint].halt_bds[tx] | (1 << odd));
            bdt->flags = TF_LITTLE(BD_FLAGS_OWN|BD_FLAGS_STALL);
        }
    }
}

// end an endpoint's halt in one direction: the bds the halt armed are taken
// back, the packets armed are no longer STALLed, and the endpoint control
// register is written again, without the stall status the controller set,
// as for EP0 (usb_isr())
static
void
clear_endpoint_halt(int endpoint, int tx)
{
    int odd;
    int flags;
    volatile struct bdt *bdt;

    if (! endpoints[endpoint].halted[tx]) {
        return;
    }
    for (odd = 0; odd < 2; odd++) {
        bdt = MYBDT(endpoint, tx, odd);
        if (endpoints[endpoint].halt_bds[tx] & (1 << odd)) {
            bdt->flags = 0;
        } else {
            flags = TF_LITTLE(bdt->flags);
            bdt->flags = TF_LITTLE(flags & ~BD_FLAGS_STALL);
        }
    }
    endpoints[endpoint].halt_bds[tx] = 0;
    endpoints[endpoint].halted[tx] = false;
    usb_device_enqueue(endpoint, -1, NULL, 0);
}

// configuring the device (SET_CONFIGURATION, to 0 or 1) clears every
// endpoint's halt and restarts every endpoint but EP0 at DATA0, as it does
// the host's (USB 2.0 9.1.1.5, 9.4.5)
static
void
reset_endpoints(void)
{
    int endpoint;

    for (endpoint = 1; endpoint < ENDPOINTS; endpoint++) {
        clear_endpoint_halt(endpoint, 0);
        clear_endpoint_halt(endpoint, 1);
        reset_endpoint_toggles(endpoint);
    }
}

// handle a standard (not class or vendor) SETUP request on EP0
static
void
handle_standard_request(int endpoint, const struct setup *setup, uint16 length)
{
    uint16 value;
    uint16 index;
    int endpoint2;

    value = TF_LITTLE(setup->value);
    index = TF_LITTLE(setup->index);
    if (setup->request == REQUEST_GET_DESCRIPTOR) {
        if (! handle_get_descriptor(endpoint, value, length)) {
            stall_ep0();
            return;
        }
        start_control_in(endpoint);
        return;
    } else if (setup->request == REQUEST_GET_STATUS) {
        // of an interface or endpoint the device does not have, or not in
        // the state it has it, is a Request Error (USB 2.0 9.4.5)
        if (value || ! status_recipient_exists(setup->requesttype, index)) {
            stall_ep0();
            return;
        }
        endpoints[endpoint].data_buffer[0] = 0;
        endpoints[endpoint].data_buffer[1] = 0;
        // an endpoint's bit 0 is its halt (USB 2.0 9.4.5)
        if (setup->requesttype == 0x82) {
            endpoints[endpoint].data_buffer[0] = endpoints[index & 0x0f].halted[!! (index & 0x80)];
        }

        reply_control_in(endpoint, 2, length);
        return;
    } else if (setup->request == REQUEST_CLEAR_FEATURE) {
        // the only feature this device clears is an endpoint's halt
        // (ENDPOINT_HALT is 0), and wIndex is the host's: only an endpoint
        // this device has, number and direction, and one other than EP0
        // only once the device is configured; anything else is a Request
        // Error (USB 2.0 9.4.1)
        endpoint2 = index & 0x0f;
        if (setup->requesttype != 0x02 || value || length ||
            (index != 0x00 && index != 0x80 && index != (0x80|bulk_in_ep) &&
             index != (0x80|int_ep) && index != bulk_out_ep) ||
            (endpoint2 && ! configuration_value)) {
            stall_ep0();
            return;
        }
        // EP0's toggles are the control transfer's own; the endpoint's halt
        // ends and it restarts at DATA0, the packets already armed too
        // (USB 2.0 9.4.5)
        if (endpoint2) {
            clear_endpoint_halt(endpoint2, !! (index & 0x80));
            reset_endpoint_toggles(endpoint2);
        }
    } else if (setup->request == REQUEST_SET_FEATURE) {
        // the only feature this device sets is the halt of a bulk or
        // interrupt endpoint it has, in the configured state; anything else,
        // also EP0's halt, is a Request Error (USB 2.0 9.4.5, 9.4.9)
        if (setup->requesttype != 0x02 || value || length || ! configuration_value ||
            (index != (0x80|bulk_in_ep) && index != (0x80|int_ep) && index != bulk_out_ep)) {
            stall_ep0();
            return;
        }
        halt_endpoint(index & 0x0f, !! (index & 0x80));
    } else if (setup->request == REQUEST_SET_ADDRESS) {
        next_address = (byte)value;
        next_address_pending = true;
    } else if (setup->request == REQUEST_SET_CONFIGURATION) {
        if (value == 1) {
            cdcacm_attached_count++;
            cdcacm_attached = 1;
        } else if (! value) {
            // back to the address state: the host closed the device
            cdcacm_active = 0;
            cdcacm_attached = 0;
        } else {
            // there is only configuration 1
            stall_ep0();
            return;
        }
        configuration_value = (byte)value;
        reset_endpoints();
    } else if (setup->request == REQUEST_GET_CONFIGURATION) {
        // only of the device (USB 2.0 9.4.2)
        if (setup->requesttype != 0x80) {
            stall_ep0();
            return;
        }
        // 0 until the device is configured, and again after
        // SET_CONFIGURATION(0) or a bus reset (USB 2.0 9.4.2)
        endpoints[endpoint].data_buffer[0] = configuration_value;

        reply_control_in(endpoint, 1, length);
        return;
    } else if (setup->request == REQUEST_GET_INTERFACE) {
        // only in the configured state and of an interface the configuration
        // has; anything else is a Request Error (USB 2.0 9.4.4)
        if (setup->requesttype != 0x81 || value || ! length || ! configuration_value || index >= interfaces) {
            stall_ep0();
            return;
        }
        endpoints[endpoint].data_pid = TOKEN_IN;

        // every interface has only alternate setting 0
        endpoints[endpoint].data_length = 1;
        endpoints[endpoint].data_buffer[0] = 0;

        start_control_in(endpoint);
        return;
    } else {
        // SET_DESCRIPTOR, SET_INTERFACE, SYNCH_FRAME: none is supported
        stall_ep0();
        return;
    }

    start_status_in();
}

// an EP0 IN or OUT data stage packet completed: continue the data stage,
// or end it; the OUT status stage was prepared with the first IN packet
// (start_control_in()), the IN status stage is prepared here
static
void
handle_ep0_data(int endpoint, int tx, int pid, int bc)
{
    int rv;

    (void)tx;  // only checked by assert()
    if (pid == TOKEN_IN) {
        assert(tx);
        // we just sent data to the host
        endpoints[endpoint].data_offset += bc;
        assert(endpoints[endpoint].data_offset <= endpoints[endpoint].data_length);

        // if there's more data to send...
        if (endpoints[endpoint].data_offset != endpoints[endpoint].data_length) {
            // send it
            usb_device_enqueue(0, 1, endpoints[endpoint].data_buffer+endpoints[endpoint].data_offset, endpoints[endpoint].data_length-endpoints[endpoint].data_offset);
        } else if (bc == endpoints[endpoint].packetsize && endpoints[endpoint].data_length < TF_LITTLE(setup_buffer.length)) {
            // the data ended on a packet boundary but is shorter than
            // the host asked for; end it with a zero length packet
            usb_device_enqueue(0, 1, endpoints[endpoint].data_buffer+endpoints[endpoint].data_offset, 0);
        }
    } else {
        assert(! tx);
        // we just received data from the host; the controller
        // accepts a longer packet than it was armed for and
        // truncates it, so take no more of it than was armed:
        // a packet, and no more than the rest of wLength
        endpoints[endpoint].data_offset += MIN(bc, MIN(endpoints[endpoint].packetsize, endpoints[endpoint].data_length-endpoints[endpoint].data_offset));
        assert(endpoints[endpoint].data_offset <= endpoints[endpoint].data_length);

        // if there's more data to receive...
        if (endpoints[endpoint].data_offset != endpoints[endpoint].data_length) {
            // receive it; data_buffer can't hold a longer data
            // stage, so its packets all go to the start of it
            if ((size_t)endpoints[endpoint].data_length <= sizeof(endpoints[endpoint].data_buffer)) {
                usb_device_enqueue(0, 0, endpoints[endpoint].data_buffer+endpoints[endpoint].data_offset, endpoints[endpoint].data_length-endpoints[endpoint].data_offset);
            } else {
                usb_device_enqueue(0, 0, endpoints[endpoint].data_buffer, endpoints[endpoint].data_length-endpoints[endpoint].data_offset);
            }
        } else {
            // put it to our caller; data data_buffer could not hold was
            // dropped, and the caller gets the request without it, to
            // accept or reject
            assert(control_transfer_cbfn);
            if ((size_t)endpoints[endpoint].data_length <= sizeof(endpoints[endpoint].data_buffer)) {
                rv = control_transfer_cbfn(&setup_buffer, endpoints[endpoint].data_buffer, endpoints[endpoint].data_length);
            } else {
                rv = control_transfer_cbfn(&setup_buffer, NULL, 0);
            }
            if (rv == USB_REQUEST_ERROR) {
                // a Request Error: STALL the status stage
                stall_ep0();
                return;
            }

            start_status_in();
        }
    }
}

// *** isr ***

// called by usb on device attach
void
__ISR(_USB_1_VECTOR, PIC32IPL4)
usb_isr(void)
{
    int rv;

    assert(bdts);
    assert(! usb_in_isr);
    debug_only(usb_in_isr = true);
    debug_only(usb_in_ticks = ticks);

    IFS1CLR = _IFS1_USB1IF_MASK;

    // *** device ***

    // if we just STALLed a token of a request stall_ep0() rejected, or of a
    // halted endpoint...
    if (U1IR & _U1IR_STALLIF_MASK) {
        // the controller also sets EP0's stall status; clear it, as
        // Microchip's own stack (MLA USBStallHandler) does, so it can't
        // keep EP0 stalled past the stall its bds hold until the next SETUP
        U1EP0 &= ~(uint32)_U1EP0_EPSTALL_MASK;

        U1IR = _U1IR_STALLIF_MASK;
    }

    // if we just transferred a token...
    if (U1IR & _U1IR_TRNIF_MASK) {
        int bc;
        int tx;
        int odd;
        int pid;
        int stat;
        int flags;
        byte *data;
        int endpoint;
        uint16 length;
        volatile struct bdt *bdt;
        struct setup *setup;

        // we just completed a packet transfer
        stat = (int)U1STAT;
        tx = !! (stat & _U1STAT_DIR_MASK);
        odd = !! (stat & _U1STAT_PPBI_MASK);
        endpoint = (stat & 0xf0) >> 4;

        // toggle the data toggle flag
        endpoints[endpoint].toggle[tx] = endpoints[endpoint].toggle[tx] ? 0 : BD_FLAGS_DATA;

        // toggle the next bdt entry to use
        ASSERT(odd == endpoints[endpoint].bdtodd[tx]);
        endpoints[endpoint].bdtodd[tx] = ! endpoints[endpoint].bdtodd[tx];
        if (endpoint && tx && endpoints[endpoint].armed) {
            endpoints[endpoint].armed--;
        }

        bdt = MYBDT(endpoint, tx, odd);

        flags = TF_LITTLE(bdt->flags);
        assert(! (flags & BD_FLAGS_OWN));

        bc = BD_FLAGS_BC_DEC(flags);
        assert(bc >= 0);

        pid = BD_FLAGS_TOK_PID_DEC(flags);

        // if we're starting a new control transfer...
        if (pid == TOKEN_SETUP) {
            assert(! endpoint);
            assert(bc == 8);
            assert(! tx);

            setup = (struct setup *)TF_LITTLE((int)PA_TO_KVA((uintptr)bdt->buffer));
            assert((void *)setup == (void *)&setup_buffer);

            // take back the IN bd a rejected request left stalled, or one of
            // a transfer the host gave up on (it never completes, so the
            // controller's ping-pong pointer stays put)
            MYBDT(0, 1, endpoints[0].bdtodd[1])->flags = 0;

            // the transactions following a setup start with data1, wherever
            // the last transfer's toggles were left
            endpoints[0].toggle[0] = BD_FLAGS_DATA;
            endpoints[0].toggle[1] = BD_FLAGS_DATA;

            // a SET_ADDRESS the host gave up on before its status stage
            // never takes effect
            next_address_pending = false;

            // unsuspend the usb packet engine
            U1CON &= ~(uint32)_U1CON_TOKBUSY_MASK;

            length = TF_LITTLE(setup->length);

            endpoints[endpoint].data_pid = TOKEN_OUT;
            endpoints[endpoint].data_length = 0;
            endpoints[endpoint].data_offset = 0;

            // is this a standard command...
            if (! (setup->requesttype & 0x60)) {
                handle_standard_request(endpoint, setup, length);
            // otherwise, this is a class or vendor command; the interfaces
            // it addresses exist only once the device is configured (USB
            // 2.0 9.4.1), so until then it is a Request Error: STALL its
            // data or status stage before the caller sees it
            } else if (! configuration_value) {
                stall_ep0();
            } else {
                if (setup->requesttype & 0x80/*in*/) {
                    // host wants to receive data, get it from our caller!
                    // it goes out of data_buffer: never more than it holds,
                    // whatever wLength the host sends
                    length = (uint16)MIN(length, sizeof(endpoints[endpoint].data_buffer));
                    assert(control_transfer_cbfn);
                    rv = control_transfer_cbfn(setup, endpoints[endpoint].data_buffer, length);
                    if (rv == USB_REQUEST_ERROR) {
                        // a Request Error: STALL the data stage
                        stall_ep0();
                    } else if (! rv) {
                        // wLength 0: there is no data stage
                        assert(! length);

                        start_status_in();
                    } else {
                        assert(rv > 0);
                        assert(rv <= length);

                        // prepare to send data, TOKEN_IN(s) will follow
                        endpoints[endpoint].data_pid = TOKEN_IN;
                        endpoints[endpoint].data_length = rv;
                        start_control_in(endpoint);
                    }
                } else {
                    // host is sending data
                    if (length) {
                        // we will receive data, TOKEN_OUT(s) will follow;
                        // never armed for more than the host announced
                        endpoints[endpoint].data_length = length;
                        usb_device_enqueue(0, 0, endpoints[endpoint].data_buffer, endpoints[endpoint].data_length);
                    } else {
                        // data transfer is done; put it to our caller!
                        assert(control_transfer_cbfn);
                        rv = control_transfer_cbfn(&setup_buffer, NULL, 0);
                        if (rv == USB_REQUEST_ERROR) {
                            // a Request Error: STALL the status stage
                            stall_ep0();
                        } else {
                            start_status_in();
                        }
                    }
                }
            }
            assert((unsigned)endpoint < LENGTHOF(endpoints));
            // an OUT data stage longer than data_buffer is received and dropped
            assert(endpoints[endpoint].data_pid == TOKEN_OUT || (size_t)endpoints[endpoint].data_length <= sizeof(endpoints[endpoint].data_buffer));
        } else if (! endpoint) {
            assert(pid == TOKEN_IN || pid == TOKEN_OUT);
            data = (byte *)TF_LITTLE((int)PA_TO_KVA((uintptr)bdt->buffer));
            (void)data;  // only checked by assert(); the volatile bdt read stays

            // if this is part of the data transfer (an OUT once wLength is
            // received is not: it went into the SETUP descriptor)...
            if (pid == endpoints[endpoint].data_pid && (pid == TOKEN_IN || endpoints[endpoint].data_offset != endpoints[endpoint].data_length)) {
                assert((char *)data >= (char *)endpoints[endpoint].data_buffer && (char *)data < (char *)endpoints[endpoint].data_buffer+sizeof(endpoints[endpoint].data_buffer));
                handle_ep0_data(endpoint, tx, pid, bc);
            // otherwise; we just transferred the IN status stage; the next
            // SETUP is armed already (start_status_in()), and may be here
            } else if (pid == TOKEN_IN) {
                assert(data == PA_TO_KVA(0));

                // update our address after status: in the address state a new
                // address replaces the old one, and 0 returns the device to
                // the default state (USB 2.0 9.4.6)
                if (next_address_pending) {
                    U1ADDR = next_address;
                    next_address_pending = false;
                }
            // otherwise; we just transferred the OUT status stage, or the
            // host sent an OUT where we wait for a SETUP, which is dropped
            } else {
                assert((void *)data == (void *)&setup_buffer);

                // the status stage ends the transfer, also before the host
                // read all the data: take back the IN packet still armed,
                // but not an IN status stage the host has yet to read
                if (endpoints[endpoint].data_pid == TOKEN_IN) {
                    MYBDT(0, 1, endpoints[0].bdtodd[1])->flags = 0;
                }

                arm_setup_token();
            }
        } else if (endpoint != int_ep) {
            assert(pid == TOKEN_IN || pid == TOKEN_OUT);
            data = (byte *)TF_LITTLE((int)PA_TO_KVA((uintptr)bdt->buffer));

            // we just received or sent data from or to the host; the
            // controller accepts a longer OUT packet than it was armed for
            // and truncates it, so hand over no more of it than was armed
            if (! tx) {
                bc = MIN(bc, endpoints[endpoint].rx_length);
            }
            assert(bulk_transfer_cbfn);
            bulk_transfer_cbfn(pid == TOKEN_IN, data, bc);
        }

        // a token after a suspend means the host resumed the bus without a
        // reset: forget an idle the controller flagged while its interrupt
        // was off and watch for the next suspend again
        if (! (U1IE & _U1IE_IDLEIE_MASK)) {
            U1IR = _U1IR_IDLEIF_MASK;
            U1IE |= _U1IE_IDLEIE_MASK;
        }

        U1IR = _U1IR_TRNIF_MASK;
    }

    // if we just got reset by the host...
    if (U1IR & _U1IR_URSTIF_MASK) {
        cdcacm_active = 0;
        cdcacm_attached = 0;

        usb_device_default();

        assert(reset_cbfn);
        reset_cbfn();

        arm_setup_token();

        led_unknown_progress();

        U1IR = _U1IR_URSTIF_MASK;
    }

    // if we just went idle (suspend), print nothing until the host sends a
    // packet again; a resume keeps the configuration (USB 2.0 9.1.1.6) and
    // the host sends no SET_CONFIGURATION after it, so cdcacm stays attached
    if (U1IR & _U1IR_IDLEIF_MASK) {
        cdcacm_active = 0;

        // disable usb sleep interrupts until the host's next token
        U1IE &= ~(uint32)_U1IE_IDLEIE_MASK;
        U1IR = _U1IR_IDLEIF_MASK;
    }

    assert(usb_in_isr);
    debug_only(usb_in_isr = false);
    debug_only(usb_out_ticks = ticks);
    debug_only(usb_max_ticks = MAX(usb_max_ticks, usb_out_ticks-usb_in_ticks));
}

// this function is called by upper level code to register callback
// functions.
void
usb_register(usb_reset_cbfn reset, usb_control_cbfn control_transfer, usb_bulk_cbfn bulk_transfer)
{
    reset_cbfn = reset;
    control_transfer_cbfn = control_transfer;
    bulk_transfer_cbfn = bulk_transfer;
}

// called by upper level code to specify the device descriptor to
// return to the host.
void
usb_device_descriptor(const byte *descriptor, int length)
{
    device_descriptor = descriptor;
    device_descriptor_length = length;
}

// called by upper level code to specify the configuration descriptor
// to return to the host.
void
usb_configuration_descriptor(const byte *descriptor, int length)
{
    configuration_descriptor = descriptor;
    configuration_descriptor_length = length;
}

// called by upper level code to specify the string descriptors to
// return to the host.
void
usb_string_descriptor(const byte *descriptor, int length)
{
    string_descriptor = descriptor;
    string_descriptor_length = length;
}

void
usb_initialize(void)
{
    static __attribute__ ((aligned(512))) struct bdt bdt_ram[BDT_RAM_SIZE/sizeof(struct bdt)];

    snprintf(usb_serial, sizeof(usb_serial), "%08x%08x%08x", DEVSN3^DEVSN2, DEVSN1, DEVSN0);

    bdts = bdt_ram;

    cassert(BDT_RAM_SIZE >= LENGTHOF(endpoints)*4*sizeof(struct bdt));

    // power on
    U1PWRCbits.USBPWR = 1;

    // enable int
    IEC1bits.USB1IE = 1;
    IPC8bits.USB1IP = 4;
    IPC8bits.USB1IS = 0;

    // initialize usb bdt
    assert(! ((unsigned int)bdts & 0x1ff));
    U1BDTP1 = (uint8)(KVA_TO_PA((unsigned int)bdts) >> 8);
    U1BDTP2 = (uint8)(KVA_TO_PA((unsigned int)bdts) >> 16);
    U1BDTP3 = (uint8)(KVA_TO_PA((unsigned int)bdts) >> 24);

    // enable usb to interrupt on reset
    usb_device_wait();
}


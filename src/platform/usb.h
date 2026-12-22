// *** usb ******************************************************************

#define SETUP_SIZE  8

#define SETUP_TYPE_CLASS  1
#define SETUP_RECIP_INTERFACE  1

#define REQUEST_GET_STATUS  0x00
#define REQUEST_CLEAR_FEATURE  0x01
#define REQUEST_SET_FEATURE  0x03
#define REQUEST_SET_ADDRESS  0x05
#define REQUEST_GET_DESCRIPTOR  0x06
#define REQUEST_GET_CONFIGURATION  0x08
#define REQUEST_SET_CONFIGURATION  0x09
#define REQUEST_GET_INTERFACE  0x0a

#define DEVICE_DESCRIPTOR  1
#define CONFIGURATION_DESCRIPTOR  2
#define STRING_DESCRIPTOR  3
#define INTERFACE_DESCRIPTOR  4
#define ENDPOINT_DESCRIPTOR  5

struct setup {
    byte requesttype;  // 7:in, 6-5:type, 4-0:recip
    byte request;
    uint16 value;
    uint16 index;
    uint16 length;
};

extern volatile bool usb_in_isr;  // set when in isr

extern bool cdcacm_attached;  // set when cdcacm host is attached
extern uint32 cdcacm_attached_count;

extern char usb_serial[33];

extern byte bulk_in_ep;
extern byte bulk_out_ep;
extern byte int_ep;

// *** device ***

// enqueue a packet to the usb engine for transfer to/from the host;
// tx is 0 (rx), 1 (tx), or -1 (just re-enable the endpoint)
void
usb_device_enqueue(int endpoint, int tx, byte *buffer, int length);

typedef void (*usb_reset_cbfn)(void);
// a class or vendor request: an IN request fills buffer with its reply, at
// most length bytes, and returns its length; an OUT request takes the data
// stage's length bytes from buffer (none, or a data stage longer than EP0's
// buffer, which is dropped: NULL and 0) and returns 0; a request the
// callback does not support returns USB_REQUEST_ERROR, which EP0 STALLs
#define USB_REQUEST_ERROR  (-1)
typedef int (*usb_control_cbfn)(const struct setup *setup, byte *buffer, int length);
typedef int (*usb_bulk_cbfn)(bool in, byte *buffer, int length);

void
usb_register(usb_reset_cbfn reset, usb_control_cbfn control_transfer, usb_bulk_cbfn bulk_transfer);

void
usb_device_descriptor(const byte *descriptor, int length);

void
usb_configuration_descriptor(const byte *descriptor, int length);

void
usb_string_descriptor(const byte *descriptor, int length);

// *** init ***

void
usb_initialize(void);

// usb interrupt service routine
void
usb_isr(void);


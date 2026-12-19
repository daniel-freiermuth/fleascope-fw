// *** cdcacm.h *******************************************************

#define CDCACM_PACKET_SIZE  64  // full-speed max packet size, EP0 and bulk

extern bool force_winusb;

extern bool cdcacm_active;

typedef bool (*cdcacm_receive_cbfn)(byte *buffer, int length);

void
cdcacm_print(const byte *buffer, int length);

void
cdcacm_command_ack(void);

uint32
cdcacm_dropped(void);

void
cdcacm_register(cdcacm_receive_cbfn receive);


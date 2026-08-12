#ifndef MDPACKET_H
#define MDPACKET_H

#include <stdint.h>

/* Fixed-length wire format. All integers are big-endian on the wire.
   Price is integer-scaled by 10^4: 1234567 means 123.4567. */
struct md_packet {
	uint32_t seq;
	uint32_t price;
	uint32_t qty;
	char     symbol[8];
};

_Static_assert(sizeof(struct md_packet) == 20, "wire format must be exactly 20 bytes");

/* Retransmission request, sent unicast to the publisher's recovery port.
   Asks for every packet in [from, to] inclusive. */
struct md_request {
	uint32_t from;
	uint32_t to;
};

_Static_assert(sizeof(struct md_request) == 8, "request must be exactly 8 bytes");

#define MD_GROUP    "239.1.1.1"
#define MD_PORT     30001
#define MD_REQ_PORT 30002

/* Interface to send/receive multicast on. Loopback keeps the demo entirely
   on this machine and off any real network. */
#define MD_IFACE "127.0.0.1"

#endif

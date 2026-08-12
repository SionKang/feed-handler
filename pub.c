#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "mdpacket.h"

#define HISTORY 4096
static struct md_packet history[HISTORY];

/* Report the failing call and exit. */
static void die(const char *what)
{
	perror(what);
	exit(1);
}

/* Answer one repair request: resend every packet in the requested range that
   is still held in the history ring, back to whoever asked. */
static void serve_request(int reqfd)
{
	struct md_request req;
	struct sockaddr_in from;
	socklen_t flen = sizeof from;

	if (recvfrom(reqfd, &req, sizeof req, 0,
	             (struct sockaddr *)&from, &flen) != sizeof req)
		return;

	uint32_t lo = ntohl(req.from), hi = ntohl(req.to);
	int served = 0;

	for (uint32_t s = lo; s <= hi; s++) {
		struct md_packet *h = &history[s % HISTORY];
		if (ntohl(h->seq) != s)
			continue;
		if (sendto(reqfd, h, sizeof *h, 0, (struct sockaddr *)&from, flen) < 0) {
			perror("sendto retx");
			return;
		}
		served++;
	}

	printf("RETX request %u..%u served=%d\n", lo, hi, served);
}

/* Wait out the gap between packets, answering a repair request if one arrives
   while we wait. */
static void pace(int reqfd, int ms)
{
	struct pollfd pfd = { .fd = reqfd, .events = POLLIN };
	if (poll(&pfd, 1, ms) > 0)
		serve_request(reqfd);
}

/* Publish count sequenced packets to the multicast group, deliberately
   withholding some to simulate network loss, and serve repair requests in
   between. Every packet is kept in the history ring first, including the ones
   withheld: the loss is meant to happen in the network, so the publisher must
   still be able to resend them. */
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	const char *iface = MD_IFACE;
	int count = 1000;
	int drop_pct = 5;
	int interval_ms = 10;

	int opt;
	while ((opt = getopt(argc, argv, "n:d:i:I:")) != -1) {
		switch (opt) {
		case 'n': count = atoi(optarg); break;
		case 'd': drop_pct = atoi(optarg); break;
		case 'i': interval_ms = atoi(optarg); break;
		case 'I': iface = optarg; break;
		default:
			fprintf(stderr,
			        "usage: %s [-n count] [-d drop_pct] [-i interval_ms] [-I iface_ip]\n",
			        argv[0]);
			return 1;
		}
	}

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		die("socket");

	struct in_addr ifaddr;
	if (inet_pton(AF_INET, iface, &ifaddr) != 1) {
		fprintf(stderr, "bad interface address: %s\n", iface);
		return 1;
	}
	if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifaddr, sizeof ifaddr) < 0)
		die("IP_MULTICAST_IF");

	unsigned char loop = 1, ttl = 1;
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
	setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);

	struct sockaddr_in dst = {0};
	dst.sin_family = AF_INET;
	dst.sin_port = htons(MD_PORT);
	inet_pton(AF_INET, MD_GROUP, &dst.sin_addr);

	int reqfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (reqfd < 0)
		die("socket reqfd");

	struct sockaddr_in reqaddr = {0};
	reqaddr.sin_family = AF_INET;
	reqaddr.sin_port = htons(MD_REQ_PORT);
	reqaddr.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(reqfd, (struct sockaddr *)&reqaddr, sizeof reqaddr) < 0)
		die("bind reqfd");

	srand((unsigned)time(NULL));
	fprintf(stderr, "publishing to %s:%d, repair on port %d\n",
	        MD_GROUP, MD_PORT, MD_REQ_PORT);

	int sent = 0, dropped = 0;
	for (uint32_t seq = 1; seq <= (uint32_t)count; seq++) {
		struct md_packet p = {0};
		p.seq   = htonl(seq);
		p.price = htonl(1000000 + (uint32_t)(rand() % 20000));
		p.qty   = htonl(1 + (uint32_t)(rand() % 500));
		memcpy(p.symbol, "BTCUSDT", 8);

		history[seq % HISTORY] = p;

		if (rand() % 100 < drop_pct) {
			dropped++;
			printf("DROP seq=%u\n", seq);
		} else {
			if (sendto(fd, &p, sizeof p, 0, (struct sockaddr *)&dst, sizeof dst) < 0)
				die("sendto");
			sent++;
		}

		pace(reqfd, interval_ms);
	}

	for (int i = 0; i < 20; i++)
		pace(reqfd, 50);

	printf("publisher done: sent=%d dropped=%d\n", sent, dropped);
	close(fd);
	close(reqfd);
	return 0;
}

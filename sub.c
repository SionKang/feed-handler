#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "mdpacket.h"

#define MAX_RECOVER 64
#define MAX_PENDING 256
#define RECOVER_MS  500

static volatile sig_atomic_t stop = 0;

enum state { SYNCING, LIVE, RECOVERING };

struct detector {
	enum state state;
	uint32_t   exp_seq;

	uint32_t         need_from, need_to;
	bool             have[MAX_RECOVER];
	struct md_packet recovered[MAX_RECOVER];
	int              need_got;
	long             deadline;

	struct md_packet pending[MAX_PENDING];
	int              npending;

	int                reqfd;
	struct sockaddr_in pubaddr;

	unsigned long received, applied, gaps, lost, behind, resyncs, failed;
};

/* Ctrl-C handler. Sets a flag the main loop checks; does nothing else. */
static void on_sigint(int sig)
{
	(void)sig;
	stop = 1;
}

/* Report the failing call and exit. */
static void die(const char *what)
{
	perror(what);
	exit(1);
}

/* Milliseconds from a monotonic clock, used for the recovery deadline. */
static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/* Ask the publisher to resend every packet in [from, to]. */
static void send_request(struct detector *d, uint32_t from, uint32_t to)
{
	struct md_request req = { htonl(from), htonl(to) };
	if (sendto(d->reqfd, &req, sizeof req, 0,
	           (struct sockaddr *)&d->pubaddr, sizeof d->pubaddr) < 0)
		perror("sendto request");
}

/* Where a real feed handler would update the order book. Everything else in
   this file exists to guarantee it is called exactly once per sequence
   number, in ascending order. */
static void apply(struct detector *d, const struct md_packet *p)
{
	(void)p;
	d->applied++;
}

/* Replay the live packets held aside during a repair, reporting any further
   holes found among them. Takes them in arrival order, which assumes the
   multicast feed delivered them in sequence. */
static void drain(struct detector *d)
{
	for (int i = 0; i < d->npending; i++) {
		uint32_t seq = ntohl(d->pending[i].seq);
		if (seq < d->exp_seq) {
			d->behind++;
			continue;
		}
		if (seq > d->exp_seq) {
			uint32_t missing = seq - d->exp_seq;
			d->gaps++;
			d->lost += missing;
			printf("GAP(buffered) expected=%u got=%u missing=%u\n",
			       d->exp_seq, seq, missing);
		}
		apply(d, &d->pending[i]);
		d->exp_seq = seq + 1;
	}
	d->npending = 0;
}

/* End a repair and go back to LIVE. On success the recovered packets are
   applied in sequence order; on failure the hole is written off as lost.
   Either way the held-aside packets are replayed afterwards, so there is no
   state the handler can get stuck in. */
static void end_recovery(struct detector *d, bool ok)
{
	if (ok) {
		for (uint32_t s = d->need_from; s <= d->need_to; s++)
			apply(d, &d->recovered[s - d->need_from]);
		printf("RESYNC ok recovered=%u..%u\n", d->need_from, d->need_to);
		d->resyncs++;
	} else {
		uint32_t want = d->need_to - d->need_from + 1;
		printf("RESYNC failed %u..%u recovered=%d/%u\n",
		       d->need_from, d->need_to, d->need_got, want);
		d->failed++;
		d->lost += want - (uint32_t)d->need_got;
	}

	d->exp_seq = d->need_to + 1;
	drain(d);
	d->state = LIVE;
}

/* Classify one packet against the sequence number we were expecting, and act
   on it: apply it, open a repair, hold it aside, or discard it as already
   seen. Only the sequence number is used, so it makes no difference whether
   the packet came from the multicast feed or the repair channel. */
static void handle(struct detector *d, const struct md_packet *p)
{
	uint32_t seq = ntohl(p->seq);
	d->received++;

	switch (d->state) {
	case SYNCING:
		printf("SYNC first seq=%u\n", seq);
		apply(d, p);
		d->exp_seq = seq + 1;
		d->state = LIVE;
		return;

	case LIVE:
		if (seq == d->exp_seq) {
			apply(d, p);
			d->exp_seq = seq + 1;
		} else if (seq > d->exp_seq) {
			uint32_t missing = seq - d->exp_seq;
			d->gaps++;
			printf("GAP expected=%u got=%u missing=%u\n", d->exp_seq, seq, missing);

			if (missing > MAX_RECOVER) {
				printf("GAP too large to repair, abandoning %u\n", missing);
				d->lost += missing;
				d->failed++;
				apply(d, p);
				d->exp_seq = seq + 1;
				return;
			}

			d->need_from = d->exp_seq;
			d->need_to   = seq - 1;
			d->need_got  = 0;
			d->npending  = 0;
			memset(d->have, 0, sizeof d->have);
			d->deadline  = now_ms() + RECOVER_MS;
			d->state     = RECOVERING;

			send_request(d, d->need_from, d->need_to);
			d->pending[d->npending++] = *p;
		} else {
			d->behind++;
		}
		return;

	case RECOVERING:
		if (seq < d->need_from) {
			d->behind++;
		} else if (seq <= d->need_to) {
			uint32_t i = seq - d->need_from;
			if (d->have[i]) {
				d->behind++;
			} else {
				d->have[i] = true;
				d->recovered[i] = *p;
				d->need_got++;
			}
			if ((uint32_t)d->need_got == d->need_to - d->need_from + 1)
				end_recovery(d, true);
		} else if (d->npending < MAX_PENDING) {
			d->pending[d->npending++] = *p;
		}
		return;
	}
}

/* Join the multicast group, open the repair socket, then loop: sleep until
   either socket has data or the recovery deadline expires, and hand every
   packet that arrives to handle(). Prints a summary on Ctrl-C. */
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);

	const char *iface = MD_IFACE;
	int reqport = MD_REQ_PORT;
	struct detector d = {0};

	int opt;
	while ((opt = getopt(argc, argv, "I:R:")) != -1) {
		switch (opt) {
		case 'I': iface = optarg; break;
		case 'R': reqport = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-I iface_ip] [-R repair_port]\n", argv[0]);
			return 1;
		}
	}

	struct sigaction sa = {0};
	sa.sa_handler = on_sigint;
	sigaction(SIGINT, &sa, NULL);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		die("socket");

	int yes = 1;
	if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes) < 0)
		die("SO_REUSEADDR");

	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(MD_PORT);
	inet_pton(AF_INET, MD_GROUP, &addr.sin_addr);
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0)
		die("bind");

	struct ip_mreq mreq = {0};
	inet_pton(AF_INET, MD_GROUP, &mreq.imr_multiaddr);
	if (inet_pton(AF_INET, iface, &mreq.imr_interface) != 1) {
		fprintf(stderr, "bad interface address: %s\n", iface);
		return 1;
	}
	if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof mreq) < 0)
		die("IP_ADD_MEMBERSHIP");

	d.reqfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (d.reqfd < 0)
		die("socket reqfd");
	d.pubaddr.sin_family = AF_INET;
	d.pubaddr.sin_port = htons(reqport);
	inet_pton(AF_INET, iface, &d.pubaddr.sin_addr);

	fprintf(stderr, "joined %s:%d, repair via port %d\n", MD_GROUP, MD_PORT, reqport);

	struct pollfd pfds[2];
	pfds[0].fd = fd;
	pfds[0].events = POLLIN;
	pfds[1].fd = d.reqfd;
	pfds[1].events = POLLIN;

	while (!stop) {
		int timeout = -1;
		if (d.state == RECOVERING) {
			long left = d.deadline - now_ms();
			timeout = left > 0 ? (int)left : 0;
		}

		int r = poll(pfds, 2, timeout);
		if (r < 0) {
			if (errno == EINTR)
				break;
			perror("poll");
			break;
		}
		if (r == 0) {
			if (d.state == RECOVERING)
				end_recovery(&d, false);
			continue;
		}

		for (int i = 0; i < 2; i++) {
			if (!(pfds[i].revents & POLLIN))
				continue;
			struct md_packet p;
			ssize_t n = recv(pfds[i].fd, &p, sizeof p, 0);
			if (n == (ssize_t)sizeof p)
				handle(&d, &p);
		}
	}

	printf("summary: received=%lu applied=%lu gaps=%lu lost=%lu behind=%lu "
	       "resyncs=%lu failed=%lu\n",
	       d.received, d.applied, d.gaps, d.lost, d.behind, d.resyncs, d.failed);

	close(fd);
	close(d.reqfd);
	return 0;
}

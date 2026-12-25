/*
 * dhcp - the Kosmos DHCP client, one process per interface.
 *
 * Waits for a link, asks for an IPv4 address, checks with ARP that
 * nobody else uses it, sets the address, the default route and the DNS
 * servers, and keeps the lease renewed. When the cable is unplugged it
 * removes them again and waits for the next link.
 *
 * Usage: dhcp [-f] [-n] interface
 *   -f  stay in the foreground (log to stderr too)
 *   -n  dry run: print the first offer and exit, changing nothing
 *
 * Everything is kernel sockets: a packet socket for DHCP and ARP,
 * netlink for the link state, addresses and routes. The lease timer
 * uses CLOCK_BOOTTIME, so it keeps counting while suspended.
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#ifndef RUN_DIR
#define RUN_DIR "/run/net"
#endif
#ifndef RESOLV
#define RESOLV "/etc/resolv.conf"
#endif
#ifndef ONLINE
#define ONLINE "/usr/lib/net/online"
#endif
#define MARK "# Written by dhcp(8)"

#define START_WAIT   15   /* seconds a start waits for the first lease */
#define DECLINE_WAIT 10   /* RFC 2131: wait after refusing an address */
#define ARP_PROBES   3
#define ARP_WAIT     1    /* seconds after each probe */
#define MAX_DNS      3    /* what the libc resolver reads */

/* The fixed part of a DHCP message (RFC 2131), then options. */
#define BOOTP_LEN 236
#define MIN_LEN   300     /* some servers drop shorter messages */
#define MAX_LEN   1500

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK };
enum state { NOLINK, SELECTING, REQUESTING, PROBING, BOUND, RENEWING,
	REBINDING, WAITING };

struct lease {
	int type;
	uint32_t addr, server, mask, router;   /* network byte order */
	uint32_t dns[MAX_DNS];
	int ndns;
	uint32_t time, t1, t2;                 /* seconds */
};

static const char *ifname;
static int ifindex, metric;
static uint8_t mac[6];
static int dry_run, foreground;
static int ready_fd = -1;           /* tells the starter we are done */
static int raw_fd = -1, arp_fd = -1, udp_fd = -1, nl_fd = -1, timer_fd = -1;

static enum state state = NOLINK;
static struct lease offer, lease;
static int configured;              /* lease is set on the interface */
static uint32_t wanted;             /* last address, to ask for it again */
static uint32_t xid;
static int tries;
static int64_t started, sent, bound_at;

static volatile sig_atomic_t quit;

static void on_signal(int sig)
{
	(void)sig;
	quit = 1;
}

static void die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	fprintf(stderr, "dhcp: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(1);
}

static const char *ip(uint32_t a)
{
	static char buf[4][INET_ADDRSTRLEN];
	static int i;

	i = (i + 1) % 4;
	return inet_ntop(AF_INET, &a, buf[i], sizeof(buf[i]));
}

/* ---- time ---------------------------------------------------------- */

static int64_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_BOOTTIME, &ts);
	return ts.tv_sec;
}

/* Fire once at that second of CLOCK_BOOTTIME, 0 to disarm. */
static void timer_at(int64_t when)
{
	struct itimerspec it;

	memset(&it, 0, sizeof(it));
	it.it_value.tv_sec = when;
	timerfd_settime(timer_fd, TFD_TIMER_ABSTIME, &it, NULL);
}

/* ---- parsing: every byte here comes from the network --------------- */

static uint16_t get16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
		(uint32_t)p[2] << 8 | p[3];
}

static uint32_t sum(const uint8_t *p, size_t len, uint32_t acc)
{
	for (; len > 1; p += 2, len -= 2)
		acc += get16(p);
	if (len)
		acc += (uint32_t)p[0] << 8;
	return acc;
}

static uint16_t fold(uint32_t acc)
{
	while (acc >> 16)
		acc = (acc & 0xffff) + (acc >> 16);
	return (uint16_t)~acc;
}

/* An address a host can have: not 0/8, loopback, multicast or beyond. */
static int usable(uint32_t a)
{
	uint8_t top = (uint8_t)(ntohl(a) >> 24);

	return top != 0 && top != 127 && top < 224;
}

static void read_options(const uint8_t *p, size_t len, struct lease *l,
	int *overload)
{
	size_t i = 0;

	while (i < len) {
		uint8_t code = p[i++], n;
		const uint8_t *v;

		if (code == 0)
			continue;
		if (code == 255 || i >= len)
			return;
		n = p[i++];
		if (n > len - i)
			return;
		v = p + i;
		i += n;

		if (code == 53 && n == 1)
			l->type = v[0];
		else if (code == 52 && n == 1 && overload)
			*overload = v[0];
		else if (code == 1 && n == 4)
			memcpy(&l->mask, v, 4);
		else if (code == 3 && n >= 4)
			memcpy(&l->router, v, 4);
		else if (code == 54 && n == 4)
			memcpy(&l->server, v, 4);
		else if (code == 51 && n == 4)
			l->time = get32(v);
		else if (code == 58 && n == 4)
			l->t1 = get32(v);
		else if (code == 59 && n == 4)
			l->t2 = get32(v);
		else if (code == 6) {
			for (l->ndns = 0; n >= 4; v += 4, n -= 4) {
				uint32_t a;

				memcpy(&a, v, 4);
				if (l->ndns < MAX_DNS && a && a != 0xffffffff)
					l->dns[l->ndns++] = a;
			}
		}
	}
}

/* Prefix length of a netmask, -1 if its ones are not contiguous. */
static int prefix(uint32_t mask)
{
	uint32_t m = ntohl(mask);
	int n = 0;

	while (n < 32 && (m & 0x80000000u)) {
		m <<= 1;
		n++;
	}
	return m ? -1 : n;
}

/*
 * Read an IP packet holding a DHCP reply for us. sum_ok means the
 * kernel vouches for the UDP checksum. Returns 0 and fills in the
 * lease, or -1 if it is anything else.
 */
static int parse(const uint8_t *p, size_t len, int sum_ok, uint32_t id,
	const uint8_t *hw, struct lease *l)
{
	const uint8_t *u, *b;
	size_t ihl, total, ulen;
	int overload = 0;

	if (len < 20 || p[0] >> 4 != 4)
		return -1;
	ihl = (size_t)(p[0] & 15) * 4;
	total = get16(p + 2);
	if (ihl < 20 || total > len || total < ihl + 8)
		return -1;
	if (p[9] != 17 || (get16(p + 6) & 0x3fff) || fold(sum(p, ihl, 0)))
		return -1;
	u = p + ihl;
	ulen = get16(u + 4);
	if (ulen > total - ihl || ulen < 8 + BOOTP_LEN + 4)
		return -1;
	if (get16(u) != 67 || get16(u + 2) != 68)
		return -1;
	if (!sum_ok && get16(u + 6)) {
		uint32_t acc = sum(p + 12, 8, 17 + (uint32_t)ulen);

		if (fold(sum(u, ulen, acc)))
			return -1;
	}

	b = u + 8;
	ulen -= 8;
	if (b[0] != 2 || b[1] != 1 || b[2] != 6 || get32(b + 4) != id ||
	    memcmp(b + 28, hw, 6) != 0 ||
	    get32(b + BOOTP_LEN) != 0x63825363)
		return -1;

	memset(l, 0, sizeof(*l));
	memcpy(&l->addr, b + 16, 4);
	read_options(b + BOOTP_LEN + 4, ulen - BOOTP_LEN - 4, l, &overload);
	if (overload & 1)
		read_options(b + 108, 128, l, NULL);
	if (overload & 2)
		read_options(b + 44, 64, l, NULL);

	if (l->type == NAK)
		return 0;
	if ((l->type != OFFER && l->type != ACK) || !usable(l->addr) ||
	    !l->server || !l->time)
		return -1;
	if (!l->mask) {
		uint32_t a = ntohl(l->addr);

		l->mask = htonl(a >> 31 == 0 ? 0xff000000u :
			a >> 30 == 2 ? 0xffff0000u : 0xffffff00u);
	}
	if (prefix(l->mask) < 1)
		return -1;
	if (l->router && !usable(l->router))
		l->router = 0;
	if (l->time < 10)
		l->time = 10;
	if (!l->t2 || l->t2 >= l->time)
		l->t2 = l->time - l->time / 8;
	if (!l->t1 || l->t1 >= l->t2)
		l->t1 = l->time / 2 < l->t2 ? l->time / 2 : l->t2 / 2;
	return 0;
}

#ifdef FUZZ
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len)
{
	static const uint8_t hw[6] = { 2, 0, 0, 0, 0, 1 };
	uint8_t pkt[MAX_LEN];
	struct lease l;
	uint16_t s;

	parse(data, len, 1, 0x12345678, hw, &l);
	/* And once more with the fixed fields made valid. */
	if (len < 20 + 8 + BOOTP_LEN + 4 || len > sizeof(pkt))
		return 0;
	memcpy(pkt, data, len);
	pkt[0] = 0x45;
	pkt[2] = (uint8_t)(len >> 8);
	pkt[3] = (uint8_t)len;
	pkt[6] = pkt[7] = pkt[10] = pkt[11] = 0;
	pkt[9] = 17;
	s = fold(sum(pkt, 20, 0));
	pkt[10] = (uint8_t)(s >> 8);
	pkt[11] = (uint8_t)s;
	pkt[20] = pkt[22] = 0;
	pkt[21] = 67;
	pkt[23] = 68;
	pkt[24] = (uint8_t)((len - 20) >> 8);
	pkt[25] = (uint8_t)(len - 20);
	memcpy(pkt + 28, "\2\1\6", 3);
	memcpy(pkt + 32, "\x12\x34\x56\x78", 4);
	memcpy(pkt + 56, hw, 6);
	memcpy(pkt + 28 + BOOTP_LEN, "\x63\x82\x53\x63", 4);
	if (parse(pkt, len, 1, 0x12345678, hw, &l) == 0 && l.type != NAK &&
	    (l.ndns > MAX_DNS || l.t1 >= l.t2 || l.t2 >= l.time ||
	     prefix(l.mask) < 1))
		abort();
	return 0;
}
#endif

/* ---- netlink: link state, address, route --------------------------- */

struct nlreq {
	struct nlmsghdr h;
	union {
		struct ifinfomsg link;
		struct ifaddrmsg addr;
		struct rtmsg route;
	} u;
	char attrs[128];
};

static void attr(struct nlreq *r, int type, const void *data, size_t len)
{
	struct rtattr *a = (struct rtattr *)
		((char *)r + NLMSG_ALIGN(r->h.nlmsg_len));

	a->rta_type = (unsigned short)type;
	a->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(a), data, len);
	r->h.nlmsg_len = NLMSG_ALIGN(r->h.nlmsg_len) + RTA_ALIGN(a->rta_len);
}

/* Send one request on its own socket and return the kernel's answer. */
static int nl_do(struct nlreq *r)
{
	union { struct nlmsghdr h; char c[1024]; } buf;
	int fd, err = EIO;
	ssize_t n;

	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return errno;
	r->h.nlmsg_flags |= NLM_F_REQUEST | NLM_F_ACK;
	if (send(fd, r, r->h.nlmsg_len, 0) < 0) {
		err = errno;
	} else {
		n = recv(fd, &buf, sizeof(buf), 0);
		if (n >= (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr)) &&
		    buf.h.nlmsg_type == NLMSG_ERROR)
			err = -((struct nlmsgerr *)NLMSG_DATA(&buf.h))->error;
	}
	close(fd);
	return err;
}

static int set_addr(int add, const struct lease *l)
{
	struct ifa_cacheinfo life;
	uint32_t bcast = l->addr | ~l->mask;
	struct nlreq r;

	memset(&r, 0, sizeof(r));
	r.h.nlmsg_len = NLMSG_LENGTH(sizeof(r.u.addr));
	r.h.nlmsg_type = add ? RTM_NEWADDR : RTM_DELADDR;
	r.h.nlmsg_flags = add ? NLM_F_CREATE | NLM_F_REPLACE : 0;
	r.u.addr.ifa_family = AF_INET;
	r.u.addr.ifa_prefixlen = (unsigned char)prefix(l->mask);
	r.u.addr.ifa_index = (unsigned)ifindex;
	attr(&r, IFA_LOCAL, &l->addr, 4);
	attr(&r, IFA_ADDRESS, &l->addr, 4);
	if (add) {
		uint32_t m = (uint32_t)metric;

		if (prefix(l->mask) < 31)
			attr(&r, IFA_BROADCAST, &bcast, 4);
		/* If we die, the kernel drops the address on time. */
		memset(&life, 0, sizeof(life));
		life.ifa_valid = life.ifa_prefered = l->time;
		attr(&r, IFA_CACHEINFO, &life, sizeof(life));
		attr(&r, IFA_RT_PRIORITY, &m, 4);
	}
	return nl_do(&r);
}

static int set_route(int add, const struct lease *l)
{
	uint32_t m = (uint32_t)metric;
	struct nlreq r;

	memset(&r, 0, sizeof(r));
	r.h.nlmsg_len = NLMSG_LENGTH(sizeof(r.u.route));
	r.h.nlmsg_type = add ? RTM_NEWROUTE : RTM_DELROUTE;
	r.h.nlmsg_flags = add ? NLM_F_CREATE | NLM_F_REPLACE : 0;
	r.u.route.rtm_family = AF_INET;
	r.u.route.rtm_table = RT_TABLE_MAIN;
	r.u.route.rtm_protocol = RTPROT_DHCP;
	r.u.route.rtm_scope = RT_SCOPE_UNIVERSE;
	r.u.route.rtm_type = RTN_UNICAST;
	r.u.route.rtm_flags = RTNH_F_ONLINK;
	attr(&r, RTA_GATEWAY, &l->router, 4);
	attr(&r, RTA_OIF, &ifindex, 4);
	attr(&r, RTA_PRIORITY, &m, 4);
	if (add)
		attr(&r, RTA_PREFSRC, &l->addr, 4);
	return nl_do(&r);
}

static int link_up(void)
{
	struct nlreq r;

	memset(&r, 0, sizeof(r));
	r.h.nlmsg_len = NLMSG_LENGTH(sizeof(r.u.link));
	r.h.nlmsg_type = RTM_NEWLINK;
	r.u.link.ifi_index = ifindex;
	r.u.link.ifi_flags = r.u.link.ifi_change = IFF_UP;
	return nl_do(&r);
}

/* 1 if the link works right now (cable in, wifi associated). */
static int link_running(void)
{
	struct ifreq ifr;

	memset(&ifr, 0, sizeof(ifr));
	strcpy(ifr.ifr_name, ifname);
	if (ioctl(arp_fd, SIOCGIFFLAGS, &ifr) < 0)
		return -1;
	return (ifr.ifr_flags & IFF_UP) && (ifr.ifr_flags & IFF_RUNNING);
}

/* ---- DNS ------------------------------------------------------------ */

/*
 * Each interface leaves its servers in RUN_DIR/<metric>-<if>.dns and
 * resolv.conf is rebuilt from all of them, wired first. The names sort
 * in that order. A resolv.conf not written by us is kept as .orig.
 */
static void write_resolv(void)
{
	char line[128], seen[MAX_DNS][128], tmp[] = RESOLV ".XXXXXX";
	char path[300];
	int kinds[2] = { 100, 600 }, k, fd, j, n = 0;
	struct if_nameindex *ifs, *i;
	FILE *f, *in;

	fd = mkstemp(tmp);
	if (fd < 0 || !(f = fdopen(fd, "w"))) {
		syslog(LOG_ERR, "cannot write " RESOLV ": %s", strerror(errno));
		return;
	}
	fputs(MARK "\n", f);
	ifs = if_nameindex();
	for (k = 0; k < 2; k++)
		for (i = ifs; i && i->if_index; i++) {
			snprintf(path, sizeof(path), RUN_DIR "/%d-%s.dns",
				kinds[k], i->if_name);
			if (!(in = fopen(path, "r")))
				continue;
			while (n < MAX_DNS && fgets(line, sizeof(line), in)) {
				/* Cable and wifi often give the same ones. */
				for (j = 0; j < n && strcmp(seen[j], line); j++)
					;
				if (j < n)
					continue;
				strcpy(seen[n++], line);
				fputs(line, f);
			}
			fclose(in);
		}
	if (ifs)
		if_freenameindex(ifs);
	fchmod(fd, 0644);
	if (fclose(f) != 0 || n == 0) {
		/* No servers left: the old file does no harm. */
		unlink(tmp);
		return;
	}
	if ((in = fopen(RESOLV, "r"))) {
		if (!fgets(line, sizeof(line), in) ||
		    strncmp(line, MARK, strlen(MARK)) != 0) {
			unlink(RESOLV ".orig");
			if (link(RESOLV, RESOLV ".orig") < 0)
				syslog(LOG_WARNING, "no copy of " RESOLV);
		}
		fclose(in);
	}
	if (rename(tmp, RESOLV) < 0) {
		syslog(LOG_ERR, "cannot write " RESOLV ": %s", strerror(errno));
		unlink(tmp);
	}
}

static void set_dns(const struct lease *l)
{
	char path[300];
	int i, lock;
	FILE *f;

	/* Two clients must not rebuild it at the same time. */
	lock = open(RUN_DIR "/resolv.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (lock >= 0)
		flock(lock, LOCK_EX);
	snprintf(path, sizeof(path), RUN_DIR "/%d-%s.dns", metric, ifname);
	if (!l || !l->ndns) {
		unlink(path);
	} else if ((f = fopen(path, "w"))) {
		for (i = 0; i < l->ndns; i++)
			fprintf(f, "nameserver %s\n", ip(l->dns[i]));
		fclose(f);
	}
	write_resolv();
	if (lock >= 0)
		close(lock);
}

/* ---- sending -------------------------------------------------------- */

static uint8_t *opt(uint8_t *p, int code, const void *data, size_t len)
{
	*p++ = (uint8_t)code;
	*p++ = (uint8_t)len;
	memcpy(p, data, len);
	return p + len;
}

static void put16(uint8_t *p, unsigned v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

/* RENEWING goes straight to the server, everything else is broadcast. */
static void send_msg(int type)
{
	static const uint8_t ask[] = { 1, 3, 6, 51, 54, 58, 59 };
	uint8_t pkt[20 + 8 + 576], *b = pkt + 28, *p, t = (uint8_t)type, id[7];
	uint32_t src = 0, dst = 0xffffffff;
	int bound = state == RENEWING || state == REBINDING;
	struct sockaddr_ll ll;
	struct sockaddr_in to;
	size_t len;
	ssize_t r;
	int64_t secs = now() - started;

	memset(pkt, 0, sizeof(pkt));
	b[0] = b[1] = 1;
	b[2] = 6;
	b[4] = (uint8_t)(xid >> 24);
	b[5] = (uint8_t)(xid >> 16);
	put16(b + 6, xid & 0xffff);
	put16(b + 8, secs > 0xffff ? 0xffff : (unsigned)secs);
	if (bound) {
		src = lease.addr;
		memcpy(b + 12, &src, 4);
	}
	memcpy(b + 28, mac, 6);
	memcpy(b + BOOTP_LEN, "\x63\x82\x53\x63", 4);
	p = b + BOOTP_LEN + 4;
	p = opt(p, 53, &t, 1);
	id[0] = 1;
	memcpy(id + 1, mac, 6);
	p = opt(p, 61, id, 7);
	if (type == DISCOVER && wanted)
		p = opt(p, 50, &wanted, 4);
	if ((type == REQUEST && !bound) || type == DECLINE) {
		p = opt(p, 50, &offer.addr, 4);
		p = opt(p, 54, &offer.server, 4);
	}
	if (type != DECLINE)
		p = opt(p, 55, ask, sizeof(ask));
	*p++ = 255;
	len = (size_t)(p - b);
	if (len < MIN_LEN)
		len = MIN_LEN;

	if (state == RENEWING) {
		memset(&to, 0, sizeof(to));
		to.sin_family = AF_INET;
		to.sin_port = htons(67);
		to.sin_addr.s_addr = lease.server;
		r = sendto(udp_fd, b, len, 0, (struct sockaddr *)&to,
			sizeof(to));
	} else {
		put16(pkt + 20, 68);
		put16(pkt + 22, 67);
		put16(pkt + 24, (unsigned)len + 8);
		pkt[0] = 0x45;
		put16(pkt + 2, (unsigned)len + 28);
		pkt[8] = 64;
		pkt[9] = 17;
		memcpy(pkt + 12, &src, 4);
		memcpy(pkt + 16, &dst, 4);
		put16(pkt + 10, fold(sum(pkt, 20, 0)));
		put16(pkt + 26, fold(sum(pkt + 20, len + 8,
			sum(pkt + 12, 8, 17 + (uint32_t)len + 8))));
		if (!pkt[26] && !pkt[27])
			pkt[26] = pkt[27] = 0xff;
		memset(&ll, 0, sizeof(ll));
		ll.sll_family = AF_PACKET;
		ll.sll_protocol = htons(ETH_P_IP);
		ll.sll_ifindex = ifindex;
		ll.sll_halen = 6;
		memset(ll.sll_addr, 0xff, 6);
		r = sendto(raw_fd, pkt, len + 28, 0, (struct sockaddr *)&ll,
			sizeof(ll));
	}
	if (r < 0)
		syslog(LOG_WARNING, "%s: send: %s", ifname, strerror(errno));
}

/* RFC 5227 probe: "who has this address?", without claiming it. */
static void send_arp(uint32_t addr, int announce)
{
	struct ether_arp_pkt {
		struct arphdr h;
		uint8_t sha[6], spa[4], tha[6], tpa[4];
	} a;
	struct sockaddr_ll ll;

	memset(&a, 0, sizeof(a));
	a.h.ar_hrd = htons(ARPHRD_ETHER);
	a.h.ar_pro = htons(ETH_P_IP);
	a.h.ar_hln = 6;
	a.h.ar_pln = 4;
	a.h.ar_op = htons(ARPOP_REQUEST);
	memcpy(a.sha, mac, 6);
	if (announce)
		memcpy(a.spa, &addr, 4);
	memcpy(a.tpa, &addr, 4);
	memset(&ll, 0, sizeof(ll));
	ll.sll_family = AF_PACKET;
	ll.sll_protocol = htons(ETH_P_ARP);
	ll.sll_ifindex = ifindex;
	ll.sll_halen = 6;
	memset(ll.sll_addr, 0xff, 6);
	if (sendto(arp_fd, &a, sizeof(a), 0, (struct sockaddr *)&ll,
	    sizeof(ll)) < 0)
		syslog(LOG_WARNING, "%s: arp: %s", ifname, strerror(errno));
}

/* ---- state machine -------------------------------------------------- */

static void ready(void)
{
	if (ready_fd >= 0) {
		if (write(ready_fd, "", 1) < 0) { /* the starter is gone */ }
		close(ready_fd);
		ready_fd = -1;
	}
}

static void unconfigure(void)
{
	if (!configured)
		return;
	if (lease.router)
		set_route(0, &lease);
	set_addr(0, &lease);
	set_dns(NULL);
	configured = 0;
	syslog(LOG_INFO, "%s: released %s", ifname, ip(lease.addr));
}

static void new_xid(void)
{
	if (getrandom(&xid, sizeof(xid), 0) != sizeof(xid))
		xid = (uint32_t)now() ^ (uint32_t)getpid() << 16;
}

/* Send, and set the timer to send again: 2, 4, 8, 16, 32, 60, 60... */
static void send_again(int type)
{
	int wait = tries < 5 ? 2 << tries : 60;

	tries++;
	sent = now();
	send_msg(type);
	timer_at(sent + wait);
}

static void discover(void)
{
	state = SELECTING;
	tries = 0;
	started = now();
	new_xid();
	send_again(DISCOVER);
}

/*
 * RENEWING and REBINDING: RFC 2131 halves the time left until the next
 * limit, down to a minute (less if the limit comes sooner).
 */
static void send_renew(void)
{
	int64_t limit = bound_at + (state == RENEWING ? lease.t2 : lease.time);
	int64_t left, t;

	sent = now();
	send_msg(REQUEST);
	t = now();
	left = limit - t;
	timer_at(left > 120 ? t + left / 2 : left > 60 ? t + 60 :
		left > 0 ? limit : t + 1);
}

/*
 * Tell the rest of the system that there is network (the clock is set
 * then). Forks twice: init reaps the script, and we never wait for it.
 */
static void run_online(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		if (fork() == 0) {
			signal(SIGPIPE, SIG_DFL);
			execl(ONLINE, ONLINE, ifname, (char *)NULL);
		}
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

static void configure(void)
{
	int err;

	if (configured && (lease.addr != offer.addr ||
	    lease.mask != offer.mask || lease.router != offer.router))
		unconfigure();
	lease = offer;
	bound_at = sent;
	err = set_addr(1, &lease);
	if (!err && lease.router)
		err = set_route(1, &lease);
	if (err)
		syslog(LOG_ERR, "%s: cannot set %s: %s", ifname,
			ip(lease.addr), strerror(err));
	if (!configured) {
		send_arp(lease.addr, 1);
		syslog(LOG_INFO, "%s: %s/%d, router %s, lease %lu s", ifname,
			ip(lease.addr), prefix(lease.mask),
			lease.router ? ip(lease.router) : "none",
			(unsigned long)lease.time);
	}
	configured = 1;
	wanted = lease.addr;
	set_dns(&lease);
	if (!err)
		run_online();
	state = BOUND;
	/* An infinite lease never needs renewing. */
	timer_at(lease.time == 0xffffffff ? 0 : bound_at + lease.t1);
	ready();
}

static void link_changed(int running)
{
	socklen_t len = sizeof(int);
	int old;

	if (running && state == NOLINK) {
		syslog(LOG_INFO, "%s: link up", ifname);
		/* While down they noted an error for the next send. */
		getsockopt(raw_fd, SOL_SOCKET, SO_ERROR, &old, &len);
		getsockopt(arp_fd, SOL_SOCKET, SO_ERROR, &old, &len);
		discover();
	} else if (!running && state != NOLINK) {
		syslog(LOG_INFO, "%s: link down", ifname);
		unconfigure();
		state = NOLINK;
		timer_at(0);
		ready();
	}
}

static void on_timer(void)
{
	int64_t t = now();

	switch (state) {
	case NOLINK:
		break;
	case WAITING:
		discover();
		break;
	case SELECTING:
		send_again(DISCOVER);
		break;
	case REQUESTING:
		if (tries < 4)
			send_again(REQUEST);
		else
			discover();
		break;
	case PROBING:
		if (tries < ARP_PROBES) {
			tries++;
			send_arp(offer.addr, 0);
			timer_at(t + ARP_WAIT);
		} else {
			configure();
		}
		break;
	case BOUND:
		state = RENEWING;
		started = t;
		new_xid();
		/* fall through */
	case RENEWING:
	case REBINDING:
		/* After a long suspend more than one limit may be past. */
		if (t >= bound_at + lease.time) {
			syslog(LOG_INFO, "%s: lease expired", ifname);
			unconfigure();
			discover();
			break;
		}
		if (t >= bound_at + lease.t2)
			state = REBINDING;
		send_renew();
		break;
	}
}

static void print_offer(const struct lease *l)
{
	int i;

	printf("address %s/%d\n", ip(l->addr), prefix(l->mask));
	if (l->router)
		printf("router  %s\n", ip(l->router));
	for (i = 0; i < l->ndns; i++)
		printf("dns     %s\n", ip(l->dns[i]));
	printf("server  %s\nlease   %lu s\n", ip(l->server),
		(unsigned long)l->time);
}

static void on_reply(const struct lease *l)
{
	if (state == SELECTING && l->type == OFFER) {
		if (dry_run) {
			print_offer(l);
			exit(0);
		}
		offer = *l;
		state = REQUESTING;
		tries = 0;
		send_again(REQUEST);
		return;
	}
	if (state != REQUESTING && state != RENEWING && state != REBINDING)
		return;
	/* Another server's opinion on our request does not count. */
	if (state == REQUESTING && l->server != offer.server)
		return;
	if (l->type == NAK) {
		if (state == RENEWING && l->server && l->server != lease.server)
			return;
		syslog(LOG_INFO, "%s: the server refused %s", ifname,
			ip(state == REQUESTING ? offer.addr : lease.addr));
		unconfigure();
		wanted = 0;
		state = WAITING;
		timer_at(now() + 1);
	} else if (l->type == ACK) {
		int known = state != REQUESTING && l->addr == lease.addr;

		offer = *l;
		if (known) {
			configure();
			return;
		}
		if (state != REQUESTING)
			unconfigure();
		state = PROBING;
		tries = 1;
		send_arp(offer.addr, 0);
		timer_at(now() + ARP_WAIT);
	}
}

static void on_packet(void)
{
	uint8_t buf[MAX_LEN];
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(struct tpacket_auxdata))]; } ctl;
	struct iovec iov = { buf, sizeof(buf) };
	struct msghdr m;
	struct cmsghdr *c;
	struct lease l;
	int sum_ok = 0;
	ssize_t n;

	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_control = &ctl;
	m.msg_controllen = sizeof(ctl);
	n = recvmsg(raw_fd, &m, MSG_DONTWAIT);
	if (n <= 0)
		return;
	for (c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
		if (c->cmsg_level == SOL_PACKET &&
		    c->cmsg_type == PACKET_AUXDATA) {
			struct tpacket_auxdata aux;

			/* Virtual links leave the checksum to the card. */
			memcpy(&aux, CMSG_DATA(c), sizeof(aux));
			sum_ok = !!(aux.tp_status & TP_STATUS_CSUMNOTREADY);
		}
	if (parse(buf, (size_t)n, sum_ok, xid, mac, &l) == 0)
		on_reply(&l);
}

/* While probing, anyone else speaking for the address is a conflict. */
static void on_arp(void)
{
	uint8_t a[64];
	ssize_t n = recv(arp_fd, a, sizeof(a), MSG_DONTWAIT);
	int sender, prober;

	if (n < 28 || state != PROBING || get16(a) != ARPHRD_ETHER ||
	    get16(a + 2) != ETH_P_IP || a[4] != 6 || a[5] != 4 ||
	    memcmp(a + 8, mac, 6) == 0)
		return;
	sender = memcmp(a + 14, &offer.addr, 4) == 0;
	prober = memcmp(a + 24, &offer.addr, 4) == 0 &&
		get16(a + 6) == ARPOP_REQUEST && get32(a + 14) == 0;
	if (!sender && !prober)
		return;
	syslog(LOG_WARNING, "%s: %s is already used by "
		"%02x:%02x:%02x:%02x:%02x:%02x", ifname, ip(offer.addr),
		a[8], a[9], a[10], a[11], a[12], a[13]);
	send_msg(DECLINE);
	wanted = 0;
	state = WAITING;
	timer_at(now() + DECLINE_WAIT);
}

static void on_netlink(void)
{
	union { struct nlmsghdr h; char c[8192]; } buf;
	ssize_t n = recv(nl_fd, &buf, sizeof(buf), MSG_DONTWAIT);
	struct nlmsghdr *h;
	int r;

	if (n < 0) {
		/* Messages were lost: look at the link itself. */
		if (errno == ENOBUFS && (r = link_running()) >= 0)
			link_changed(r);
		return;
	}
	for (h = &buf.h; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
		struct ifinfomsg *i = NLMSG_DATA(h);

		if ((h->nlmsg_type != RTM_NEWLINK &&
		    h->nlmsg_type != RTM_DELLINK) || i->ifi_index != ifindex)
			continue;
		/* AF_BRIDGE messages are about ports, not the link. */
		if (i->ifi_family != AF_UNSPEC)
			continue;
		if (h->nlmsg_type == RTM_DELLINK) {
			syslog(LOG_INFO, "%s: interface removed", ifname);
			quit = 1;
			return;
		}
		link_changed((i->ifi_flags & IFF_UP) &&
			(i->ifi_flags & IFF_RUNNING));
	}
}

/* ---- setup ---------------------------------------------------------- */

static void open_sockets(void)
{
	/* IPv4, UDP, not a fragment, to port 68. The kernel drops the rest. */
	struct sock_filter code[] = {
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 9),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17, 0, 6),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 6),
		BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 0x1fff, 4, 0),
		BPF_STMT(BPF_LDX | BPF_B | BPF_MSH, 0),
		BPF_STMT(BPF_LD | BPF_H | BPF_IND, 2),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 68, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, 0xffff),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	struct sock_fprog prog = { sizeof(code) / sizeof(code[0]), code };
	struct sockaddr_ll ll;
	struct sockaddr_nl nl;
	struct sockaddr_in in;
	int on = 1, type = SOCK_DGRAM | SOCK_CLOEXEC;

	memset(&ll, 0, sizeof(ll));
	ll.sll_family = AF_PACKET;
	ll.sll_ifindex = ifindex;
	/* Protocol 0 receives nothing until bind, after the filter is on. */
	raw_fd = socket(AF_PACKET, type, 0);
	ll.sll_protocol = htons(ETH_P_IP);
	if (raw_fd < 0 ||
	    setsockopt(raw_fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog,
		sizeof(prog)) < 0 ||
	    setsockopt(raw_fd, SOL_PACKET, PACKET_AUXDATA, &on,
		sizeof(on)) < 0 ||
	    bind(raw_fd, (struct sockaddr *)&ll, sizeof(ll)) < 0)
		die("packet socket: %s", strerror(errno));

	arp_fd = socket(AF_PACKET, type, 0);
	ll.sll_protocol = htons(ETH_P_ARP);
	if (arp_fd < 0 || bind(arp_fd, (struct sockaddr *)&ll, sizeof(ll)) < 0)
		die("arp socket: %s", strerror(errno));

	timer_fd = timerfd_create(CLOCK_BOOTTIME, TFD_CLOEXEC | TFD_NONBLOCK);
	if (timer_fd < 0)
		die("timer: %s", strerror(errno));

	nl_fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	memset(&nl, 0, sizeof(nl));
	nl.nl_family = AF_NETLINK;
	nl.nl_groups = RTMGRP_LINK;
	if (nl_fd < 0 || bind(nl_fd, (struct sockaddr *)&nl, sizeof(nl)) < 0)
		die("netlink: %s", strerror(errno));
	if (dry_run)
		return;

	/*
	 * Renewals leave from here. Replies are read from the packet
	 * socket; this one only keeps the kernel from refusing them.
	 */
	udp_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	memset(&in, 0, sizeof(in));
	in.sin_family = AF_INET;
	in.sin_port = htons(68);
	if (udp_fd < 0 ||
	    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0 ||
	    setsockopt(udp_fd, SOL_SOCKET, SO_BINDTODEVICE, ifname,
		(socklen_t)strlen(ifname) + 1) < 0 ||
	    bind(udp_fd, (struct sockaddr *)&in, sizeof(in)) < 0)
		die("port 68: %s", strerror(errno));
}

/* The lock is the truth about who runs, the number is for `net`. */
static int take_pidfile(void)
{
	char path[300];
	int fd;

	mkdir(RUN_DIR, 0755);
	snprintf(path, sizeof(path), RUN_DIR "/%s.pid", ifname);
	fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0)
		die("%s: %s", path, strerror(errno));
	if (flock(fd, LOCK_EX | LOCK_NB) < 0)
		die("already running on %s", ifname);
	return fd;
}

/*
 * Go to the background. The starter returns when there is an address,
 * no link, or START_WAIT is over; it never fails the boot.
 */
static void go_background(void)
{
	struct pollfd p;
	int fds[2], null;
	pid_t pid = -1;

	if (pipe2(fds, O_CLOEXEC) < 0 || (pid = fork()) < 0)
		die("fork: %s", strerror(errno));
	if (pid > 0) {
		close(fds[1]);
		p.fd = fds[0];
		p.events = POLLIN;
		poll(&p, 1, START_WAIT * 1000);
		_exit(0);
	}
	close(fds[0]);
	ready_fd = fds[1];
	setsid();
	if (chdir("/") < 0) { /* / is always there */ }
	null = open("/dev/null", O_RDWR);
	if (null >= 0) {
		dup2(null, 0);
		dup2(null, 1);
		dup2(null, 2);
		if (null > 2)
			close(null);
	}
}

#ifndef FUZZ
int main(int argc, char *argv[])
{
	struct pollfd p[5];
	struct sigaction sa;
	struct ifreq ifr;
	char path[300], pid[32];
	struct stat st;
	int c, i, fd = -1;

	while ((c = getopt(argc, argv, "fn")) != -1) {
		if (c == 'f')
			foreground = 1;
		else if (c == 'n')
			dry_run = 1;
		else
			optind = argc + 1;
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: dhcp [-f] [-n] interface\n");
		return 1;
	}
	ifname = argv[optind];
	if (geteuid() != 0)
		die("must run as root");
	ifindex = (int)if_nametoindex(ifname);
	if (!ifindex || strlen(ifname) >= IFNAMSIZ)
		die("no interface %s", ifname);

	umask(022);
	if (!dry_run)
		fd = take_pidfile();
	open_sockets();

	memset(&ifr, 0, sizeof(ifr));
	strcpy(ifr.ifr_name, ifname);
	if (ioctl(arp_fd, SIOCGIFHWADDR, &ifr) < 0 ||
	    ifr.ifr_hwaddr.sa_family != ARPHRD_ETHER)
		die("%s is not an ethernet or wifi interface", ifname);
	memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);

	/* The lower metric wins: cable before wifi. */
	snprintf(path, sizeof(path), "/sys/class/net/%s/phy80211", ifname);
	metric = stat(path, &st) == 0 ? 600 : 100;

	if (dry_run) {
		struct pollfd d;
		int64_t end = now() + START_WAIT;

		if (link_running() != 1)
			die("%s has no link", ifname);
		discover();
		d.fd = raw_fd;
		d.events = POLLIN;
		while (now() < end) {
			uint64_t t;

			if (poll(&d, 1, 500) > 0)
				on_packet();
			if (read(timer_fd, &t, sizeof(t)) == sizeof(t))
				on_timer();
		}
		die("no offer on %s", ifname);
	}

	if (link_up() != 0)
		die("cannot bring %s up", ifname);
	if (!foreground)
		go_background();
	openlog("dhcp", LOG_PID | (foreground ? LOG_PERROR : 0), LOG_DAEMON);
	snprintf(pid, sizeof(pid), "%ld\n", (long)getpid());
	if (ftruncate(fd, 0) < 0 || write(fd, pid, strlen(pid)) < 0)
		syslog(LOG_WARNING, "%s: pid file: %s", ifname, strerror(errno));

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	/* A card that was just brought up takes a few seconds to see the
	 * cable; the netlink message arrives when it does. */
	if (link_running() == 1)
		link_changed(1);
	else
		ready();

	p[0].fd = raw_fd;
	p[1].fd = arp_fd;
	p[2].fd = nl_fd;
	p[3].fd = timer_fd;
	p[4].fd = udp_fd;
	for (i = 0; i < 5; i++)
		p[i].events = POLLIN;
	while (!quit) {
		uint64_t t;
		char drop[1];

		if (poll(p, 5, -1) < 0)
			continue;
		if (p[2].revents)
			on_netlink();
		if (p[0].revents)
			on_packet();
		if (p[1].revents)
			on_arp();
		if (p[3].revents && read(timer_fd, &t, sizeof(t)) == sizeof(t))
			on_timer();
		if (p[4].revents && recv(udp_fd, drop, 1, MSG_DONTWAIT) < 0)
			continue; /* it was only an error report */
	}
	unconfigure();
	syslog(LOG_INFO, "%s: stopping", ifname);
	return 0;
}
#endif

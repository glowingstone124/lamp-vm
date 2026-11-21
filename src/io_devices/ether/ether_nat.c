/* ether_nat.c — User-mode NAT backend
 *
 * Guest network: 10.0.2.0/24
 *   Guest IP:   10.0.2.15
 *   Gateway:    10.0.2.2  (this host)
 *   DNS:        10.0.2.3  (proxied to 8.8.8.8)
 *
 * Supports: ARP, ICMP echo, UDP forwarding, TCP connect-forward.
 * Works cross-platform without root — uses regular POSIX sockets.
 */
#include "ether_backend.h"
#include "ether_trace.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <unistd.h>

#define NAT_MTU       2048
#define NAT_TCP_MAX   32
#define NAT_UDP_MAX   32
#define NAT_TCP_MSS   1460
#define NAT_RX_QUEUE_LEN 16
#define NAT_TCP_RETRY_MS 1000u

/* Ethernet header */
typedef struct __attribute__((packed)) {
    uint8_t dst[6];
    uint8_t src[6];
    uint16_t ethertype;
} eth_hdr_t;

/* ARP header */
typedef struct __attribute__((packed)) {
    uint16_t htype, ptype;
    uint8_t hlen, plen;
    uint16_t op;
    uint8_t sha[6];
    uint32_t spa;
    uint8_t tha[6];
    uint32_t tpa;
} arp_pkt_t;

/* ICMP echo */
typedef struct __attribute__((packed)) {
    uint8_t type, code;
    uint16_t csum, id, seq;
} icmp_echo_t;

enum { NAT_TCP_CLOSED, NAT_TCP_SYNSENT, NAT_TCP_CONNECTED };
#define NAT_FORWARD_MAX 8
#define NAT_UDP_PAYLOAD 1472

typedef struct {
    int fd;
    uint8_t state, inbound, syn_acked, guest_fin, host_eof, fin_sent, fin_acked, host_blocked;
    uint32_t guest_ip, remote_ip;
    uint16_t guest_port, remote_port, guest_mss, guest_window;
    uint32_t guest_seq, guest_ack, remote_seq, remote_ack, remote_isn;
    uint32_t flight_seq, flight_flags, retries;
    uint64_t flight_at, activity_at;
    uint8_t guest_mac[6], rx_buf[NAT_TCP_MSS];
    int rx_len;
} tcp_conn_t;
typedef struct {
    int fd, owned;
    uint32_t guest_ip, remote_ip, real_ip;
    uint16_t guest_port, remote_port, real_port;
    uint64_t activity_at;
    uint8_t guest_mac[6];
} udp_map_t;
typedef struct { int fd, protocol; uint16_t host_port, guest_port; } nat_forward_t;
typedef struct { uint16_t len; uint8_t data[NAT_MTU]; } nat_rx_frame_t;
typedef struct {
    uint8_t mac[6];
    nat_rx_frame_t rx_queue[NAT_RX_QUEUE_LEN];
    uint32_t rx_head, rx_tail, rx_count;
    tcp_conn_t tcp[NAT_TCP_MAX];
    udp_map_t udp[NAT_UDP_MAX];
    nat_forward_t forwards[NAT_FORWARD_MAX];
    uint32_t forward_count, sequence;
    uint32_t gw_ip, guest_ip, dns_ip, netmask, dns_real_ip;
    uint16_t dns_real_port;
    uint8_t gw_mac[6];
} nat_state_t;
static uint16_t nat_get16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t nat_get32(const uint8_t *p) { return ((uint32_t)nat_get16(p) << 16) | nat_get16(p + 2); }
static void nat_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void nat_put32(uint8_t *p, uint32_t v) { nat_put16(p, (uint16_t)(v >> 16)); nat_put16(p + 2, (uint16_t)v); }
static uint64_t nat_now_ms(void) {
    struct timespec ts; if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- checksum ---- */
static uint32_t cksum_add(const void *data, int len, uint32_t sum) {
    const uint8_t *p = (const uint8_t *) data;
    while (len > 1) {
        uint16_t w;
        memcpy(&w, p, sizeof(w));
        sum += w;
        p += 2;
        len -= 2;
    }

    if (len > 0) {
        uint16_t w = 0;
        memcpy(&w, p, 1u);
        sum += w;
    }
    return sum;
}

static uint16_t cksum_finish(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t) ~sum;
}

static uint16_t cksum(const void *data, int len, uint32_t start) {
    return cksum_finish(cksum_add(data, len, start));
}

static uint16_t ip_cksum(const uint8_t *iphdr) {
    return cksum(iphdr, (iphdr[0] & 15u) * 4u, 0);
}

typedef struct __attribute__((packed)) {
    uint32_t src;
    uint32_t dst;
    uint8_t zero;
    uint8_t proto;
    uint16_t len;
} pseudo_hdr_t;

static uint16_t transport_cksum(
    uint32_t src_ip_hbo,
    uint32_t dst_ip_hbo,
    uint8_t proto,
    const void *seg,
    int seg_len
) {
    pseudo_hdr_t pseudo_hdr;
    pseudo_hdr.src = htonl(src_ip_hbo);
    pseudo_hdr.dst = htonl(dst_ip_hbo);
    pseudo_hdr.proto = proto;
    pseudo_hdr.zero = 0;
    pseudo_hdr.len = htons((uint16_t)seg_len);

    uint32_t sum = 0;
    sum = cksum_add(&pseudo_hdr, sizeof(pseudo_hdr), sum);
    sum = cksum_add(seg, seg_len, sum);
    return cksum_finish(sum);
}

/* ---- helpers ---- */
static int nat_set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    return (fl >= 0) ? fcntl(fd, F_SETFL, fl | O_NONBLOCK) : -1;
}

static uint32_t nat_make_ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t) a << 24) | ((uint32_t) b << 16) | ((uint32_t) c << 8) | d;
}

static int nat_rx_enqueue(nat_state_t *ns, const uint8_t *frame, int len) {
    if (!ns || !frame || len <= 0 || len > NAT_MTU) return -1;
    if (ns->rx_count >= NAT_RX_QUEUE_LEN) {
        if (ether_trace_enabled()) {
            fprintf(stderr, "[NAT] RX queue full, dropping frame len=%d\n", len);
        }
        return -1;
    }
    nat_rx_frame_t *slot = &ns->rx_queue[ns->rx_tail];
    memcpy(slot->data, frame, (size_t)len);
    slot->len = (uint16_t)len;
    ns->rx_tail = (ns->rx_tail + 1u) % NAT_RX_QUEUE_LEN;
    ns->rx_count++;
    return 0;
}

static int nat_rx_dequeue(nat_state_t *ns, uint8_t *frame, uint32_t max) {
    if (!ns || !frame || ns->rx_count == 0u) return 0;
    nat_rx_frame_t *slot = &ns->rx_queue[ns->rx_head];
    uint32_t len = slot->len;
    uint32_t copied = len > max ? max : len;
    memcpy(frame, slot->data, copied);
    slot->len = 0u;
    ns->rx_head = (ns->rx_head + 1u) % NAT_RX_QUEUE_LEN;
    ns->rx_count--;
    return (int)copied;
}

/* ---- ARP handler ---- */
static int nat_handle_arp(nat_state_t *ns, const uint8_t *frame, int len,
                          uint8_t *out, int *out_len) {
    const arp_pkt_t *arp = (const arp_pkt_t *) (frame + sizeof(eth_hdr_t));
    if (len < (int) (sizeof(eth_hdr_t) + sizeof(arp_pkt_t))) return 0;
    if (ntohs(arp->op) != 1) return 0; /* only ARP request */
    uint32_t target_ip = ntohl(arp->tpa);
    if (target_ip != ns->gw_ip && target_ip != ns->dns_ip) return 0;

    /* Build reply */
    eth_hdr_t *eth_out = (eth_hdr_t *) out;
    memcpy(eth_out->dst, arp->sha, 6);
    memcpy(eth_out->src, ns->gw_mac, 6);
    eth_out->ethertype = htons(0x0806);

    arp_pkt_t *arp_out = (arp_pkt_t *) (out + sizeof(eth_hdr_t));
    arp_out->htype = htons(1);
    arp_out->ptype = htons(0x0800);
    arp_out->hlen = 6;
    arp_out->plen = 4;
    arp_out->op = htons(2);
    memcpy(arp_out->sha, ns->gw_mac, 6);
    arp_out->spa = arp->tpa;
    memcpy(arp_out->tha, arp->sha, 6);
    arp_out->tpa = arp->spa;
    *out_len = sizeof(eth_hdr_t) + sizeof(arp_pkt_t);
    return 1;
}

/* ---- ICMP handler ---- */
static int nat_handle_icmp(nat_state_t *ns, const eth_hdr_t *eth,
                           const uint8_t *iphdr, int ip_len,
                           uint8_t *out, int *out_len) {
    unsigned header = (iphdr[0] & 15u) * 4u;
    int length = ip_len - (int)header;
    const uint8_t *icmp = iphdr + header;
    if (length < 8 || icmp[0] != 8 || icmp[1] || cksum(icmp, length, 0)) return 0;
    memcpy(out, eth->src, 6); memcpy(out + 6, ns->gw_mac, 6); nat_put16(out + 12, 0x0800);
    uint8_t *ip = out + 14; memset(ip, 0, 20); ip[0] = 0x45; ip[8] = 64; ip[9] = IPPROTO_ICMP;
    nat_put16(ip + 2, (uint16_t)(length + 20)); memcpy(ip + 12, iphdr + 16, 4); memcpy(ip + 16, iphdr + 12, 4);
    uint16_t sum = ip_cksum(ip); memcpy(ip + 10, &sum, 2);
    memcpy(ip + 20, icmp, (size_t)length); ip[20] = 0; ip[22] = ip[23] = 0;
    sum = cksum(ip + 20, length, 0); memcpy(ip + 22, &sum, 2);
    *out_len = 34 + length; return 1;
}

/* ---- helpers for TCP/UDP NAT ---- */
static void nat_build_ipv4_base(uint8_t *out, const uint8_t *dst_mac, const uint8_t *src_mac,
    uint32_t src, uint32_t dst, uint8_t proto, int transport_len) {
    memcpy(out, dst_mac, 6); memcpy(out + 6, src_mac, 6); nat_put16(out + 12, 0x0800);
    uint8_t *ip = out + 14; memset(ip, 0, 20);
    ip[0] = 0x45; ip[8] = 64; ip[9] = proto;
    nat_put16(ip + 2, (uint16_t)(20 + transport_len)); nat_put32(ip + 12, src); nat_put32(ip + 16, dst);
    uint16_t sum = ip_cksum(ip); memcpy(ip + 10, &sum, 2);
}
static void nat_build_ip_eth(uint8_t *out, const uint8_t *dst_mac, const uint8_t *src_mac,
    uint32_t src, uint32_t dst, uint8_t proto, const void *transport, int length) {
    nat_build_ipv4_base(out, dst_mac, src_mac, src, dst, proto, length);
    uint8_t *p = out + 34; memcpy(p, transport, (size_t)length);
    if ((proto == IPPROTO_TCP && length >= 20) || (proto == IPPROTO_UDP && length >= 8)) {
        unsigned at = proto == IPPROTO_TCP ? 16u : 6u; p[at] = p[at + 1] = 0;
        uint16_t sum = transport_cksum(src, dst, proto, p, length);
        if (proto == IPPROTO_UDP && !sum) sum = 65535u;
        memcpy(p + at, &sum, 2);
    }
}

static tcp_conn_t *nat_tcp_find(nat_state_t *ns, uint32_t guest, uint16_t port, uint32_t remote, uint16_t rport) {
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) {
        tcp_conn_t *c = &ns->tcp[i];
        if (c->state && c->guest_ip == guest && c->guest_port == port && c->remote_ip == remote && c->remote_port == rport) return c;
    }
    return NULL;
}
static void nat_tcp_close(tcp_conn_t *c) {
    if (c->fd >= 0) close(c->fd);
    memset(c, 0, sizeof(*c)); c->fd = -1;
}
static tcp_conn_t *nat_tcp_alloc(nat_state_t *ns) {
    uint64_t now = nat_now_ms();
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) {
        tcp_conn_t *c = &ns->tcp[i];
        if (!c->state) return c;
        if ((c->fin_acked && c->guest_fin) ||
            now - c->activity_at >= ((c->guest_fin || c->host_eof) ? 60000u : 300000u)) {
            nat_tcp_close(c);
            return c;
        }
    }
    return NULL;
}
static int nat_socket_setup(int fd) {
    if (nat_set_nonblock(fd) < 0) return -1;
#ifdef SO_NOSIGPIPE
    int one = 1; (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    return 0;
}
static int nat_ready(int fd, short events) {
    struct pollfd p = {.fd = fd, .events = events};
    int rc = poll(&p, 1, 0);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    return rc > 0 && (p.revents & (events | POLLERR | POLLHUP | POLLNVAL)) ? 1 : 0;
}
static int nat_tcp_finish_connect(tcp_conn_t *c) {
    if (c->state == NAT_TCP_CONNECTED) return 1;
    int ready = nat_ready(c->fd, POLLOUT), error = 0;
    if (ready <= 0) return ready;
    socklen_t len = sizeof(error);
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0) return errno == EINTR ? 0 : -1;
    if (error == EINPROGRESS || error == EALREADY) return 0;
    if (error) { errno = error; return -1; }
    c->state = NAT_TCP_CONNECTED; return 1;
}
static int nat_tcp_send_some(tcp_conn_t *c, const uint8_t *data, int len) {
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    ssize_t n = send(c->fd, data, (size_t)len, flags);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return n > 0 ? (int)n : -1;
}
static int nat_tcp_segment(nat_state_t *ns, tcp_conn_t *c, uint32_t seq, uint8_t flags,
    const uint8_t *data, int length, uint8_t *out, int *out_len) {
    uint8_t p[NAT_MTU]; unsigned header = flags & TH_SYN ? 24u : 20u;
    memset(p, 0, header); nat_put16(p, c->remote_port); nat_put16(p + 2, c->guest_port);
    nat_put32(p + 4, seq); nat_put32(p + 8, c->guest_ack);
    p[12] = (uint8_t)((header / 4u) << 4); p[13] = flags;
    nat_put16(p + 14, c->host_blocked ? 0u : 65535u);
    if (header == 24u) { p[20] = 2; p[21] = 4; nat_put16(p + 22, NAT_TCP_MSS); }
    if (length) memcpy(p + header, data, (size_t)length);
    nat_build_ip_eth(out, c->guest_mac, ns->gw_mac, c->remote_ip, c->guest_ip, IPPROTO_TCP, p, (int)header + length);
    *out_len = 34 + (int)header + length; return 1;
}
static int nat_tcp_ack(nat_state_t *ns, tcp_conn_t *c, uint8_t *out, int *size) {
    return nat_tcp_segment(ns, c, c->remote_seq, TH_ACK, NULL, 0, out, size);
}
static int nat_tcp_flight(nat_state_t *ns, tcp_conn_t *c, uint8_t flags, uint8_t *out, int *size) {
    c->flight_seq = c->remote_seq; c->flight_flags = flags; c->flight_at = nat_now_ms(); c->retries = 0;
    c->remote_seq += (uint32_t)c->rx_len + ((flags & (TH_SYN | TH_FIN)) ? 1u : 0u);
    if (flags & TH_FIN) c->fin_sent = 1;
    return nat_tcp_segment(ns, c, c->flight_seq, flags, c->rx_buf, c->rx_len, out, size);
}
static void nat_tcp_apply_ack(tcp_conn_t *c, uint32_t ack) {
    if ((int32_t)(ack - c->remote_ack) <= 0 || (int32_t)(c->remote_seq - ack) < 0) return;
    uint32_t consumed = ack - c->flight_seq;
    if (c->flight_flags && c->rx_len && consumed) {
        if (consumed > (uint32_t)c->rx_len) consumed = (uint32_t)c->rx_len;
        c->rx_len -= (int)consumed; memmove(c->rx_buf, c->rx_buf + consumed, (size_t)c->rx_len);
        c->flight_seq += consumed;
    }
    c->remote_ack = ack; c->flight_at = nat_now_ms(); c->retries = 0;
    if (ack == c->remote_seq) {
        if (c->flight_flags & TH_SYN) c->syn_acked = 1;
        if (c->flight_flags & TH_FIN) c->fin_acked = 1;
        c->flight_flags = 0; c->rx_len = 0;
    }
}
static int nat_tcp_drive(nat_state_t *ns, tcp_conn_t *c, uint8_t *out, int *size) {
    uint64_t now = nat_now_ms();
    if (c->state == NAT_TCP_SYNSENT) {
        int connected = now - c->activity_at >= 10000u ? -1 : nat_tcp_finish_connect(c);
        if (connected < 0) {
            nat_tcp_segment(ns, c, 0, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1;
        }
        if (!connected) return 0;
    }
    if (now - c->activity_at >= ((c->guest_fin || c->host_eof) ? 60000u : 300000u)) { nat_tcp_close(c); return 0; }
    /* The guest can resume sending before it ACKs data in the other direction. */
    if (c->syn_acked && c->host_blocked && nat_ready(c->fd, POLLOUT) > 0) {
        c->host_blocked = 0;
        return nat_tcp_ack(ns, c, out, size);
    }
    if (c->flight_flags) {
        if (c->rx_len && !c->guest_window) {
            if (now - c->flight_at < NAT_TCP_RETRY_MS) return 0;
            c->flight_at = now;
            return nat_tcp_segment(ns, c, c->flight_seq, TH_ACK, c->rx_buf, 1, out, size);
        }
        unsigned shift = c->retries < 3u ? c->retries : 3u;
        if (now - c->flight_at < (NAT_TCP_RETRY_MS << shift)) return 0;
        if (c->retries >= 5u) {
            nat_tcp_segment(ns, c, c->remote_seq, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1;
        }
        c->flight_at = now; c->retries++;
        int len = c->rx_len < c->guest_window ? c->rx_len : c->guest_window;
        return nat_tcp_segment(ns, c, c->flight_seq, (uint8_t)c->flight_flags, c->rx_buf, len, out, size);
    }
    if (!c->syn_acked) return nat_tcp_flight(ns, c, c->inbound ? TH_SYN : TH_SYN | TH_ACK, out, size);
    if (c->fin_acked && c->guest_fin) { nat_tcp_close(c); return 0; }
    if (!c->host_eof && !c->guest_window && now - c->flight_at >= NAT_TCP_RETRY_MS) {
        c->flight_at = now;
        return nat_tcp_segment(ns, c, c->remote_seq - 1u, TH_ACK, c->rx_buf, 1, out, size);
    }
    if (!c->host_eof && c->guest_window) {
        unsigned amount = c->guest_window < c->guest_mss ? c->guest_window : c->guest_mss;
        if (amount > NAT_TCP_MSS) amount = NAT_TCP_MSS;
        ssize_t n = recv(c->fd, c->rx_buf, amount, 0);
        if (n > 0) { c->rx_len = (int)n; c->activity_at = now; return nat_tcp_flight(ns, c, TH_ACK | TH_PUSH, out, size); }
        if (n == 0) c->host_eof = 1;
        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            nat_tcp_segment(ns, c, c->remote_seq, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1;
        }
    }
    if (c->host_eof && !c->fin_sent) return nat_tcp_flight(ns, c, TH_ACK | TH_FIN, out, size);
    return 0;
}
static uint16_t nat_tcp_mss(const uint8_t *tcp, unsigned header) {
    unsigned result = 536;
    for (unsigned i = 20; i < header;) {
        unsigned kind = tcp[i]; if (!kind) break; if (kind == 1) { i++; continue; }
        if (i + 1 >= header || tcp[i + 1] < 2 || tcp[i + 1] > header - i) break;
        if (kind == 2 && tcp[i + 1] == 4) { result = nat_get16(tcp + i + 2); if (result < 64) result = 64; if (result > NAT_TCP_MSS) result = NAT_TCP_MSS; }
        i += tcp[i + 1];
    }
    return (uint16_t)result;
}
static int nat_handle_tcp(nat_state_t *ns, const uint8_t *frame, int len, const eth_hdr_t *eth,
    const struct ip *ip_pointer, uint8_t *out, int *size) {
    (void)frame; (void)len;
    const uint8_t *ip = (const uint8_t *)ip_pointer;
    unsigned ihl = (ip[0] & 15u) * 4u, total = nat_get16(ip + 2);
    if (total < ihl + 20u) return 0;
    const uint8_t *p = ip + ihl; unsigned header = (p[12] >> 4) * 4u;
    if (header < 20u || header > total - ihl) return 0;
    uint32_t guest = nat_get32(ip + 12), remote = nat_get32(ip + 16), seq = nat_get32(p + 4), ack = nat_get32(p + 8);
    uint16_t port = nat_get16(p), rport = nat_get16(p + 2); uint8_t flags = p[13];
    tcp_conn_t *c = nat_tcp_find(ns, guest, port, remote, rport);
    if ((flags & (TH_SYN | TH_ACK)) == TH_SYN) {
        if (c) {
            if (c->guest_seq != seq) return 0;
            if (c->state == NAT_TCP_SYNSENT) return 0;
            return nat_tcp_segment(ns, c, c->remote_isn, TH_SYN | TH_ACK, NULL, 0, out, size);
        }
        c = nat_tcp_alloc(ns); if (!c) return 0;
        memset(c, 0, sizeof(*c)); c->fd = -1; c->state = NAT_TCP_SYNSENT;
        c->guest_ip = guest; c->guest_port = port; c->remote_ip = remote; c->remote_port = rport;
        c->guest_seq = seq; c->guest_ack = seq + 1u; c->guest_mss = nat_tcp_mss(p, header);
        c->guest_window = nat_get16(p + 14); c->activity_at = nat_now_ms();
        c->remote_isn = c->remote_seq = c->remote_ack = (ns->sequence += 0x10001u);
        memcpy(c->guest_mac, eth->src, 6);
        c->fd = socket(AF_INET, SOCK_STREAM, 0);
        uint32_t connect_ip = remote == ns->gw_ip ? 0x7F000001u : remote;
        uint16_t connect_port = rport;
        if (remote == ns->dns_ip && rport == 53u) {
            connect_ip = ns->dns_real_ip;
            connect_port = ns->dns_real_port;
        }
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(connect_port),
            .sin_addr.s_addr = htonl(connect_ip)};
        int rc = c->fd < 0 || nat_socket_setup(c->fd) < 0 ? -1 : connect(c->fd, (struct sockaddr *)&address, sizeof(address));
        if (rc < 0 && (c->fd < 0 || errno != EINPROGRESS)) {
            nat_tcp_segment(ns, c, 0, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1;
        }
        if (!rc) c->state = NAT_TCP_CONNECTED;
        return nat_tcp_drive(ns, c, out, size);
    }
    if (!c) {
        if (flags & TH_RST) return 0;
        uint8_t rst[20];
        memset(rst, 0, sizeof(rst));
        nat_put16(rst, rport); nat_put16(rst + 2, port);
        rst[12] = 0x50;
        if (flags & TH_ACK) {
            rst[13] = TH_RST;
            nat_put32(rst + 4, ack);
        } else {
            unsigned payload_len = total - ihl - header;
            rst[13] = TH_RST | TH_ACK;
            nat_put32(rst + 8, seq + payload_len + ((flags & TH_SYN) ? 1u : 0u) + ((flags & TH_FIN) ? 1u : 0u));
        }
        nat_build_ip_eth(out, eth->src, ns->gw_mac, remote, guest, IPPROTO_TCP, rst, (int)sizeof(rst));
        *size = 54;
        return 1;
    }
    c->activity_at = nat_now_ms();
    if (flags & TH_RST) { if (seq == c->guest_ack || !c->syn_acked) nat_tcp_close(c); return 0; }
    if (c->state == NAT_TCP_SYNSENT) {
        int ready = nat_tcp_finish_connect(c);
        if (ready < 0) { nat_tcp_segment(ns, c, 0, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1; }
        if (!ready) return 0;
    }
    if (c->inbound && !c->syn_acked) {
        if ((flags & (TH_SYN | TH_ACK)) != (TH_SYN | TH_ACK) || ack != c->remote_seq) return 0;
        c->guest_seq = seq; c->guest_ack = seq + 1u;
        nat_tcp_apply_ack(c, ack); c->guest_mss = nat_tcp_mss(p, header); c->guest_window = nat_get16(p + 14);
        return nat_tcp_ack(ns, c, out, size);
    }
    if (!(flags & TH_ACK) || (int32_t)(ack - c->remote_seq) > 0) return 0;
    uint16_t old_window = c->guest_window;
    nat_tcp_apply_ack(c, ack); c->guest_window = nat_get16(p + 14);
    if (!old_window && c->guest_window && c->rx_len) {
        c->retries = 0;
        c->flight_at = c->activity_at - NAT_TCP_RETRY_MS;
    }
    if (!c->syn_acked) return 0;
    unsigned payload = total - ihl - header;
    if (payload) {
        if ((int32_t)(seq - c->guest_ack) > 0) return nat_tcp_ack(ns, c, out, size);
        unsigned skip = c->guest_ack - seq;
        if (skip < payload) {
            int n = nat_tcp_send_some(c, p + header + skip, (int)(payload - skip));
            if (n < 0) { nat_tcp_segment(ns, c, c->remote_seq, TH_RST | TH_ACK, NULL, 0, out, size); nat_tcp_close(c); return 1; }
            c->guest_ack += (uint32_t)n; c->host_blocked = (unsigned)n < payload - skip;
        }
    }
    if ((flags & TH_FIN) && seq + payload == c->guest_ack && !c->guest_fin) {
        c->guest_ack++; c->guest_fin = 1; (void)shutdown(c->fd, SHUT_WR);
    }
    if (payload || (flags & TH_FIN)) return nat_tcp_ack(ns, c, out, size);
    return nat_tcp_drive(ns, c, out, size);
}
static void nat_tcp_poll_all(nat_state_t *ns, uint8_t *out, int *size) {
    (void)out; (void)size;
    for (unsigned i = 0; i < NAT_TCP_MAX && ns->rx_count < NAT_RX_QUEUE_LEN; i++) {
        tcp_conn_t *c = &ns->tcp[i]; if (!c->state) continue;
        uint8_t frame[NAT_MTU]; int length = 0;
        if (nat_tcp_drive(ns, c, frame, &length)) (void)nat_rx_enqueue(ns, frame, length);
    }
}
static void nat_udp_close(udp_map_t *u) {
    if (u->fd >= 0 && u->owned) close(u->fd);
    memset(u, 0, sizeof(*u)); u->fd = -1;
}
static udp_map_t *nat_udp_find(nat_state_t *ns, uint32_t guest, uint16_t port, uint32_t remote, uint16_t rport) {
    for (unsigned i = 0; i < NAT_UDP_MAX; i++) {
        udp_map_t *u = &ns->udp[i];
        if (u->fd >= 0 && u->guest_ip == guest && u->guest_port == port && u->remote_ip == remote && u->remote_port == rport) return u;
    }
    return NULL;
}
static udp_map_t *nat_udp_alloc(nat_state_t *ns) {
    for (unsigned i = 0; i < NAT_UDP_MAX; i++) {
        udp_map_t *u = &ns->udp[i];
        if (u->fd >= 0 && nat_now_ms() - u->activity_at >= 60000u) nat_udp_close(u);
        if (u->fd < 0) return u;
    }
    return NULL;
}
static int nat_udp_frame(nat_state_t *ns, udp_map_t *u, const uint8_t *data, int length, uint8_t *out, int *size) {
    uint8_t p[NAT_MTU] = {0}; nat_put16(p, u->remote_port); nat_put16(p + 2, u->guest_port);
    nat_put16(p + 4, (uint16_t)(length + 8)); if (length) memcpy(p + 8, data, (size_t)length);
    nat_build_ip_eth(out, u->guest_mac, ns->gw_mac, u->remote_ip, u->guest_ip, IPPROTO_UDP, p, length + 8);
    *size = 42 + length;
    if (ether_trace_enabled()) fprintf(stderr, "[NAT udp] reply %u:%u -> %u:%u length=%d checksum=0x%04x\n", u->remote_ip, u->remote_port, u->guest_ip, u->guest_port, length, nat_get16(out + 40));
    return 1;
}
static int nat_handle_udp(nat_state_t *ns, const uint8_t *frame, int len, const eth_hdr_t *eth,
    const struct ip *ip_pointer, uint8_t *out, int *size) {
    (void)frame; (void)len; (void)out; (void)size;
    const uint8_t *ip = (const uint8_t *)ip_pointer;
    unsigned ihl = (ip[0] & 15u) * 4u, total = nat_get16(ip + 2);
    if (total < ihl + 8u) return 0;
    const uint8_t *p = ip + ihl; unsigned length = nat_get16(p + 4);
    if (length < 8u || length > total - ihl || length - 8u > NAT_UDP_PAYLOAD) return 0;
    uint32_t guest = nat_get32(ip + 12), remote = nat_get32(ip + 16);
    uint16_t port = nat_get16(p), rport = nat_get16(p + 2);
    udp_map_t *u = nat_udp_find(ns, guest, port, remote, rport);
    if (!u) {
        u = nat_udp_alloc(ns); if (!u) return 0;
        memset(u, 0, sizeof(*u)); u->fd = socket(AF_INET, SOCK_DGRAM, 0); u->owned = 1;
        if (u->fd < 0 || nat_set_nonblock(u->fd) < 0) { nat_udp_close(u); return 0; }
        int one = 1; (void)setsockopt(u->fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
        u->guest_ip = guest; u->guest_port = port; u->remote_ip = remote; u->remote_port = rport;
        u->real_ip = remote == ns->gw_ip ? 0x7F000001u : remote; u->real_port = rport;
        if (remote == ns->dns_ip && rport == 53u) { u->real_ip = ns->dns_real_ip; u->real_port = ns->dns_real_port; }
        memcpy(u->guest_mac, eth->src, 6);
    }
    u->activity_at = nat_now_ms();
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(u->real_ip), .sin_port = htons(u->real_port)};
    (void)sendto(u->fd, p + 8, length - 8u, 0, (struct sockaddr *)&address, sizeof(address));
    return 0;
}
static void nat_udp_poll(nat_state_t *ns) {
    for (unsigned i = 0; i < NAT_UDP_MAX && ns->rx_count < NAT_RX_QUEUE_LEN; i++) {
        udp_map_t *u = &ns->udp[i]; if (u->fd < 0 || !u->owned) continue;
        if (nat_now_ms() - u->activity_at >= 60000u) { nat_udp_close(u); continue; }
        for (unsigned budget = 0; budget < 8u && ns->rx_count < NAT_RX_QUEUE_LEN; budget++) {
            uint8_t data[NAT_MTU], frame[NAT_MTU]; struct sockaddr_in from; socklen_t length = sizeof(from);
            ssize_t n = recvfrom(u->fd, data, sizeof(data), 0, (struct sockaddr *)&from, &length);
            if (n < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) nat_udp_close(u); break; }
            if (n > NAT_UDP_PAYLOAD || from.sin_addr.s_addr != htonl(u->real_ip) || from.sin_port != htons(u->real_port)) continue;
            int size = 0; nat_udp_frame(ns, u, data, (int)n, frame, &size); (void)nat_rx_enqueue(ns, frame, size);
            u->activity_at = nat_now_ms();
        }
    }
}

static int nat_handle_frame(nat_state_t *ns, const uint8_t *frame, int len, uint8_t *out, int *size) {
    if (!frame || len < 14 || len > NAT_MTU) return 0;
    if (nat_get16(frame + 12) == 0x0806) return nat_handle_arp(ns, frame, len, out, size);
    if (nat_get16(frame + 12) != 0x0800 || len < 34) return 0;
    const uint8_t *ip = frame + 14; unsigned header = (ip[0] & 15u) * 4u, total = nat_get16(ip + 2);
    if ((ip[0] >> 4) != 4 || header < 20 || header > (unsigned)len - 14 || total < header || total > (unsigned)len - 14 ||
        (nat_get16(ip + 6) & 0x3fffu) || !ip[8] || ip_cksum(ip) || nat_get32(ip + 12) != ns->guest_ip) return 0;
    unsigned length = total - header; const uint8_t *p = ip + header;
    if (ip[9] == IPPROTO_TCP && (length < 20 || transport_cksum(nat_get32(ip + 12), nat_get32(ip + 16), IPPROTO_TCP, p, (int)length))) return 0;
    if (ip[9] == IPPROTO_UDP) {
        if (length < 8 || nat_get16(p + 4) < 8 || nat_get16(p + 4) > length) return 0;
        if (nat_get16(p + 6) && transport_cksum(nat_get32(ip + 12), nat_get32(ip + 16), IPPROTO_UDP, p, nat_get16(p + 4))) return 0;
    }
    if (ip[9] == IPPROTO_ICMP) return nat_handle_icmp(ns, (const eth_hdr_t *)frame, ip, (int)total, out, size);
    if (ip[9] == IPPROTO_TCP) return nat_handle_tcp(ns, frame, len, (const eth_hdr_t *)frame, (const struct ip *)ip, out, size);
    if (ip[9] == IPPROTO_UDP) return nat_handle_udp(ns, frame, len, (const eth_hdr_t *)frame, (const struct ip *)ip, out, size);
    return 0;
}

static void nat_detect_host_dns(nat_state_t *ns) {
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char keyword[32], addr[64];
        if (sscanf(line, " %31s %63s", keyword, addr) == 2 &&
            strcmp(keyword, "nameserver") == 0) {
            struct in_addr ip;
            if (inet_pton(AF_INET, addr, &ip) == 1 && ip.s_addr != 0u) {
                ns->dns_real_ip = ntohl(ip.s_addr);
                ns->dns_real_port = 53;
                break;
            }
        }
    }
    fclose(f);
}

/* Forwarding binds only to loopback. Format: tcp:host_port:guest_port,udp:... */
static int nat_configure(nat_state_t *ns) {
    const char *dns = getenv("LAMP_NET_DNS");
    if (dns && *dns) {
        char address[64]; if (strlen(dns) >= sizeof(address)) return -1;
        strcpy(address, dns); char *colon = strchr(address, ':');
        if (colon) { char *end; unsigned long port = strtoul(colon + 1, &end, 10); if (!port || port > 65535 || *end) return -1; *colon = 0; ns->dns_real_port = (uint16_t)port; }
        struct in_addr ip; if (inet_pton(AF_INET, address, &ip) != 1) return -1;
        ns->dns_real_ip = ntohl(ip.s_addr);
    } else {
        nat_detect_host_dns(ns);
    }
    const char *forward = getenv("LAMP_NET_FORWARD");
    if (!forward || !*forward) return 0;
    char *copy = strdup(forward); if (!copy) return -1;
    char *save = NULL; int result = 0;
    for (char *item = strtok_r(copy, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        unsigned host, guest; char protocol[4], extra;
        if (ns->forward_count >= NAT_FORWARD_MAX || sscanf(item, "%3[^:]:%u:%u%c", protocol, &host, &guest, &extra) != 3 ||
            !guest || guest > 65535 || host > 65535 || (strcmp(protocol, "tcp") && strcmp(protocol, "udp"))) { result = -1; break; }
        int type = !strcmp(protocol, "tcp") ? SOCK_STREAM : SOCK_DGRAM;
        int fd = socket(AF_INET, type, 0), one = 1;
        if (fd < 0) { result = -1; break; }
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001u), .sin_port = htons((uint16_t)host)};
        if (nat_socket_setup(fd) < 0 || bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 || (type == SOCK_STREAM && listen(fd, 8) < 0)) { close(fd); result = -1; break; }
        socklen_t size = sizeof(address); (void)getsockname(fd, (struct sockaddr *)&address, &size);
        nat_forward_t *rule = &ns->forwards[ns->forward_count++];
        rule->fd = fd; rule->protocol = type; rule->host_port = ntohs(address.sin_port); rule->guest_port = (uint16_t)guest;
    }
    free(copy); return result;
}
static void nat_forward_poll(nat_state_t *ns) {
    for (unsigned i = 0; i < ns->forward_count && ns->rx_count < NAT_RX_QUEUE_LEN; i++) {
        nat_forward_t *rule = &ns->forwards[i]; struct sockaddr_in peer; socklen_t size = sizeof(peer);
        if (rule->protocol == SOCK_STREAM) {
            tcp_conn_t *c = nat_tcp_alloc(ns); if (!c) continue;
            int fd = accept(rule->fd, (struct sockaddr *)&peer, &size); if (fd < 0) continue;
            if (nat_socket_setup(fd) < 0) { close(fd); continue; }
            memset(c, 0, sizeof(*c)); c->fd = fd; c->state = NAT_TCP_CONNECTED; c->inbound = 1;
            c->guest_ip = ns->guest_ip; c->guest_port = rule->guest_port; c->remote_ip = ns->gw_ip; c->remote_port = ntohs(peer.sin_port);
            c->guest_mss = NAT_TCP_MSS; c->guest_window = 65535; c->activity_at = nat_now_ms(); memcpy(c->guest_mac, ns->mac, 6);
            c->remote_isn = c->remote_seq = c->remote_ack = (ns->sequence += 0x10001u);
        } else {
            uint8_t data[NAT_MTU], frame[NAT_MTU];
            ssize_t n = recvfrom(rule->fd, data, sizeof(data), 0, (struct sockaddr *)&peer, &size);
            if (n < 0 || n > NAT_UDP_PAYLOAD) continue;
            uint16_t port = ntohs(peer.sin_port);
            udp_map_t *u = nat_udp_find(ns, ns->guest_ip, rule->guest_port, ns->gw_ip, port);
            if (!u) u = nat_udp_alloc(ns); if (!u) continue;
            if (u->fd < 0) {
                memset(u, 0, sizeof(*u)); u->fd = rule->fd; u->owned = 0;
                u->guest_ip = ns->guest_ip; u->guest_port = rule->guest_port; u->remote_ip = ns->gw_ip; u->remote_port = port;
                u->real_ip = ntohl(peer.sin_addr.s_addr); u->real_port = port; memcpy(u->guest_mac, ns->mac, 6);
            }
            u->activity_at = nat_now_ms(); int length = 0; nat_udp_frame(ns, u, data, (int)n, frame, &length); (void)nat_rx_enqueue(ns, frame, length);
        }
    }
}
static int nat_init(void *state, const uint8_t mac[6]) {
    nat_state_t *ns = state;
    memcpy(ns->mac, mac, 6); memcpy(ns->gw_mac, mac, 6);
    ns->gw_ip = nat_make_ip(10, 0, 2, 2); ns->guest_ip = nat_make_ip(10, 0, 2, 15);
    ns->dns_ip = nat_make_ip(10, 0, 2, 3); ns->netmask = 0xffffff00u;
    ns->dns_real_ip = nat_make_ip(8, 8, 8, 8); ns->dns_real_port = 53;
    ns->sequence = (uint32_t)nat_now_ms();
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) ns->tcp[i].fd = -1;
    for (unsigned i = 0; i < NAT_UDP_MAX; i++) ns->udp[i].fd = -1;
    for (unsigned i = 0; i < NAT_FORWARD_MAX; i++) ns->forwards[i].fd = -1;
    if (nat_configure(ns) < 0) {
        fprintf(stderr, "[NAT] invalid or unavailable LAMP_NET_DNS/LAMP_NET_FORWARD configuration\n");
        for (unsigned i = 0; i < ns->forward_count; i++) { close(ns->forwards[i].fd); ns->forwards[i].fd = -1; }
        ns->forward_count = 0; return -1;
    }
    return 0;
}
static int nat_send(void *state, const uint8_t *frame, uint32_t length) {
    uint8_t reply[NAT_MTU]; int size = 0; nat_state_t *ns = state;
    if (length <= NAT_MTU && nat_handle_frame(ns, frame, (int)length, reply, &size)) return nat_rx_enqueue(ns, reply, size);
    return 0;
}
static int nat_recv(void *state, uint8_t *frame, uint32_t max) { return nat_rx_dequeue(state, frame, max); }
static void nat_poll(void *state) {
    nat_state_t *ns = state; nat_forward_poll(ns); nat_tcp_poll_all(ns, NULL, NULL); nat_udp_poll(ns);
}
static void nat_close(void *state) {
    nat_state_t *ns = state;
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) nat_tcp_close(&ns->tcp[i]);
    for (unsigned i = 0; i < NAT_UDP_MAX; i++) nat_udp_close(&ns->udp[i]);
    for (unsigned i = 0; i < ns->forward_count; i++) if (ns->forwards[i].fd >= 0) close(ns->forwards[i].fd);
    free(ns);
}
int ether_backend_nat_create(ether_backend_t *out) {
    nat_state_t *ns = calloc(1, sizeof(*ns)); if (!ns) return -1;
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) ns->tcp[i].fd = -1;
    for (unsigned i = 0; i < NAT_UDP_MAX; i++) ns->udp[i].fd = -1;
    out->init = nat_init; out->send = nat_send; out->recv = nat_recv; out->poll = nat_poll; out->close = nat_close; out->state = ns; return 0;
}

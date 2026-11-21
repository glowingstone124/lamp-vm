/* Deterministic host-socket responses exercise real guest packet handling.
 * In particular, a pending connect must not depend on network timing. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

static int host_ready;
static int host_readable;
static int host_error;
static int send_limit;
static int send_error;
static int send_calls;
static int recv_calls;
static int close_calls;
static const unsigned char *read_payload;
static unsigned read_length;
static int read_eof;
static char forwarded[64];
static size_t forwarded_len;

static int host_poll(struct pollfd *fds, nfds_t count, int timeout) {
    (void)count; (void)timeout;
    if (host_ready < 0) { errno = EINTR; return -1; }
    fds[0].revents = host_ready ? fds[0].events : 0;
    return host_ready;
}

static int host_getsockopt(int fd, int level, int option, void *value,
                           socklen_t *len) {
    (void)fd; (void)level; (void)option; (void)len;
    *(int *)value = host_error;
    return 0;
}

static ssize_t host_send(int fd, const void *buf, size_t len, int flags) {
    (void)fd; (void)flags;
    send_calls++;
    if (send_error) {
        errno = send_error;
        return -1;
    }
    if (len > (size_t)send_limit) len = (size_t)send_limit;
    if (forwarded_len + len > sizeof(forwarded)) abort();
    memcpy(forwarded + forwarded_len, buf, len);
    forwarded_len += len;
    return (ssize_t)len;
}

static ssize_t host_recv(int fd, void *buf, size_t len, int flags) {
    (void)fd; (void)flags;
    recv_calls++;
    if (read_length) { if (len > read_length) len = read_length; memcpy(buf, read_payload, len); read_payload += len; read_length -= (unsigned)len; return (ssize_t)len; }
    if (read_eof) return 0;
    errno = EAGAIN;
    return -1;
}

static int host_close(int fd) {
    (void)fd;
    close_calls++;
    return 0;
}

#define poll host_poll
#define getsockopt host_getsockopt
#define send host_send
#define recv host_recv
#define close host_close
#include "../src/io_devices/ether/ether_nat.c"
#undef poll
#undef getsockopt
#undef send
#undef recv
#undef close

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

static void reset(nat_state_t *ns) {
    memset(ns, 0, sizeof(*ns));
    ns->tcp[0].fd = 42;
    ns->tcp[0].state = NAT_TCP_SYNSENT;
    ns->tcp[0].guest_port = 1234;
    ns->tcp[0].syn_acked = 1; ns->tcp[0].guest_mss = 1460;
    ns->tcp[0].guest_window = 65535; ns->tcp[0].activity_at = nat_now_ms();
    ns->tcp[0].remote_port = 80;
    ns->tcp[0].guest_ack = 100;
    ns->tcp[0].remote_ack = ns->tcp[0].remote_seq = 200;
    host_ready = host_readable = host_error = send_error = 0;
    send_calls = recv_calls = close_calls = 0;
    send_limit = sizeof(forwarded);
    forwarded_len = 0; read_payload = NULL; read_length = 0; read_eof = 0;
}

static int packet(nat_state_t *ns, uint32_t seq, uint32_t *ack_out) {
    _Alignas(struct ip) uint8_t data[sizeof(struct ip) + sizeof(struct tcphdr) + 6] = {0};
    uint8_t out[NAT_MTU];
    int out_len = 0;
    eth_hdr_t eth = {0};
    struct ip *ip = (struct ip *)data;
    struct tcphdr *tcp = (struct tcphdr *)(data + sizeof(*ip));
    ip->ip_hl = sizeof(*ip) / 4;
    ip->ip_len = htons(sizeof(data));
    tcp->th_sport = htons(1234);
    tcp->th_dport = htons(80);
    tcp->th_seq = htonl(seq);
    tcp->th_ack = htonl(200);
    tcp->th_flags = TH_ACK;
    tcp->th_off = sizeof(*tcp) / 4;
    memcpy(data + sizeof(*ip) + sizeof(*tcp), "ABCDEF", 6);
    int rc = nat_handle_tcp(ns, data, sizeof(data), &eth, ip, out, &out_len);
    if (rc > 0) {
        struct tcphdr ack;
        CHECK(out_len == (int)(sizeof(eth_hdr_t) + sizeof(*ip) + sizeof(ack)));
        memcpy(&ack, out + sizeof(eth_hdr_t) + sizeof(*ip), sizeof(ack));
        CHECK(ack.th_flags == TH_ACK || ack.th_flags == (TH_ACK | TH_RST));
        *ack_out = ntohl(ack.th_ack);
    }
    return rc;
}

/* Independent network-order checksum, including odd-length payloads. */
static unsigned wire_sum(const unsigned char *p, unsigned n, unsigned sum) {
    while (n > 1) { sum += ((unsigned)p[0] << 8) | p[1]; p += 2; n -= 2; }
    if (n) sum += (unsigned)p[0] << 8;
    while (sum >> 16) sum = (sum & 65535u) + (sum >> 16);
    return sum;
}
static void wire_valid(const unsigned char *p, unsigned n, unsigned protocol) {
    CHECK(n >= 42 && nat_get16(p + 16) == n - 14);
    CHECK(wire_sum(p + 14, 20, 0) == 65535u);
    unsigned sum = wire_sum(p + 26, 8, 0) + protocol + n - 34;
    CHECK(wire_sum(p + 34, n - 34, sum) == 65535u);
}
static void retained_flight(void) {
    nat_state_t ns; reset(&ns); tcp_conn_t *c = &ns.tcp[0]; c->state = NAT_TCP_CONNECTED;
    c->guest_ip = 0x0a00020f; c->remote_ip = 0x0a000202;
    read_payload = (const unsigned char *)"odd-123"; read_length = 7;
    unsigned char frame[NAT_MTU]; int size = 0;
    CHECK(nat_tcp_drive(&ns, c, frame, &size) && c->rx_len == 7 && c->remote_seq == 207);
    wire_valid(frame, (unsigned)size, IPPROTO_TCP);
    CHECK(nat_tcp_drive(&ns, c, frame, &size) == 0 && c->rx_len == 7);
    c->flight_at -= 1001; CHECK(nat_tcp_drive(&ns, c, frame, &size));
    CHECK(nat_get32(frame + 38) == 200 && !memcmp(frame + 54, "odd-123", 7));
    nat_tcp_apply_ack(c, 203); CHECK(c->rx_len == 4 && c->flight_seq == 203);
    c->flight_at -= 1001; CHECK(nat_tcp_drive(&ns, c, frame, &size));
    CHECK(size == 58 && !memcmp(frame + 54, "-123", 4));
    nat_tcp_apply_ack(c, 207); CHECK(!c->flight_flags && !c->rx_len);
    read_eof = 1; CHECK(nat_tcp_drive(&ns, c, frame, &size) && (frame[47] & TH_FIN));
    CHECK(c->fd == 42 && !c->fin_acked); c->flight_at -= 1001;
    CHECK(nat_tcp_drive(&ns, c, frame, &size) && (frame[47] & TH_FIN));
    nat_tcp_apply_ack(c, 208); CHECK(c->fin_acked && !close_calls);
    c->guest_fin = 1; CHECK(!nat_tcp_drive(&ns, c, frame, &size) && close_calls == 1);
}

static int guest_window_update(nat_state_t *ns, uint32_t ack, uint16_t window,
                               uint8_t *out, int *size) {
    const tcp_conn_t *c = &ns->tcp[0];
    uint8_t frame[54], tcp[20] = {0};
    nat_put16(tcp, c->guest_port);
    nat_put16(tcp + 2, c->remote_port);
    nat_put32(tcp + 4, c->guest_ack);
    nat_put32(tcp + 8, ack);
    tcp[12] = 0x50;
    tcp[13] = TH_ACK;
    nat_put16(tcp + 14, window);
    nat_build_ip_eth(frame, ns->gw_mac, c->guest_mac, c->guest_ip, c->remote_ip,
                     IPPROTO_TCP, tcp, sizeof(tcp));
    return nat_handle_frame(ns, frame, sizeof(frame), out, size);
}

static void full_duplex_backpressure(void) {
    nat_state_t ns;
    reset(&ns);
    tcp_conn_t *c = &ns.tcp[0];
    c->state = NAT_TCP_CONNECTED;
    ns.guest_ip = c->guest_ip = 0x0a00020fu;
    ns.gw_ip = c->remote_ip = 0x0a000202u;
    read_payload = (const uint8_t *)"abcdefg";
    read_length = 7;
    uint8_t frame[NAT_MTU];
    int size = 0;
    CHECK(nat_tcp_drive(&ns, c, frame, &size) && c->remote_seq == 207);
    CHECK(!guest_window_update(&ns, 203, 0, frame, &size));
    CHECK(c->guest_window == 0 && c->rx_len == 4);

    /* A blocked host write can reopen even with the reverse flight still outstanding. */
    c->host_blocked = 1;
    CHECK(!nat_tcp_drive(&ns, c, frame, &size) && c->host_blocked);
    host_ready = 1;
    CHECK(nat_tcp_drive(&ns, c, frame, &size));
    CHECK(size == 54 && frame[47] == TH_ACK && nat_get16(frame + 48) == 65535);
    CHECK(!c->host_blocked && c->rx_len == 4);

    for (unsigned i = 0; i < 6; i++) {
        c->flight_at -= 8000;
        CHECK(nat_tcp_drive(&ns, c, frame, &size));
        CHECK(size == 55 && frame[47] == TH_ACK && nat_get32(frame + 38) == 203);
        CHECK(frame[54] == 'd' && c->rx_len == 4 && c->retries == 0 && !close_calls);
        wire_valid(frame, (unsigned)size, IPPROTO_TCP);
    }

    CHECK(guest_window_update(&ns, 203, 2, frame, &size));
    CHECK(size == 56 && nat_get32(frame + 38) == 203 && !memcmp(frame + 54, "de", 2));
    c->flight_at -= 2000;
    CHECK(nat_tcp_drive(&ns, c, frame, &size));
    CHECK(size == 56 && nat_get32(frame + 38) == 203 && !memcmp(frame + 54, "de", 2));
    CHECK(!guest_window_update(&ns, 205, 0, frame, &size));
    CHECK(guest_window_update(&ns, 205, 4, frame, &size));
    CHECK(size == 56 && nat_get32(frame + 38) == 205 && !memcmp(frame + 54, "fg", 2));
    CHECK(!guest_window_update(&ns, 207, 4, frame, &size));
    CHECK(!c->flight_flags && !c->rx_len && !close_calls);
}

static void udp_wire_and_tuples(void) {
    nat_state_t ns; reset(&ns); udp_map_t u = {.guest_ip=0x0a00020f, .remote_ip=0x0a000202, .guest_port=49152, .remote_port=9000};
    unsigned char data[1472], frame[NAT_MTU]; for (unsigned i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(17 + i * 131u);
    const unsigned sizes[] = {0, 1, 17, 1472}; int length;
    for (unsigned i = 0; i < 4; i++) { nat_udp_frame(&ns, &u, data, (int)sizes[i], frame, &length); wire_valid(frame, (unsigned)length, IPPROTO_UDP); CHECK(nat_get16(frame + 38) == sizes[i] + 8); }
    ns.udp[0] = u; ns.udp[0].fd = 7; ns.udp[1] = u; ns.udp[1].fd = 8; ns.udp[1].remote_port++;
    CHECK(nat_udp_find(&ns, u.guest_ip, u.guest_port, u.remote_ip, u.remote_port) == &ns.udp[0]);
    CHECK(nat_udp_find(&ns, u.guest_ip, u.guest_port, u.remote_ip, u.remote_port + 1) == &ns.udp[1]);
    ns.tcp[0].guest_ip=u.guest_ip; ns.tcp[0].remote_ip=u.remote_ip; ns.tcp[1]=ns.tcp[0]; ns.tcp[1].remote_port++;
    CHECK(nat_tcp_find(&ns,u.guest_ip,1234,u.remote_ip,80)==&ns.tcp[0]);
    CHECK(nat_tcp_find(&ns,u.guest_ip,1234,u.remote_ip,81)==&ns.tcp[1]);
}

static void rst_icmp_and_reclaim(void) {
    nat_state_t ns; reset(&ns);
    ns.guest_ip = 0x0a00020fu; ns.gw_ip = 0x0a000202u;
    /* 1. Unknown flow non-SYN packet must return a valid RST instead of silent drop. */
    ns.tcp[0].state = NAT_TCP_CLOSED; ns.tcp[0].fd = -1;
    uint8_t frame[NAT_MTU], out[NAT_MTU];
    memset(frame, 0, sizeof(frame));
    nat_put16(frame + 12, 0x0800);
    uint8_t *ip = frame + 14; ip[0] = 0x45; ip[8] = 64; ip[9] = IPPROTO_TCP;
    nat_put16(ip + 2, 40); nat_put32(ip + 12, ns.guest_ip); nat_put32(ip + 16, ns.gw_ip);
    uint16_t isum = ip_cksum(ip); memcpy(ip + 10, &isum, 2);
    uint8_t *tcp = ip + 20;
    nat_put16(tcp, 55555); nat_put16(tcp + 2, 80);
    nat_put32(tcp + 4, 100); nat_put32(tcp + 8, 200);
    tcp[12] = 0x50; tcp[13] = TH_ACK;
    uint16_t tsum = transport_cksum(ns.guest_ip, ns.gw_ip, IPPROTO_TCP, tcp, 20);
    memcpy(tcp + 16, &tsum, 2);
    int out_len = 0;
    CHECK(nat_handle_frame(&ns, frame, 54, out, &out_len) == 1 && out_len == 54);
    wire_valid(out, (unsigned)out_len, IPPROTO_TCP);
    CHECK((out[47] & TH_RST) != 0 && nat_get32(out + 38) == 200);

    /* 2. Odd-length ICMP echo request produces a valid checksummed echo reply. */
    memset(frame, 0, sizeof(frame));
    memset(frame + 55, 0xEE, 16); /* poison bytes after packet end to catch OOB reads */
    nat_put16(frame + 12, 0x0800);
    ip[0] = 0x45; ip[8] = 64; ip[9] = IPPROTO_ICMP;
    nat_put16(ip + 2, 20 + 13); /* 8-byte ICMP header + 5-byte odd payload */
    nat_put32(ip + 12, ns.guest_ip); nat_put32(ip + 16, ns.gw_ip);
    isum = ip_cksum(ip); memcpy(ip + 10, &isum, 2);
    uint8_t *icmp = ip + 20;
    icmp[0] = 8; icmp[1] = 0; nat_put16(icmp + 4, 1); nat_put16(icmp + 6, 2);
    memcpy(icmp + 8, "hello", 5);
    uint16_t c = cksum(icmp, 13, 0); memcpy(icmp + 2, &c, 2);
    out_len = 0;
    CHECK(nat_handle_frame(&ns, frame, 34 + 13, out, &out_len) == 1 && out_len == 47);
    CHECK(wire_sum(out + 14, 20, 0) == 65535u);
    CHECK(wire_sum(out + 34, 13, 0) == 65535u);
    CHECK(out[34] == 0 && memcmp(out + 42, "hello", 5) == 0);

    /* 3. nat_tcp_alloc reclaims completed (fin_acked && guest_fin) slots when full. */
    reset(&ns);
    for (unsigned i = 0; i < NAT_TCP_MAX; i++) {
        ns.tcp[i].state = NAT_TCP_CONNECTED;
        ns.tcp[i].fd = 100 + (int)i;
        ns.tcp[i].activity_at = nat_now_ms();
    }
    CHECK(nat_tcp_alloc(&ns) == NULL);
    ns.tcp[7].fin_acked = 1; ns.tcp[7].guest_fin = 1;
    CHECK(nat_tcp_alloc(&ns) == &ns.tcp[7] && close_calls == 1);
}

int main(void) {
    nat_state_t ns;
    uint32_t ack = 0;
    reset(&ns);
    CHECK(packet(&ns, 100, &ack) == 0);
    CHECK(ns.tcp[0].state == NAT_TCP_SYNSENT && close_calls == 0 && send_calls == 0);
    host_ready = -1; /* EINTR is also retryable. */
    CHECK(packet(&ns, 100, &ack) == 0 && close_calls == 0);

    host_ready = 1;
    nat_tcp_poll_all(&ns, NULL, NULL);
    CHECK(ns.tcp[0].state == NAT_TCP_CONNECTED && ns.tcp[0].rx_len == 0);
    nat_tcp_poll_all(&ns, NULL, NULL);
    CHECK(recv_calls == 2); /* EAGAIN must not disable future receive polls. */

    send_error = EAGAIN;
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 100);
    CHECK(ns.tcp[0].state == NAT_TCP_CONNECTED && ns.tcp[0].guest_ack == 100);
    send_error = EINTR;
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 100 && close_calls == 0);

    send_error = 0;
    send_limit = 2;
    host_readable = 1; /* A ready socket can still return a transient error. */
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 102);
    CHECK(ns.tcp[0].rx_len == 0);
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 104);
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 106);
    CHECK(forwarded_len == 6 && memcmp(forwarded, "ABCDEF", 6) == 0);
    int calls = send_calls;
    CHECK(packet(&ns, 100, &ack) == 1 && ack == 106 && send_calls == calls);
    CHECK(packet(&ns, 110, &ack) == 1 && ack == 106 && send_calls == calls);

    send_error = ECONNRESET;
    CHECK(packet(&ns, 106, &ack) == 1);
    CHECK(close_calls == 1 && ns.tcp[0].state == NAT_TCP_CLOSED);

    reset(&ns);
    host_ready = 1;
    host_error = ECONNREFUSED;
    CHECK(packet(&ns, 100, &ack) == 1 && close_calls == 1);
    reset(&ns);
    host_ready = 1;
    host_error = ECONNREFUSED;
    nat_tcp_poll_all(&ns, NULL, NULL);
    CHECK(close_calls == 1 && ns.tcp[0].state == NAT_TCP_CLOSED);
    retained_flight(); full_duplex_backpressure(); udp_wire_and_tuples(); rst_icmp_and_reclaim();
    puts("[nat] connect, backpressure, retransmit, partial ACK, half-close, RST/ICMP/reclaim, UDP wire checksums and tuples: PASS");
    return 0;
}

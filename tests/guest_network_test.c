/* Run the actual guest protocol code against an independent packet peer.
 * No NAT, mocked socket syscall, or production checksum builder is involved. */
#include "../kernel/src/net/net.h"
#include "../kernel/include/kernel/sched.h"
#include "../kernel/include/kernel/spinlock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
volatile unsigned int g_ticks;
static net_pkt_t incoming[128], outgoing[128];
static unsigned in_head, in_count, out_head, out_count;
void spinlock_init(spinlock_t *s) { s->v = 0; }
void spinlock_lock(spinlock_t *s) { CHECK(!s->v); s->v = 1; }
void spinlock_unlock(spinlock_t *s) { CHECK(s->v); s->v = 0; }
void sched_yield(void) {}
void sched_sleep_ticks(uint32_t ticks) { g_ticks += ticks; }
int sched_spawn(const char *name, sched_task_entry_t fn, void *arg) { (void)name; (void)fn; (void)arg; return 1; }
static void inject(const uint8_t *p, uint32_t n) {
    CHECK(in_count < 128 && n <= NET_PKT_MAX);
    net_pkt_t *q = &incoming[(in_head + in_count++) % 128]; q->len = n; memcpy(q->data, p, n);
}
void ether_get_mac(uint8_t mac[6]) { const uint8_t value[6] = {2,0,0,0,0,1}; memcpy(mac, value, 6); }
int ether_recv(uint8_t *p, uint32_t n) {
    if (!in_count) return 0;
    net_pkt_t *q = &incoming[in_head]; CHECK(q->len <= n); memcpy(p, q->data, q->len);
    int result = (int)q->len; in_head = (in_head + 1u) % 128; in_count--; return result;
}
static unsigned sum(const uint8_t *p, unsigned n, unsigned value) {
    for (unsigned i = 0; i < n; i += 2) value += (unsigned)p[i] * 256u + (i + 1 < n ? p[i + 1] : 0u);
    return value;
}
static unsigned fold(unsigned value) { while (value > 65535) value = (value & 65535u) + (value >> 16); return value; }
static unsigned transport(const uint8_t *ip, const uint8_t *p, unsigned n) {
    return fold(sum(p, n, sum(ip + 12, 8, ip[9] + n)));
}
int ether_send(const uint8_t *p, uint32_t n) {
    CHECK(n <= 1514);
    if (net_get_be16(p + 12) == ETH_TYPE_ARP) {
        uint8_t reply[42]; memcpy(reply, p, sizeof(reply));
        net_put_be16(reply + 20, 2); ether_get_mac(reply);
        memset(reply + 22, 0x52, 6); net_put_be32(reply + 28, GATEWAY_IP);
        ether_get_mac(reply + 32); net_put_be32(reply + 38, GUEST_IP); inject(reply, sizeof(reply));
    } else {
        const uint8_t *ip = p + 14;
        CHECK(fold(sum(ip, 20, 0)) == 65535u);
        unsigned length = net_get_be16(ip + 2) - 20;
        CHECK(transport(ip, ip + 20, length) == 65535u);
        CHECK(out_count < 128);
        net_pkt_t *q = &outgoing[(out_head + out_count++) % 128]; q->len = n; memcpy(q->data, p, n);
    }
    return 0;
}
static void drain(void) { out_head = out_count = 0; }
static net_pkt_t pop(void) {
    CHECK(out_count); net_pkt_t p = outgoing[out_head]; out_head = (out_head + 1u) % 128; out_count--; return p;
}
static void packet_with_window(uint8_t proto, uint16_t port, uint16_t local,
                               uint32_t seq, uint32_t ack, uint8_t flags,
                               const uint8_t *payload, unsigned n, uint16_t window) {
    uint8_t frame[NET_PKT_MAX] = {0};
    frame[12] = 8; uint8_t *ip = frame + 14, *p = ip + 20;
    unsigned header = proto == IPPROTO_TCP ? 20 : 8, total = header + n;
    ip[0] = 0x45; ip[8] = 64; ip[9] = proto;
    net_put_be16(ip + 2, (uint16_t)(20 + total)); net_put_be32(ip + 12, GATEWAY_IP); net_put_be32(ip + 16, GUEST_IP);
    net_put_be16(ip + 10, (uint16_t)~fold(sum(ip, 20, 0)));
    net_put_be16(p, port); net_put_be16(p + 2, local);
    if (proto == IPPROTO_TCP) {
        net_put_be32(p + 4, seq); net_put_be32(p + 8, ack); p[12] = 0x50; p[13] = flags; net_put_be16(p + 14, window);
    } else net_put_be16(p + 4, (uint16_t)total);
    if (n) memcpy(p + header, payload, n);
    net_put_be16(p + (proto == IPPROTO_TCP ? 16 : 6), (uint16_t)~transport(ip, p, total));
    inject(frame, 14 + 20 + total);
}
static void packet(uint8_t proto, uint16_t port, uint16_t local, uint32_t seq, uint32_t ack,
                   uint8_t flags, const uint8_t *payload, unsigned n) {
    packet_with_window(proto, port, local, seq, ack, flags, payload, n, 4096);
}
static net_sock_t *client(void) {
    net_sock_t *s = 0; CHECK(net_socket(2, 1, 6, &s) == 0);
    CHECK(net_connect_flags(s, GATEWAY_IP, 8000, NET_MSG_DONTWAIT) == -115);
    net_pkt_t syn = pop(); CHECK(syn.data[47] == TCP_F_SYN);
    uint32_t seq = net_get_be32(syn.data + 38);
    packet(IPPROTO_TCP, 8000, s->tcp.local_port, 1000, seq + 1u, TCP_F_SYN | TCP_F_ACK, 0, 0);
    net_poll(); CHECK(s->tcp.state == TCP_ESTABLISHED); drain(); return s;
}
static void tcp_test(void) {
    net_sock_t *a = client(), *b = client();
    CHECK(a->tcp.local_port != b->tcp.local_port);
    const uint8_t text[] = "odd";
    CHECK(net_send_flags(a, text, 3, NET_MSG_DONTWAIT, 0, 0) == 3);
    net_pkt_t first = pop(); uint32_t seq = net_get_be32(first.data + 38);
    CHECK(first.len == 57 && !memcmp(first.data + 54, text, 3));
    g_ticks += 200; net_poll(); net_pkt_t retry = pop();
    CHECK(net_get_be32(retry.data + 38) == seq && !memcmp(retry.data + 54, text, 3));
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, 1001, seq + 1u, TCP_F_ACK, 0, 0);
    net_poll(); CHECK(a->tcp.tx_len == 2);
    g_ticks += 400; net_poll(); retry = pop();
    CHECK(net_get_be32(retry.data + 38) == seq + 1u && retry.len == 56 && !memcmp(retry.data + 54, "dd", 2));
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, 1001, seq + 3u, TCP_F_ACK, 0, 0);
    packet(IPPROTO_TCP, 8000, b->tcp.local_port, 1001, b->tcp.snd_nxt, TCP_F_ACK | TCP_F_PSH, (const uint8_t *)"second", 6);
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, 1001, a->tcp.snd_nxt, TCP_F_ACK | TCP_F_PSH, (const uint8_t *)"first", 5);
    net_poll(); CHECK(!a->tcp.tx_len && a->tcp.rx_len == 5 && b->tcp.rx_len == 6); drain();
    uint8_t data[NET_TCP_BUFFER + 8]; memset(data, 0xA5, sizeof(data));
    CHECK(net_recv_flags(a, data, 1, NET_MSG_PEEK | NET_MSG_DONTWAIT, 0, 0) == 1 && data[0] == 'f');
    CHECK(a->tcp.rx_len == 5);
    CHECK(net_recv_flags(a, data, 2, NET_MSG_DONTWAIT, 0, 0) == 2 && !memcmp(data, "fi", 2));
    CHECK(net_recv_flags(a, data, 8, NET_MSG_DONTWAIT, 0, 0) == 3 && !memcmp(data, "rst", 3));
    CHECK(net_recv_flags(a, data, 1, NET_MSG_DONTWAIT, 0, 0) == -11); drain();
    uint32_t rcv = a->tcp.rcv_nxt;
    for (unsigned i = 0; i < NET_TCP_BUFFER;) {
        unsigned n = NET_TCP_BUFFER - i; if (n > 1400) n = 1400;
        packet(IPPROTO_TCP, 8000, a->tcp.local_port, rcv + i, a->tcp.snd_nxt, TCP_F_ACK | TCP_F_PSH, data, n);
        net_poll(); drain(); i += n;
    }
    CHECK(a->tcp.rx_len == NET_TCP_BUFFER && a->tcp.rcv_nxt == rcv + NET_TCP_BUFFER);
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, a->tcp.rcv_nxt, a->tcp.snd_nxt,
           TCP_F_ACK | TCP_F_FIN, (const uint8_t *)"z", 1);
    net_poll(); CHECK(!a->tcp.eof && a->tcp.rx_len == NET_TCP_BUFFER); drain();
    CHECK(net_recv_flags(a, data, NET_TCP_BUFFER, NET_MSG_DONTWAIT, 0, 0) == NET_TCP_BUFFER); drain();
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, a->tcp.rcv_nxt, a->tcp.snd_nxt,
           TCP_F_ACK | TCP_F_FIN, (const uint8_t *)"z", 1);
    net_poll(); CHECK(a->tcp.eof && a->tcp.rx_len == 1 && a->tcp.state == TCP_CLOSE_WAIT); drain();
    CHECK(net_recv_flags(a, data, 9, NET_MSG_DONTWAIT, 0, 0) == 1 && data[0] == 'z');
    CHECK(net_recv_flags(a, data, 9, NET_MSG_DONTWAIT, 0, 0) == 0); drain();
    CHECK(net_send_flags(a, text, 3, NET_MSG_DONTWAIT, 0, 0) == 3); drain();
    CHECK(net_shutdown(a, 1) == 0 && !a->tcp.fin_sent);
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, a->tcp.rcv_nxt, a->tcp.snd_nxt, TCP_F_ACK, 0, 0);
    net_poll(); CHECK(a->tcp.fin_sent && a->tcp.state == TCP_LAST_ACK); drain();
    packet(IPPROTO_TCP, 8000, a->tcp.local_port, a->tcp.rcv_nxt, a->tcp.snd_nxt, TCP_F_ACK, 0, 0);
    net_poll(); CHECK(a->tcp.state == TCP_CLOSED); CHECK(net_close(a) == 0); CHECK(net_close(b) == 0); drain();
}
static void udp_test(void) {
    net_sock_t *a, *b; CHECK(net_socket(2, 2, 17, &a) == 0 && net_socket(2, 2, 17, &b) == 0);
    CHECK(net_bind(a, 0, 9000) == 0 && net_bind(b, 0, 9001) == 0);
    net_sock_t *conflict; CHECK(net_socket(2, 2, 0, &conflict) == 0);
    CHECK(net_bind(conflict, 0, 9000) == -98); CHECK(net_close(conflict) == 0);
    packet(IPPROTO_UDP, 123, 9001, 0, 0, 0, (const uint8_t *)"other", 5);
    packet(IPPROTO_UDP, 124, 9000, 0, 0, 0, (const uint8_t *)"abcdefg", 7);
    packet(IPPROTO_UDP, 125, 9000, 0, 0, 0, 0, 0); net_poll();
    uint8_t data[16]; uint32_t ip; uint16_t port;
    CHECK(net_recv_flags(a, data, 2, NET_MSG_PEEK | NET_MSG_DONTWAIT, &ip, &port) == 2 && port == 124 && ip == GATEWAY_IP);
    CHECK(net_recv_flags(a, data, 2, NET_MSG_TRUNC | NET_MSG_DONTWAIT, &ip, &port) == 7 && !memcmp(data, "ab", 2));
    CHECK(net_read_ready(a)); CHECK(net_recv_flags(a, data, sizeof(data), NET_MSG_DONTWAIT, &ip, &port) == 0 && port == 125);
    CHECK(!net_read_ready(a)); CHECK(net_recv_flags(b, data, sizeof(data), NET_MSG_DONTWAIT, &ip, &port) == 5 && port == 123);
    CHECK(net_send_flags(a, data, NET_UDP_MAX + 1, NET_MSG_DONTWAIT, GATEWAY_IP, 123) == -90);
    CHECK(net_send_flags(a, 0, 0, NET_MSG_DONTWAIT, GATEWAY_IP, 123) == 0); drain();
    CHECK(net_connect(b, GATEWAY_IP, 123) == 0);
    packet(IPPROTO_UDP, 124, 9001, 0, 0, 0, data, 1); net_poll(); CHECK(!net_read_ready(b));
    CHECK(net_retain(a) == 0 && net_close(a) == 0 && a->used);
    CHECK(net_close(a) == 0 && net_close(b) == 0);
}
static void passive_test(void) {
    net_sock_t *listener, *client_socket, *accepted;
    CHECK(net_socket(2, 1, 0, &listener) == 0 && net_bind(listener, 0x7F000001, 32000) == 0);
    CHECK(net_listen(listener, 4) == 0);
    CHECK(net_socket(2, 1, 0, &client_socket) == 0);
    int rc = net_connect_flags(client_socket, 0x7F000001, 32000, NET_MSG_DONTWAIT);
    CHECK(rc == -115 || rc == 0);
    for (unsigned i = 0; i < 8; i++) net_poll();
    CHECK(net_read_ready(listener));
    uint32_t ip; uint16_t port;
    CHECK(net_accept(listener, &accepted, &ip, &port, NET_MSG_DONTWAIT) == 0 && ip == 0x7F000001 && port == client_socket->tcp.local_port);
    CHECK(net_send_flags(client_socket, (const uint8_t *)"hello", 5, NET_MSG_DONTWAIT, 0, 0) == 5);
    for (unsigned i = 0; i < 4; i++) net_poll();
    uint8_t data[8]; CHECK(net_recv_flags(accepted, data, sizeof(data), NET_MSG_DONTWAIT, 0, 0) == 5 && !memcmp(data, "hello", 5));
    CHECK(net_close(listener) == 0 && net_shutdown(client_socket, 1) == 0);
    for (unsigned i = 0; i < 8; i++) net_poll();
    CHECK(net_recv_flags(accepted, data, sizeof(data), NET_MSG_DONTWAIT, 0, 0) == 0);
    CHECK(net_close(accepted) == 0 && net_close(client_socket) == 0);
}
static void first_nonblocking_datagram(void) {
    net_init(); drain(); net_sock_t *u;
    CHECK(net_socket(2, 2, 0, &u) == 0);
    uint8_t data[] = {1, 2, 3};
    CHECK(net_send_flags(u, data, sizeof(data), NET_MSG_DONTWAIT, GATEWAY_IP, 53) == 3);
    memset(data, 0, sizeof(data)); net_poll();
    net_pkt_t frame = pop(); CHECK(frame.len == 45 && !memcmp(frame.data + 42, "\1\2\3", 3));
    CHECK(net_close(u) == 0); net_init(); drain();
}

static void zero_window_and_time_wait_test(void) {
    net_init(); drain();
    /* 1. Zero-window recovery immediately re-emits unacked flight on window reopen. */
    net_sock_t *s = client();
    const uint8_t payload[] = "backpressure";
    CHECK(net_send_flags(s, payload, 12, NET_MSG_DONTWAIT, 0, 0) == 12);
    net_pkt_t first = pop(); uint32_t seq = net_get_be32(first.data + 38);
    uint16_t port = s->tcp.local_port;
    uint32_t peer_seq = s->tcp.rcv_nxt;
    packet_with_window(IPPROTO_TCP, 8000, port, peer_seq, seq + 4u, TCP_F_ACK, 0, 0, 0);
    net_poll();
    CHECK(s->tcp.peer_window == 0 && s->tcp.flight_len == 8 && out_count == 0);

    /* Keep probing beyond the normal retransmission timeout. */
    for (unsigned i = 0; i < 6; i++) {
        g_ticks += 1600;
        net_poll();
        CHECK(out_count == 1 && s->tcp.state == TCP_ESTABLISHED && s->tcp.retries == 0);
        net_pkt_t probe = pop();
        CHECK(net_get_be32(probe.data + 38) == seq + 4u && probe.len == 55);
        CHECK(probe.data[54] == 'p' && s->tcp.flight_len == 8);
    }

    /* A narrow reopening also limits retransmissions if the first send is lost. */
    packet_with_window(IPPROTO_TCP, 8000, port, peer_seq, seq + 4u, TCP_F_ACK, 0, 0, 2);
    net_poll();
    net_pkt_t small = pop();
    CHECK(net_get_be32(small.data + 38) == seq + 4u && small.len == 56);
    CHECK(!memcmp(small.data + 54, "pr", 2) && s->tcp.flight_len == 8);
    g_ticks += 400;
    net_poll();
    small = pop();
    CHECK(small.len == 56 && !memcmp(small.data + 54, "pr", 2));

    /* After a second zero window, resume the remaining payload immediately. */
    packet_with_window(IPPROTO_TCP, 8000, port, peer_seq, seq + 4u, TCP_F_ACK, 0, 0, 0);
    net_poll();
    packet(IPPROTO_TCP, 8000, port, peer_seq, seq + 4u, TCP_F_ACK, 0, 0);
    net_poll();
    CHECK(out_count == 1);
    net_pkt_t re = pop();
    CHECK(net_get_be32(re.data + 38) == seq + 4u && re.len == 62 && !memcmp(re.data + 54, "pressure", 8));
    /* RST sets net_error_ready */
    packet(IPPROTO_TCP, 8000, s->tcp.local_port, s->tcp.rcv_nxt, seq + 12u, TCP_F_RST | TCP_F_ACK, 0, 0);
    net_poll();
    CHECK(net_error_ready(s) == 1);
    CHECK(net_close(s) == 0); drain();

    /* 2. TIME_WAIT slot recycling prevents ENOBUFS under rapid sequential connections. */
    for (unsigned i = 0; i < NET_MAX_SOCKETS + 8u; i++) {
        net_sock_t *c = client();
        uint16_t lport = c->tcp.local_port;
        uint32_t rcv = c->tcp.rcv_nxt;
        CHECK(net_close(c) == 0);
        net_pkt_t fin = pop(); uint32_t fin_seq = net_get_be32(fin.data + 38);
        packet(IPPROTO_TCP, 8000, lport, rcv, fin_seq + 1u, TCP_F_ACK | TCP_F_FIN, 0, 0);
        net_poll(); drain();
    }
}

int main(void) {
    first_nonblocking_datagram();
    net_init(); tcp_test(); udp_test(); passive_test(); zero_window_and_time_wait_test();
    g_ticks += 10000; net_poll(); drain();
    for (unsigned i = 0; i < 100; i++) { net_sock_t *s; CHECK(net_socket(2, 2, 0, &s) == 0); CHECK(net_close(s) == 0); }
    puts("PASS: guest TCP/UDP checksums, demultiplexing, retransmit/partial ACK, flow control, zero-window, TIME_WAIT recycle, FIN, passive open, datagrams and lifecycle");
    return 0;
}

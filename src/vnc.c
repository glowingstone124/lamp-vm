//
// Created by Max Wang on 2026/4/25.
//

#include "vnc.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "arpa/inet.h"
#include "errno.h"
#include "io.h"
#include "runtime_log.h"
#include "netinet/in.h"
#include "signal.h"
#include "stdint.h"
#include "stdio.h"
#include <fcntl.h>
#include <poll.h>
#include "sys/socket.h"

enum {
    VNC_IO_TIMEOUT_MS = 5000,
    VNC_KEY_COUNT = 256,
    VNC_INPUT_RETRY_MS = 4,
    VNC_INPUT_RETRY_COUNT = 25,
    VNC_RELEASE_RETRY_MS = 20,
};

typedef struct {
    uint8_t bits_per_pixel;
    uint8_t depth;
    uint8_t big_endian;
    uint8_t true_color;
    uint16_t red_max;
    uint16_t green_max;
    uint16_t blue_max;
    uint8_t red_shift;
    uint8_t green_shift;
    uint8_t blue_shift;
} VncPixelFormat;

static const VncPixelFormat default_pixel_format = {
    .bits_per_pixel = 32,
    .depth = 24,
    .big_endian = 0,
    .true_color = 1,
    .red_max = 255,
    .green_max = 255,
    .blue_max = 255,
    .red_shift = 16,
    .green_shift = 8,
    .blue_shift = 0,
};

/* Closing the writer wakes the worker from accept, reads, writes and
 * guest input backpressure before the VM is destroyed. */
static int vnc_wait_ready(VM *vm, int fd, short events, int timeout_ms) {
    struct pollfd ready[2] = {
        { .fd = fd, .events = events },
        { .fd = vm->vnc_stop[0], .events = POLLIN },
    };
    int rc = poll(ready, 2, timeout_ms);
    if (rc == 0) {
        errno = ETIMEDOUT;
        return -1;
    }
    if (rc > 0 && ready[1].revents != 0) {
        errno = ECANCELED;
        return -1;
    }
    return rc > 0 ? 0 : -1;
}

static int read_exact(VM *vm, int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        if (vnc_wait_ready(vm, fd, POLLIN, VNC_IO_TIMEOUT_MS) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        ssize_t n = recv(fd, p, len, 0);
        if (n == 0) return 0;
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            perror("recv");
            return -1;
        }
        p += n;
        len -= (size_t) n;
    }
    return 1;
}

static int write_exact(VM *vm, int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        if (vnc_wait_ready(vm, fd, POLLOUT, VNC_IO_TIMEOUT_MS) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (errno == EPIPE || errno == ECONNRESET) return -1;
            perror("send");
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static void write_pixel_format(uint8_t *dst, const VncPixelFormat *format) {
    memset(dst, 0, 16);
    dst[0] = format->bits_per_pixel;
    dst[1] = format->depth;
    dst[2] = format->big_endian;
    dst[3] = format->true_color;

    uint16_t red_max = htons(format->red_max);
    uint16_t green_max = htons(format->green_max);
    uint16_t blue_max = htons(format->blue_max);
    memcpy(dst + 4, &red_max, 2);
    memcpy(dst + 6, &green_max, 2);
    memcpy(dst + 8, &blue_max, 2);

    dst[10] = format->red_shift;
    dst[11] = format->green_shift;
    dst[12] = format->blue_shift;
}

static void read_pixel_format(VncPixelFormat *format, const uint8_t *src) {
    format->bits_per_pixel = src[0];
    format->depth = src[1];
    format->big_endian = src[2];
    format->true_color = src[3];

    memcpy(&format->red_max, src + 4, 2);
    memcpy(&format->green_max, src + 6, 2);
    memcpy(&format->blue_max, src + 8, 2);
    format->red_max = ntohs(format->red_max);
    format->green_max = ntohs(format->green_max);
    format->blue_max = ntohs(format->blue_max);

    format->red_shift = src[10];
    format->green_shift = src[11];
    format->blue_shift = src[12];
}

static int pixel_format_bytes_per_pixel(const VncPixelFormat *format) {
    switch (format->bits_per_pixel) {
        case 8:
            return 1;
        case 16:
            return 2;
        case 32:
            return 4;
        default:
            return 0;
    }
}

static uint32_t scale_color(uint8_t value, uint16_t max) {
    return ((uint32_t)value * max + 127) / 255;
}

static void encode_pixel(uint8_t *out, uint32_t rgb, const VncPixelFormat *format) {
    uint8_t r = (uint8_t)((rgb >> 16) & 0xFF);
    uint8_t g = (uint8_t)((rgb >> 8) & 0xFF);
    uint8_t b = (uint8_t)(rgb & 0xFF);
    uint32_t pixel =
        (scale_color(r, format->red_max) << format->red_shift) |
        (scale_color(g, format->green_max) << format->green_shift) |
        (scale_color(b, format->blue_max) << format->blue_shift);

    int bytes_per_pixel = pixel_format_bytes_per_pixel(format);
    for (int i = 0; i < bytes_per_pixel; i++) {
        int shift = format->big_endian ? (bytes_per_pixel - 1 - i) * 8 : i * 8;
        out[i] = (uint8_t)((pixel >> shift) & 0xFF);
    }
}

static int vnc_format_is_native(const VncPixelFormat *format) {
    return format->bits_per_pixel == 32 &&
           format->depth == 24 &&
           format->big_endian == 0 &&
           format->true_color == 1 &&
           format->red_max == 255 &&
           format->green_max == 255 &&
           format->blue_max == 255 &&
           format->red_shift == 16 &&
           format->green_shift == 8 &&
           format->blue_shift == 0;
}

static int send_server_init(VM *vm, int client_fd) {
    uint8_t msg[24];
    memset(msg, 0, sizeof(msg));
    uint16_t w = htons(FB_WIDTH);
    uint16_t h = htons(FB_HEIGHT);
    memcpy(msg, &w, 2);
    memcpy(msg+2, &h, 2);
    write_pixel_format(msg + 4, &default_pixel_format);

    const char *name = "LampVM VNC Server";

    uint32_t name_len = htonl((uint32_t)strlen(name));
    memcpy(msg+20, &name_len, 4);

    if (write_exact(vm, client_fd, msg, sizeof(msg)) < 0) return -1;
    if (write_exact(vm, client_fd, name, strlen(name)) < 0) return -1;

    return 0;
}

static int send_framebuffer_update(
    VM *vm,
    int client_fd,
    uint16_t x,
    uint16_t y,
    uint16_t w,
    uint16_t h,
    const VncPixelFormat *format
) {
    if (vm == NULL || vm->fb == NULL) return -1;
    if (x >= FB_WIDTH || y >= FB_HEIGHT) return 0;
    if (x + w > FB_WIDTH) w = FB_WIDTH - x;
    if (y + h > FB_HEIGHT) h = FB_HEIGHT - y;
    int bytes_per_pixel = pixel_format_bytes_per_pixel(format);
    if (!format->true_color || bytes_per_pixel == 0) {
        fprintf(stderr,
                "unsupported VNC pixel format: bpp=%u true_color=%u\n",
                format->bits_per_pixel,
                format->true_color);
        return -1;
    }

    uint8_t header[4];
    header[0] = 0;
    header[1] = 0;
    uint16_t rect_cnt = htons(1);
    memcpy(header+2, &rect_cnt, 2);
    if (write_exact(vm, client_fd, header, sizeof(header)) < 0) return -1;
    uint8_t rect[12];
    uint16_t nx = htons(x);
    uint16_t ny = htons(y);
    uint16_t nw = htons(w);
    uint16_t nh = htons(h);
    uint32_t encoding_raw = htonl(0);
    memcpy(rect, &nx, 2);
    memcpy(rect + 2, &ny, 2);
    memcpy(rect + 4, &nw, 2);
    memcpy(rect + 6, &nh, 2);
    memcpy(rect + 8, &encoding_raw, 4);

    if (write_exact(vm, client_fd, rect, sizeof(rect)) < 0) return -1;

    size_t row_bytes = (size_t) w * (size_t) bytes_per_pixel;
    uint8_t *row_buffer = malloc(row_bytes);
    if (row_buffer == NULL) {
        perror("Unable to allocate VNC row buffer");
        return -1;
    }

    int native_format = vnc_format_is_native(format);
    for (uint16_t row = 0; row < h; row++) {
        const size_t fb_row = (size_t)y + row;
        uint32_t *line = &vm->fb[fb_row * FB_WIDTH + x];
        vm_fb_row_lock(vm, fb_row);
        if (native_format) {
            memcpy(row_buffer, line, row_bytes);
        } else {
            for (uint16_t col = 0; col < w; col++) {
                encode_pixel(row_buffer + (size_t) col * (size_t) bytes_per_pixel, line[col], format);
            }
        }
        vm_fb_row_unlock(vm, fb_row);
        if (write_exact(vm, client_fd, row_buffer, row_bytes) < 0) {
            free(row_buffer);
            return -1;
        }
    }

    free(row_buffer);
    return 0;
}

/* The high bit of this internal key identifier encodes the Set 1 E0
 * prefix, not a break. Shifted X11 keysyms identify the same physical
 * US-layout key; modifier events are forwarded separately. */
static uint8_t vnc_keysym_to_set1(uint32_t keysym) {
    static const uint8_t ascii[128] = {
        ['1'] = 0x02, ['!'] = 0x02, ['2'] = 0x03, ['@'] = 0x03,
        ['3'] = 0x04, ['#'] = 0x04, ['4'] = 0x05, ['$'] = 0x05,
        ['5'] = 0x06, ['%'] = 0x06, ['6'] = 0x07, ['^'] = 0x07,
        ['7'] = 0x08, ['&'] = 0x08, ['8'] = 0x09, ['*'] = 0x09,
        ['9'] = 0x0a, ['('] = 0x0a, ['0'] = 0x0b, [')'] = 0x0b,
        ['-'] = 0x0c, ['_'] = 0x0c, ['='] = 0x0d, ['+'] = 0x0d,
        ['q'] = 0x10, ['w'] = 0x11, ['e'] = 0x12, ['r'] = 0x13,
        ['t'] = 0x14, ['y'] = 0x15, ['u'] = 0x16, ['i'] = 0x17,
        ['o'] = 0x18, ['p'] = 0x19, ['['] = 0x1a, ['{'] = 0x1a,
        [']'] = 0x1b, ['}'] = 0x1b, ['a'] = 0x1e, ['s'] = 0x1f,
        ['d'] = 0x20, ['f'] = 0x21, ['g'] = 0x22, ['h'] = 0x23,
        ['j'] = 0x24, ['k'] = 0x25, ['l'] = 0x26, [';'] = 0x27,
        [':'] = 0x27, ['\''] = 0x28, ['"'] = 0x28, ['`'] = 0x29,
        ['~'] = 0x29, ['\\'] = 0x2b, ['|'] = 0x2b, ['z'] = 0x2c,
        ['x'] = 0x2d, ['c'] = 0x2e, ['v'] = 0x2f, ['b'] = 0x30,
        ['n'] = 0x31, ['m'] = 0x32, [','] = 0x33, ['<'] = 0x33,
        ['.'] = 0x34, ['>'] = 0x34, ['/'] = 0x35, ['?'] = 0x35,
        [' '] = 0x39,
    };
    if (keysym >= 'A' && keysym <= 'Z') keysym += 'a' - 'A';
    if (keysym < sizeof(ascii)) return ascii[keysym];
    if (keysym >= 0xffbeu && keysym <= 0xffc7u) {
        return (uint8_t)(0x3bu + keysym - 0xffbeu); /* F1–F10 */
    }
    switch (keysym) {
        case 0xff08: return 0x0e; /* Backspace */
        case 0xff09:              /* Tab */
        case 0xfe20: return 0x0f; /* ISO_Left_Tab */
        case 0xff0d: return 0x1c; /* Return */
        case 0xff14: return 0x46; /* Scroll Lock */
        case 0xff1b: return 0x01; /* Escape */
        case 0xff50: return 0xc7; /* Home */
        case 0xff51: return 0xcb; /* Left */
        case 0xff52: return 0xc8; /* Up */
        case 0xff53: return 0xcd; /* Right */
        case 0xff54: return 0xd0; /* Down */
        case 0xff55: return 0xc9; /* Page Up */
        case 0xff56: return 0xd1; /* Page Down */
        case 0xff57: return 0xcf; /* End */
        case 0xff63: return 0xd2; /* Insert */
        case 0xff67: return 0xdd; /* Menu */
        case 0xff7f: return 0x45; /* Num Lock */
        case 0xff8d: return 0x9c; /* Keypad Enter */
        case 0xff95: case 0xffb7: return 0x47; /* Keypad Home / 7 */
        case 0xff96: case 0xffb4: return 0x4b; /* Keypad Left / 4 */
        case 0xff97: case 0xffb8: return 0x48; /* Keypad Up / 8 */
        case 0xff98: case 0xffb6: return 0x4d; /* Keypad Right / 6 */
        case 0xff99: case 0xffb2: return 0x50; /* Keypad Down / 2 */
        case 0xff9a: case 0xffb9: return 0x49; /* Keypad Page Up / 9 */
        case 0xff9b: case 0xffb3: return 0x51; /* Keypad Page Down / 3 */
        case 0xff9c: case 0xffb1: return 0x4f; /* Keypad End / 1 */
        case 0xff9d: case 0xffb5: return 0x4c; /* Keypad Begin / 5 */
        case 0xff9e: case 0xffb0: return 0x52; /* Keypad Insert / 0 */
        case 0xff9f: case 0xffae: return 0x53; /* Keypad Delete / decimal */
        case 0xffaa: return 0x37; /* Keypad multiply */
        case 0xffab: return 0x4e; /* Keypad plus */
        case 0xffad: return 0x4a; /* Keypad minus */
        case 0xffaf: return 0xb5; /* Keypad divide */
        case 0xffc8: return 0x57; /* F11 */
        case 0xffc9: return 0x58; /* F12 */
        case 0xffe1: return 0x2a; /* Left Shift */
        case 0xffe2: return 0x36; /* Right Shift */
        case 0xffe3: return 0x1d; /* Left Control */
        case 0xffe4: return 0x9d; /* Right Control */
        case 0xffe5: return 0x3a; /* Caps Lock */
        case 0xffe7: case 0xffeb: return 0xdb; /* Left Meta / Super */
        case 0xffe8: case 0xffec: return 0xdc; /* Right Meta / Super */
        case 0xffe9: return 0x38; /* Left Alt */
        case 0xffea: case 0xfe03: return 0xb8; /* Right Alt / AltGr */
        case 0xffff: return 0xd3; /* Delete */
        default: return 0;
    }
}

static size_t vnc_set1_bytes(uint8_t key, bool down, uint8_t sequence[2]) {
    size_t count = 0;
    if (key & 0x80u) sequence[count++] = 0xe0u;
    sequence[count++] = (key & 0x7fu) | (down ? 0u : 0x80u);
    return count;
}

static int vnc_queue_input(VM *vm, const uint8_t *bytes, size_t count, bool serial) {
    for (int attempt = 0; attempt < VNC_INPUT_RETRY_COUNT; attempt++) {
        const int queued = serial ? vm_serial_rx_enqueue(vm, bytes[0]) :
            vm_ps2_kbd_enqueue_sequence_if_ready(vm, bytes, count);
        if (queued) return 0;
        if (vnc_wait_ready(vm, -1, 0, VNC_INPUT_RETRY_MS) == -1 && errno != ETIMEDOUT &&
            errno != EINTR) return -1;
    }
    VM_RUNTIME_LOG("VNC keyboard event timed out; disconnecting client\n");
    return -1;
}

/* Legacy guests use a byte stream, so releases affect local modifiers
 * only. In this mode no PS/2 events are sent. */
static int vnc_serial_key(VM *vm, uint32_t keysym, bool down, unsigned *control) {
    if (keysym == 0xffe3u || keysym == 0xffe4u) {
        const unsigned bit = 1u << (keysym - 0xffe3u);
        *control = down ? *control | bit : *control & ~bit;
        return 0;
    }
    if (!down) return 0;

    uint8_t byte;
    if (keysym >= 0x20u && keysym <= 0x7eu) {
        byte = (uint8_t)keysym;
        if (*control && ((byte >= 'A' && byte <= 'Z') ||
                         (byte >= 'a' && byte <= 'z'))) {
            byte &= 0x1fu;
        }
    } else {
        switch (keysym) {
            case 0xff08: byte = 0x7fu; break; /* Backspace */
            case 0xff09: byte = '\t'; break; /* Tab */
            case 0xff0d:                      /* Return */
            case 0xff8d: byte = '\n'; break; /* Keypad Enter */
            case 0xff1b: byte = 0x1bu; break; /* Escape */
            default: return 0;
        }
    }
    return vnc_queue_input(vm, &byte, 1, true);
}

static bool vnc_release_keys(VM *vm, bool *pressed) {
    uint8_t sequence[2 * VNC_KEY_COUNT];
    size_t count = 0;
    for (unsigned key = 1; key < VNC_KEY_COUNT; key++) {
        if (pressed[key]) count += vnc_set1_bytes((uint8_t)key, false, sequence + count);
    }
    if (count == 0) return true;
    /* All mapped keys fit in one controller enqueue. Keep any releases
     * that cannot be queued yet, and retry before accepting new input. */
    if (!vm_ps2_kbd_enqueue_sequence_if_ready(vm, sequence, count)) return false;
    memset(pressed, 0, VNC_KEY_COUNT * sizeof(*pressed));
    return true;
}

static int handle_client(VM *vm, int client_fd, bool serial_keyboard,
                         bool *pressed, bool *pending_release) {
    VncPixelFormat client_pixel_format = default_pixel_format;

    const char *version = "RFB 003.008\n"; //RFB
    if (write_exact(vm, client_fd, version, 12) < 0) return -1;

    char client_version[12];
    int r = read_exact(vm, client_fd, client_version, 12);
    if (r <= 0) return -1;

    uint8_t security_types[2] = {1, 1}; //TODO: security
    if (write_exact(vm, client_fd, security_types, 2) < 0) return -1;
    uint8_t selected_security;
    r = read_exact(vm, client_fd, &selected_security, 1);
    if (r <= 0) return -1;

    if (selected_security != 1) {
        fprintf(stderr, "client selected unsupported security type: %u\n", selected_security);
        return -1;
    }

    uint32_t security_result = htonl(0);
    if (write_exact(vm, client_fd, &security_result, sizeof(security_result)) < 0) return -1;

    uint8_t shared_flag;
    r = read_exact(vm, client_fd, &shared_flag, 1);
    if (r <= 0) return -1;

    if (send_server_init(vm, client_fd) < 0) return -1;

    unsigned serial_control = 0;
    while (1) {
        if (!vnc_release_keys(vm, pending_release) &&
            vnc_wait_ready(vm, client_fd, POLLIN, VNC_RELEASE_RETRY_MS) < 0) {
            if (errno == EINTR || errno == ETIMEDOUT) continue;
            return -1;
        }
        uint8_t type;
        r = read_exact(vm, client_fd, &type, 1);
        if (r <= 0) return r;
        switch (type) {
            case 0: {
                //SetPixelFormat
                uint8_t payload[19];
                r = read_exact(vm, client_fd, payload, 19);
                if (r <= 0) return -1;
                read_pixel_format(&client_pixel_format, payload + 3);
                break;
            }

            case 2: {
                //SetEncodings
                uint8_t head[3];
                r = read_exact(vm, client_fd, head, sizeof(head));
                if (r <= 0) return -1;

                uint16_t n;
                memcpy(&n, head + 1, sizeof(n));
                n = ntohs(n);
                for (uint16_t i = 0; i < n; i++) {
                    uint8_t enc[4];
                    r = read_exact(vm, client_fd, enc, 4);
                    if (r <= 0) return -1;
                }
                //TODO: use client-side's encoding, now using RAW.
                break;
            }
            case 3: {
                //FramebufferUpdateRequest
                uint8_t payload[9];
                r = read_exact(vm, client_fd, payload, sizeof(payload));
                if (r <= 0) return -1;
                uint16_t x, y, w, h;
                memcpy(&x, payload + 1, 2);
                memcpy(&y, payload + 3, 2);
                memcpy(&w, payload + 5, 2);
                memcpy(&h, payload + 7, 2);

                x = ntohs(x);
                y = ntohs(y);
                w = ntohs(w);
                h = ntohs(h);

                if (send_framebuffer_update(vm, client_fd, x, y, w, h, &client_pixel_format) < 0) return -1;
                break;
            }
            case 4: {
                /* RFB KeyEvent: down flag, two padding bytes, X11 keysym. */
                uint8_t payload[7];
                r = read_exact(vm, client_fd, payload, sizeof(payload));
                if (r <= 0) return -1;
                uint32_t keysym;
                memcpy(&keysym, payload + 3, sizeof(keysym));
                keysym = ntohl(keysym);
                const bool down = payload[0] != 0u;
                if (serial_keyboard) {
                    if (vnc_serial_key(vm, keysym, down, &serial_control) < 0) return -1;
                    break;
                }
                const uint8_t key = vnc_keysym_to_set1(keysym);
                if (!key || (!down && !pressed[key])) break;
                if (!vnc_release_keys(vm, pending_release) ||
                    !vm_ps2_input_ready(vm)) break;
                uint8_t sequence[2];
                const size_t count = vnc_set1_bytes(key, down, sequence);
                if (vnc_queue_input(vm, sequence, count, false) < 0) return -1;
                pressed[key] = down;
                break;
            }
            case 5: {
                //PointerEvent
                uint8_t payload[5];
                r = read_exact(vm, client_fd, payload, sizeof(payload));
                if (r <= 0) return -1;
                //TODO: handle mouse input
                break;
            }
            case 6: {
                //ClientCutText
                uint8_t head[7];
                r = read_exact(vm, client_fd, head, sizeof(head));
                if (r <= 0) return -1;
                uint32_t len;
                memcpy(&len, head+3, 4);
                len = ntohl(len);

                char buffer[1024];
                while (len > 0) {
                    size_t chunk = len > sizeof(buffer) ? sizeof(buffer) : len;
                    r = read_exact(vm, client_fd, buffer, chunk);
                    if (r <= 0) return -1;
                    len -= (uint32_t) chunk;
                }
                break;
            }

            default: {
                fprintf(stderr, "Unknown client type: %u\n", type);
                return -1;
            }
        }
    }
}

void vnc_exit(VM *vm) {
    if (!vm->vnc_started) return;
    close(vm->vnc_stop[1]);
    pthread_join(vm->vnc_server_thread, NULL);
    close(vm->vnc_stop[0]);
    vm->vnc_started = false;
}

static void *vnc_main(void *arg) {
    VM* vm = arg;
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        fprintf(stderr, "vnc_main: disabled because socket creation failed\n");
        return NULL;
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt");
        close(server_fd);
        fprintf(stderr, "vnc_main: disabled because setsockopt failed\n");
        return NULL;
    }

    const char *configured_port = getenv("LAMP_VM_VNC_PORT");
    uint16_t port = VNC_PORT;
    if (configured_port && *configured_port) {
        char *end;
        errno = 0;
        const long value = strtol(configured_port, &end, 10);
        if (errno || *end || value < 0 || value > UINT16_MAX) {
            fprintf(stderr, "Invalid LAMP_VM_VNC_PORT (expected 0–65535)\n");
            close(server_fd);
            return NULL;
        }
        port = (uint16_t)value;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        fprintf(stderr, "vnc_main: disabled because bind failed\n");
        return NULL;
    }

    if (fcntl(server_fd, F_SETFL, O_NONBLOCK) < 0) {
        perror("VNC listener nonblocking");
        close(server_fd);
        return NULL;
    }
    if (listen(server_fd, 8) < 0) {
        perror("listen");
        close(server_fd);
        fprintf(stderr, "vnc_main: disabled because listen failed\n");
        return NULL;
    }

    socklen_t addr_size = sizeof(addr);
    if (getsockname(server_fd, (struct sockaddr *)&addr, &addr_size) < 0) {
        perror("VNC getsockname");
        close(server_fd);
        return NULL;
    }
    const char *keyboard_mode = getenv("LAMP_VNC_KEYBOARD");
    const bool serial_keyboard = keyboard_mode && strcmp(keyboard_mode, "serial") == 0;
    if (keyboard_mode && *keyboard_mode && !serial_keyboard &&
        strcmp(keyboard_mode, "ps2") != 0) {
        fprintf(stderr, "Unknown LAMP_VNC_KEYBOARD value; defaulting to ps2\n");
    }
    VM_RUNTIME_LOG("VNC server listening on 127.0.0.1:%u\n", (unsigned)ntohs(addr.sin_port));
    VM_RUNTIME_LOG("VNC keyboard: %s\n", serial_keyboard ? "serial" : "ps2");
    bool pending_release[VNC_KEY_COUNT] = {0};
    while (1) {
        const int timeout = vnc_release_keys(vm, pending_release) ? -1 : VNC_RELEASE_RETRY_MS;
        if (vnc_wait_ready(vm, server_fd, POLLIN, timeout) < 0) {
            if (errno == EINTR || errno == ETIMEDOUT) continue;
            break;
        }
        int client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) perror("accept");
            continue;
        }
        if (fcntl(client_fd, F_SETFL, O_NONBLOCK) < 0) {
            perror("VNC client nonblocking");
            close(client_fd);
            continue;
        }

        bool pressed[VNC_KEY_COUNT] = {0};
        VM_RUNTIME_LOG("VNC client connected\n");
        handle_client(vm, client_fd, serial_keyboard, pressed, pending_release);
        close(client_fd);
        for (unsigned key = 1; key < VNC_KEY_COUNT; key++) {
            pending_release[key] |= pressed[key];
        }
        VM_RUNTIME_LOG("VNC client disconnected\n");
    }
    close(server_fd);
    return NULL;
}

void vnc_run(VM* vm) {
    signal(SIGPIPE, SIG_IGN);
    if (pipe(vm->vnc_stop) < 0) {
        perror("VNC stop pipe");
        return;
    }
    if (pthread_create(&vm->vnc_server_thread, NULL, vnc_main, vm) != 0) {
        close(vm->vnc_stop[0]);
        close(vm->vnc_stop[1]);
        fprintf(stderr, "Failed to create VNC worker\n");
        return;
    }
    vm->vnc_started = true;
}

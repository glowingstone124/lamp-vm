#include "async_backend.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define LAMP_HAVE_IOCP 1
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#define LAMP_HAVE_IOCP 0
#endif

#if LAMP_HAVE_IOCP

typedef struct iocp_req {
    OVERLAPPED ov;
    HANDLE handle;
    SOCKET sock;
    void *buf;
    const void *cbuf;
    DWORD len;
    uint64_t off;
    int kind;
    int is_watch;
    lamp_aio_cb cb;
    void *ctx;
} iocp_req_t;

enum {
    IREAD = 0,
    IWRITE = 1,
    ISEND = 2,
    IRECV = 3,
    IPWRITE = 4,
    IWATCH_READ = 5,
    IWATCH_WRITE = 6,
};

typedef struct iocp_impl {
    lamp_async_t *owner;
    HANDLE port;
    pthread_t *loops;
    int loop_count;
    LPFN_WSARECV wsarecv;
    LPFN_WSASEND wsasend;
} iocp_impl_t;

static void *iocp_loop_main(void *arg) {
    iocp_impl_t *impl = arg;
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED ov = NULL;
        BOOL ok = GetQueuedCompletionStatus(impl->port, &bytes, &key, &ov,
                                            100);
        if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire)) {
            break;
        }
        if (!ov) {
            continue;
        }
        iocp_req_t *req = (iocp_req_t *)ov;
        lamp_aio_cb cb = req->cb;
        void *ctx = req->ctx;
        int status = 0;
        ssize_t result = (ssize_t)bytes;
        if (!ok) {
            DWORD err = GetLastError();
            status = -(int)err;
            result = -1;
        }
        if (req->is_watch) {
            result = req->kind == IWATCH_WRITE ? 2 : 1;
        }
        free(req->buf ? NULL : NULL);
        free(req);
        lamp_async_complete(impl->owner, cb, status, result, ctx);
    }
    return NULL;
}

static int iocp_watch_via_thread(lamp_async_t *a, SOCKET s, int is_write,
                                 lamp_aio_cb cb, void *ctx);

static int iocp_submit_file(lamp_async_t *a, HANDLE h, SOCKET s, void *buf,
                            const void *cbuf, DWORD len, uint64_t off,
                            int kind, int is_watch, lamp_aio_cb cb,
                            void *ctx) {
    iocp_impl_t *impl = a->impl;
    iocp_req_t *req = calloc(1, sizeof(*req));
    if (!req) {
        return -1;
    }
    req->handle = h;
    req->sock = s;
    req->len = len;
    req->off = off;
    req->kind = kind;
    req->is_watch = is_watch;
    req->cb = cb;
    req->ctx = ctx;
    memset(&req->ov, 0, sizeof(req->ov));
    if (kind == IREAD || kind == IPWRITE) {
        req->buf = buf;
        req->cbuf = cbuf;
        req->ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
        req->ov.OffsetHigh = (DWORD)((off >> 32) & 0xFFFFFFFFull);
        DWORD done = 0;
        BOOL ok;
        if (kind == IREAD) {
            ok = ReadFile(h, buf, len, NULL, &req->ov);
        } else {
            ok = WriteFile(h, cbuf, len, NULL, &req->ov);
        }
        if (!ok && GetLastError() != ERROR_IO_PENDING) {
            free(req);
            return -1;
        }
        (void)done;
        return 0;
    }
    if (kind == IWRITE) {
        req->cbuf = cbuf;
        DWORD done = 0;
        if (!WriteFile(h, cbuf, len, NULL, &req->ov) &&
            GetLastError() != ERROR_IO_PENDING) {
            free(req);
            return -1;
        }
        (void)done;
        return 0;
    }
    if (kind == ISEND || kind == IRECV) {
        WSABUF wsa;
        DWORD flags = 0;
        DWORD done = 0;
        if (kind == ISEND) {
            wsa.buf = (CHAR *)cbuf;
            wsa.len = len;
            int rc = impl->wsasend ? impl->wsasend(s, &wsa, 1, &done, 0,
                                                  &req->ov, NULL)
                                   : WSAGetLastError();
            if (rc != 0) {
                int err = WSAGetLastError();
                if (err != WSA_IO_PENDING) {
                    free(req);
                    return -1;
                }
            }
        } else {
            wsa.buf = (CHAR *)buf;
            wsa.len = len;
            int rc = impl->wsarecv ? impl->wsarecv(s, &wsa, 1, &done, &flags,
                                                  &req->ov, NULL)
                                   : WSAGetLastError();
            if (rc != 0) {
                int err = WSAGetLastError();
                if (err != WSA_IO_PENDING) {
                    free(req);
                    return -1;
                }
            }
        }
        return 0;
    }
    if (kind == IWATCH_READ || kind == IWATCH_WRITE) {
        free(req);
        return iocp_watch_via_thread(a, s, kind == IWATCH_WRITE, cb, ctx);
    }
    free(req);
    return -1;
}

typedef struct iocp_watch_arg {
    lamp_async_t *owner;
    SOCKET sock;
    int is_write;
    lamp_aio_cb cb;
    void *ctx;
} iocp_watch_arg_t;

static void *iocp_watch_thread(void *arg) {
    iocp_watch_arg_t *w = arg;
    fd_set set;
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    for (;;) {
        FD_ZERO(&set);
        FD_SET(w->sock, &set);
        int rc;
        if (w->is_write) {
            rc = select(0, NULL, &set, NULL, &tv);
        } else {
            rc = select(0, &set, NULL, NULL, &tv);
        }
        if (atomic_load_explicit(&w->owner->stop, memory_order_acquire)) {
            lamp_async_complete(w->owner, w->cb, -125, -1, w->ctx);
            free(w);
            return NULL;
        }
        if (rc > 0) {
            lamp_async_complete(w->owner, w->cb, 0,
                                w->is_write ? 2 : 1, w->ctx);
            free(w);
            return NULL;
        }
        if (rc < 0) {
            lamp_async_complete(w->owner, w->cb, -1, -1, w->ctx);
            free(w);
            return NULL;
        }
    }
}

static int iocp_watch_via_thread(lamp_async_t *a, SOCKET s, int is_write,
                                 lamp_aio_cb cb, void *ctx) {
    iocp_watch_arg_t *w = malloc(sizeof(*w));
    pthread_t th;
    if (!w) {
        return -1;
    }
    w->owner = a;
    w->sock = s;
    w->is_write = is_write;
    w->cb = cb;
    w->ctx = ctx;
    if (pthread_create(&th, NULL, iocp_watch_thread, w) != 0) {
        free(w);
        return -1;
    }
    pthread_detach(th);
    return 0;
}

static int iocp_op_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                         uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || !buf || !cb || len == 0 || len > 0xFFFFFFFFu) {
        return -1;
    }
    return iocp_submit_file(a, (HANDLE)(intptr_t)fd, INVALID_SOCKET, buf,
                            NULL, (DWORD)len, offset, IREAD, 0, cb, ctx);
}

static int iocp_op_pwrite(lamp_async_t *a, int fd, const void *buf, size_t len,
                          uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || !buf || !cb || len == 0 || len > 0xFFFFFFFFu) {
        return -1;
    }
    return iocp_submit_file(a, (HANDLE)(intptr_t)fd, INVALID_SOCKET, NULL,
                            buf, (DWORD)len, offset, IPWRITE, 0, cb, ctx);
}

static int iocp_op_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                         lamp_aio_cb cb, void *ctx) {
    if (!a || !buf || !cb || len == 0 || len > 0xFFFFFFFFu) {
        return -1;
    }
    return iocp_submit_file(a, (HANDLE)(intptr_t)fd, INVALID_SOCKET, NULL,
                            buf, (DWORD)len, 0, IWRITE, 0, cb, ctx);
}

static int iocp_op_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                        lamp_aio_cb cb, void *ctx) {
    if (!a || !buf || !cb || len == 0 || len > 0xFFFFFFFFu) {
        return -1;
    }
    return iocp_submit_file(a, NULL, (SOCKET)(uintptr_t)fd, NULL, buf,
                            (DWORD)len, 0, ISEND, 0, cb, ctx);
}

static int iocp_op_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                        lamp_aio_cb cb, void *ctx) {
    if (!a || !buf || !cb || len == 0 || len > 0xFFFFFFFFu) {
        return -1;
    }
    return iocp_submit_file(a, NULL, (SOCKET)(uintptr_t)fd, buf, NULL,
                            (DWORD)len, 0, IRECV, 0, cb, ctx);
}

static int iocp_op_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb,
                              void *ctx) {
    if (!a || !cb) {
        return -1;
    }
    return iocp_watch_via_thread(a, (SOCKET)(uintptr_t)fd, 0, cb, ctx);
}

static int iocp_op_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb,
                               void *ctx) {
    if (!a || !cb) {
        return -1;
    }
    return iocp_watch_via_thread(a, (SOCKET)(uintptr_t)fd, 1, cb, ctx);
}

static int iocp_op_unwatch(lamp_async_t *a, int fd) {
    (void)a;
    (void)fd;
    return 0;
}

static void iocp_op_destroy(lamp_async_t *a) {
    if (!a) {
        return;
    }
    iocp_impl_t *impl = a->impl;
    if (impl) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        for (int i = 0; i < impl->loop_count; i++) {
            PostQueuedCompletionStatus(impl->port, 0, 0, NULL);
        }
        for (int i = 0; i < impl->loop_count; i++) {
            pthread_join(impl->loops[i], NULL);
        }
        CloseHandle(impl->port);
        free(impl->loops);
        free(impl);
    }
    lamp_async_base_teardown(a);
    free(a);
}

lamp_async_t *lamp_async_iocp_create(void) {
    lamp_async_t *a = malloc(sizeof(*a));
    iocp_impl_t *impl;
    if (!a) {
        return NULL;
    }
    if (lamp_async_base_init(a, LAMP_ASYNC_IOCP) != 0) {
        free(a);
        return NULL;
    }
    impl = calloc(1, sizeof(*impl));
    if (!impl) {
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    impl->owner = a;
    impl->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (!impl->port) {
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s != INVALID_SOCKET) {
                GUID recv_guid = WSAID_WSARECV;
                GUID send_guid = WSAID_WSASEND;
                DWORD bytes = 0;
                (void)WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER,
                               &recv_guid, sizeof(recv_guid),
                               &impl->wsarecv, sizeof(impl->wsarecv), &bytes,
                               NULL, NULL);
                (void)WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER,
                               &send_guid, sizeof(send_guid), &impl->wsasend,
                               sizeof(impl->wsasend), &bytes, NULL, NULL);
                closesocket(s);
            }
        }
    }
    impl->loop_count = 2;
    impl->loops = malloc(sizeof(pthread_t) * (size_t)impl->loop_count);
    if (!impl->loops) {
        CloseHandle(impl->port);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    a->impl = impl;
    a->op_pread = iocp_op_pread;
    a->op_pwrite = iocp_op_pwrite;
    a->op_write = iocp_op_write;
    a->op_send = iocp_op_send;
    a->op_recv = iocp_op_recv;
    a->op_watch_read = iocp_op_watch_read;
    a->op_watch_write = iocp_op_watch_write;
    a->op_unwatch = iocp_op_unwatch;
    a->op_destroy = iocp_op_destroy;
    for (int i = 0; i < impl->loop_count; i++) {
        if (pthread_create(&impl->loops[i], NULL, iocp_loop_main, impl) != 0) {
            atomic_store_explicit(&a->stop, true, memory_order_release);
            for (int j = 0; j < i; j++) {
                PostQueuedCompletionStatus(impl->port, 0, 0, NULL);
            }
            for (int j = 0; j < i; j++) {
                pthread_join(impl->loops[j], NULL);
            }
            CloseHandle(impl->port);
            free(impl->loops);
            free(impl);
            lamp_async_base_teardown(a);
            free(a);
            return NULL;
        }
    }
    return a;
}

#else

lamp_async_t *lamp_async_iocp_create(void) {
    return NULL;
}

#endif

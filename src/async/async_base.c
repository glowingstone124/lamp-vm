#include "async_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

int lamp_async_base_init(lamp_async_t *a, lamp_async_kind_t kind) {
    if (!a) {
        return -1;
    }
    memset(a, 0, sizeof(*a));
    a->kind = kind;
    atomic_init(&a->stop, false);
    if (pthread_mutex_init(&a->done_mutex, NULL) != 0) {
        return -1;
    }
    if (pthread_cond_init(&a->done_cond, NULL) != 0) {
        pthread_mutex_destroy(&a->done_mutex);
        return -1;
    }
    a->done_count = 0u;
    return 0;
}

void lamp_async_base_teardown(lamp_async_t *a) {
    if (!a) {
        return;
    }
    pthread_cond_destroy(&a->done_cond);
    pthread_mutex_destroy(&a->done_mutex);
}

void lamp_async_complete(lamp_async_t *a, lamp_aio_cb cb, int status,
                         ssize_t result, void *ctx) {
    if (a) {
        pthread_mutex_lock(&a->done_mutex);
        a->done_count++;
        pthread_cond_broadcast(&a->done_cond);
        pthread_mutex_unlock(&a->done_mutex);
    }
    if (cb) {
        cb(status, result, ctx);
    }
}

int lamp_async_set_nonblock(int fd) {
    if (fd < 0) {
        return -1;
    }
#if defined(_WIN32)
    return 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    if ((flags & O_NONBLOCK) != 0) {
        return 0;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif
}

lamp_async_t *lamp_async_create(void) {
    lamp_async_t *a = NULL;
#if defined(_WIN32)
    a = lamp_async_iocp_create();
    if (a) {
        return a;
    }
#elif defined(__linux__)
    a = lamp_async_uring_create();
    if (a) {
        return a;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
    a = lamp_async_kqueue_create();
    if (a) {
        return a;
    }
#endif
    return lamp_async_poll_create();
}

void lamp_async_destroy(lamp_async_t *a) {
    if (!a) {
        return;
    }
    if (a->op_destroy) {
        a->op_destroy(a);
        return;
    }
    free(a);
}

lamp_async_kind_t lamp_async_kind(const lamp_async_t *a) {
    if (!a) {
        return LAMP_ASYNC_POLL;
    }
    return a->kind;
}

const char *lamp_async_backend_name(const lamp_async_t *a) {
    lamp_async_kind_t kind = lamp_async_kind(a);
    switch (kind) {
    case LAMP_ASYNC_URING:
        return "io_uring";
    case LAMP_ASYNC_KQUEUE:
        return "kqueue";
    case LAMP_ASYNC_IOCP:
        return "iocp";
    case LAMP_ASYNC_POLL:
    default:
        return "poll";
    }
}

int lamp_async_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                     uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_pread) {
        return -1;
    }
    return a->op_pread(a, fd, buf, len, offset, cb, ctx);
}

int lamp_async_pwrite(lamp_async_t *a, int fd, const void *buf, size_t len,
                      uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_pwrite) {
        return -1;
    }
    return a->op_pwrite(a, fd, buf, len, offset, cb, ctx);
}

int lamp_async_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                     lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_write) {
        return -1;
    }
    return a->op_write(a, fd, buf, len, cb, ctx);
}

int lamp_async_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                    lamp_aio_cb cb, void *ctx) {
    if (!a) {
        return -1;
    }
    if (a->op_send) {
        return a->op_send(a, fd, buf, len, cb, ctx);
    }
    if (a->op_write) {
        return a->op_write(a, fd, buf, len, cb, ctx);
    }
    return -1;
}

int lamp_async_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                    lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_recv) {
        return -1;
    }
    return a->op_recv(a, fd, buf, len, cb, ctx);
}

int lamp_async_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_watch_read) {
        return -1;
    }
    return a->op_watch_read(a, fd, cb, ctx);
}

int lamp_async_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx) {
    if (!a || !a->op_watch_write) {
        return -1;
    }
    return a->op_watch_write(a, fd, cb, ctx);
}

int lamp_async_unwatch(lamp_async_t *a, int fd) {
    if (!a || !a->op_unwatch) {
        return -1;
    }
    return a->op_unwatch(a, fd);
}

int lamp_async_pump(lamp_async_t *a, int timeout_ms) {
    uint64_t before;
    struct timespec deadline;
    int rc = 0;
    if (!a) {
        return -1;
    }
#if defined(_WIN32)
    if (timeout_ms < 0) {
        Sleep(INFINITE);
        return 0;
    }
    Sleep((DWORD)(timeout_ms > 0 ? timeout_ms : 0));
    return 1;
#else
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        return -1;
    }
    if (timeout_ms >= 0) {
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&a->done_mutex);
    before = a->done_count;
    while (a->done_count == before && rc == 0) {
        if (timeout_ms < 0) {
            rc = pthread_cond_wait(&a->done_cond, &a->done_mutex);
        } else {
            rc = pthread_cond_timedwait(&a->done_cond, &a->done_mutex,
                                        &deadline);
        }
    }
    pthread_mutex_unlock(&a->done_mutex);
    if (rc == ETIMEDOUT) {
        return 1;
    }
    return rc == 0 ? 0 : -1;
#endif
}

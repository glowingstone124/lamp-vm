#ifndef LAMP_ASYNC_BACKEND_H
#define LAMP_ASYNC_BACKEND_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>

#include "async_io.h"

struct lamp_async {
    lamp_async_kind_t kind;
    atomic_bool stop;
    pthread_mutex_t done_mutex;
    pthread_cond_t done_cond;
    uint64_t done_count;
    void *impl;
    int (*op_pread)(lamp_async_t *a, int fd, void *buf, size_t len,
                    uint64_t offset, lamp_aio_cb cb, void *ctx);
    int (*op_pwrite)(lamp_async_t *a, int fd, const void *buf, size_t len,
                     uint64_t offset, lamp_aio_cb cb, void *ctx);
    int (*op_write)(lamp_async_t *a, int fd, const void *buf, size_t len,
                    lamp_aio_cb cb, void *ctx);
    int (*op_send)(lamp_async_t *a, int fd, const void *buf, size_t len,
                   lamp_aio_cb cb, void *ctx);
    int (*op_recv)(lamp_async_t *a, int fd, void *buf, size_t len,
                   lamp_aio_cb cb, void *ctx);
    int (*op_watch_read)(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx);
    int (*op_watch_write)(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx);
    int (*op_unwatch)(lamp_async_t *a, int fd);
    void (*op_destroy)(lamp_async_t *a);
};

lamp_async_t *lamp_async_poll_create(void);
lamp_async_t *lamp_async_kqueue_create(void);
lamp_async_t *lamp_async_uring_create(void);
lamp_async_t *lamp_async_iocp_create(void);

void lamp_async_complete(lamp_async_t *a, lamp_aio_cb cb, int status,
                         ssize_t result, void *ctx);
int lamp_async_base_init(lamp_async_t *a, lamp_async_kind_t kind);
void lamp_async_base_teardown(lamp_async_t *a);
int lamp_async_set_nonblock(int fd);

#endif

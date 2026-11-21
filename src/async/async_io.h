#ifndef LAMP_ASYNC_IO_H
#define LAMP_ASYNC_IO_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct lamp_async lamp_async_t;

typedef void (*lamp_aio_cb)(int status, ssize_t result, void *ctx);

typedef enum {
    LAMP_ASYNC_URING = 0,
    LAMP_ASYNC_KQUEUE = 1,
    LAMP_ASYNC_IOCP = 2,
    LAMP_ASYNC_POLL = 3,
} lamp_async_kind_t;

lamp_async_t *lamp_async_create(void);
void lamp_async_destroy(lamp_async_t *a);
lamp_async_kind_t lamp_async_kind(const lamp_async_t *a);
const char *lamp_async_backend_name(const lamp_async_t *a);

/* I/O submission returns 0 on acceptance; the buffer/context must remain
 * valid until its callback runs on a backend thread. A nonzero return leaves
 * ownership with the caller and does not invoke the callback. */
int lamp_async_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                     uint64_t offset, lamp_aio_cb cb, void *ctx);
int lamp_async_pwrite(lamp_async_t *a, int fd, const void *buf, size_t len,
                      uint64_t offset, lamp_aio_cb cb, void *ctx);
int lamp_async_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                     lamp_aio_cb cb, void *ctx);
int lamp_async_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                    lamp_aio_cb cb, void *ctx);
int lamp_async_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                    lamp_aio_cb cb, void *ctx);
int lamp_async_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx);
int lamp_async_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb, void *ctx);
int lamp_async_unwatch(lamp_async_t *a, int fd);
int lamp_async_pump(lamp_async_t *a, int timeout_ms);

#endif

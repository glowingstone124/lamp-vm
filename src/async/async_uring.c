#include "async_backend.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#define LAMP_HAVE_URING 1
#include <fcntl.h>
#include <linux/io_uring.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#else
#define LAMP_HAVE_URING 0
#endif

#if LAMP_HAVE_URING

#ifndef SYS_io_uring_setup
#if defined(__x86_64__)
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#elif defined(__aarch64__)
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#elif defined(__riscv) && __riscv_xlen == 64
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#endif
#endif

typedef struct uring_req {
    uint64_t tag;
    int fd;
    void *buf;
    const void *cbuf;
    size_t len;
    uint64_t off;
    int kind;
    int is_watch;
    int cancel_requested;
    int cancel_submitted;
    lamp_aio_cb cb;
    void *ctx;
    struct uring_req *next;
    struct uring_req *free_next;
} uring_req_t;

enum {
    UREAD = 0,
    UWRITE = 1,
    USEND = 2,
    URECV = 3,
    UPWRITE = 4,
    UWATCH_READ = 5,
    UWATCH_WRITE = 6,
};

typedef struct uring_impl {
    lamp_async_t *owner;
    int ring_fd;
    unsigned entries;
    void *sq_ptr;
    size_t sq_size;
    void *cq_ptr;
    size_t cq_size;
    void *sqes;
    size_t sqes_size;
    struct io_uring_params params;
    pthread_t loop;
    pthread_mutex_t mutex;
    uint64_t next_tag;
    uring_req_t **pending;
    size_t pending_cap;
    size_t pending_count;
    int cancel_pending;
    uring_req_t *free_list;
    int valid;
} uring_impl_t;

/* Cancellation CQEs have no caller-owned buffer or callback. */
#define URING_CANCEL_TAG UINT64_MAX

static long uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                        unsigned flags) {
    return syscall(SYS_io_uring_enter, fd, to_submit, min_complete, flags,
                   NULL, 0);
}

static unsigned *uring_sqe_head(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->sq_ptr + impl->params.sq_off.head);
}

static unsigned *uring_sqe_tail(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->sq_ptr + impl->params.sq_off.tail);
}

static unsigned *uring_sqe_mask(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->sq_ptr + impl->params.sq_off.ring_mask);
}

static unsigned *uring_sqe_array(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->sq_ptr +
                        impl->params.sq_off.array);
}

static unsigned *uring_cqe_head(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->cq_ptr + impl->params.cq_off.head);
}

static unsigned *uring_cqe_tail(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->cq_ptr + impl->params.cq_off.tail);
}

static unsigned *uring_cqe_mask(uring_impl_t *impl) {
    return (unsigned *)((uint8_t *)impl->cq_ptr + impl->params.cq_off.ring_mask);
}

static struct io_uring_cqe *uring_cqes(uring_impl_t *impl) {
    return (struct io_uring_cqe *)((uint8_t *)impl->cq_ptr +
                                   impl->params.cq_off.cqes);
}

static void uring_req_release(uring_impl_t *impl, uring_req_t *req) {
    pthread_mutex_lock(&impl->mutex);
    req->free_next = impl->free_list;
    impl->free_list = req;
    pthread_mutex_unlock(&impl->mutex);
}

static uring_req_t *uring_req_acquire(uring_impl_t *impl) {
    uring_req_t *req = NULL;
    pthread_mutex_lock(&impl->mutex);
    if (impl->free_list) {
        req = impl->free_list;
        impl->free_list = req->free_next;
    }
    pthread_mutex_unlock(&impl->mutex);
    if (!req) {
        req = malloc(sizeof(*req));
    }
    return req;
}

static int uring_grow_pending(uring_impl_t *impl, uint64_t tag) {
    if (tag < impl->pending_cap) {
        return 0;
    }
    size_t want = impl->pending_cap ? impl->pending_cap * 2 : 256;
    while (tag >= want) {
        want *= 2;
    }
    uring_req_t **next =
        realloc(impl->pending, want * sizeof(*impl->pending));
    if (!next) {
        return -1;
    }
    memset(next + impl->pending_cap, 0,
           (want - impl->pending_cap) * sizeof(*next));
    impl->pending = next;
    impl->pending_cap = want;
    return 0;
}

static void uring_fill_sqe(struct io_uring_sqe *sqe, uring_req_t *req) {
    memset(sqe, 0, sizeof(*sqe));
    sqe->user_data = req->tag;
    sqe->fd = req->fd;
    switch (req->kind) {
    case UREAD:
        sqe->opcode = IORING_OP_READ;
        sqe->addr = (unsigned long)req->buf;
        sqe->len = (unsigned)req->len;
        sqe->off = req->off;
        return;
    case UPWRITE:
        sqe->opcode = IORING_OP_WRITE;
        sqe->addr = (unsigned long)req->cbuf;
        sqe->len = (unsigned)req->len;
        sqe->off = req->off;
        return;
    case UWRITE:
        sqe->opcode = IORING_OP_WRITE;
        sqe->addr = (unsigned long)req->cbuf;
        sqe->len = (unsigned)req->len;
        sqe->off = 0;
        return;
    case USEND:
        sqe->opcode = IORING_OP_SEND;
        sqe->addr = (unsigned long)req->cbuf;
        sqe->len = (unsigned)req->len;
        sqe->fd = req->fd;
        sqe->msg_flags = 0;
        return;
    case URECV:
        sqe->opcode = IORING_OP_RECV;
        sqe->addr = (unsigned long)req->buf;
        sqe->len = (unsigned)req->len;
        sqe->fd = req->fd;
        sqe->msg_flags = 0;
        return;
    case UWATCH_READ:
        sqe->opcode = IORING_OP_POLL_ADD;
        sqe->fd = req->fd;
        sqe->poll_events = 0x001u;
        return;
    case UWATCH_WRITE:
        sqe->opcode = IORING_OP_POLL_ADD;
        sqe->fd = req->fd;
        sqe->poll_events = 0x004u;
        return;
    default:
        sqe->opcode = IORING_OP_NOP;
        return;
    }
}

/* The ring does not use SQPOLL. Serialize publication and enter so a failed
 * submission can retract its SQE before the caller releases its buffer. */
static int uring_submit_sqe_locked(uring_impl_t *impl,
                                   const struct io_uring_sqe *sqe) {
    unsigned *tail = uring_sqe_tail(impl);
    unsigned *head = uring_sqe_head(impl);
    unsigned cur_tail = __atomic_load_n(tail, __ATOMIC_RELAXED);
    unsigned cur_head = __atomic_load_n(head, __ATOMIC_ACQUIRE);
    if (cur_tail != cur_head) {
        errno = EAGAIN;
        return -1;
    }
    unsigned idx = cur_tail & *uring_sqe_mask(impl);
    ((struct io_uring_sqe *)impl->sqes)[idx] = *sqe;
    uring_sqe_array(impl)[idx] = idx;
    __atomic_store_n(tail, cur_tail + 1u, __ATOMIC_RELEASE);
    for (;;) {
        long rc = uring_enter(impl->ring_fd, 1, 0, 0);
        if (__atomic_load_n(head, __ATOMIC_ACQUIRE) == cur_tail + 1u) {
            return 0;
        }
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        __atomic_store_n(tail, cur_tail, __ATOMIC_RELEASE);
        if (rc >= 0) {
            errno = EAGAIN;
        }
        return -1;
    }
}

static void uring_cancel_pending_locked(uring_impl_t *impl, int stopping) {
    impl->cancel_pending = 0;
    for (size_t i = 0; i < impl->pending_cap; i++) {
        uring_req_t *req = impl->pending[i];
        if (!req || req->cancel_submitted ||
            (!stopping && !req->cancel_requested)) {
            continue;
        }
        struct io_uring_sqe sqe = {0};
        sqe.opcode = req->is_watch ? IORING_OP_POLL_REMOVE
                                 : IORING_OP_ASYNC_CANCEL;
        sqe.fd = -1;
        sqe.addr = req->tag;
        sqe.user_data = URING_CANCEL_TAG;
        if (uring_submit_sqe_locked(impl, &sqe) == 0) {
            req->cancel_submitted = 1;
        } else {
            /* CQ backpressure can reject a cancellation. Drain and retry. */
            impl->cancel_pending = 1;
            break;
        }
    }
}

static void *uring_loop_main(void *arg) {
    uring_impl_t *impl = arg;
    for (;;) {
        /* Flush deferred completions/overflow without an unbounded wait. */
        (void)uring_enter(impl->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
        unsigned *cq_head = uring_cqe_head(impl);
        unsigned *cq_tail = uring_cqe_tail(impl);
        unsigned *cq_mask = uring_cqe_mask(impl);
        struct io_uring_cqe *cqes = uring_cqes(impl);
        unsigned ready_head = __atomic_load_n(cq_head, __ATOMIC_ACQUIRE);
        unsigned ready_tail = __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE);
        while (ready_head != ready_tail) {
            struct io_uring_cqe cqe = cqes[ready_head & *cq_mask];
            /* Return CQ space before callbacks are allowed to submit again. */
            __atomic_store_n(cq_head, ++ready_head, __ATOMIC_RELEASE);
            uint64_t tag = cqe.user_data;
            int res = cqe.res;
            uring_req_t *req = NULL;
            pthread_mutex_lock(&impl->mutex);
            if (tag < impl->pending_cap) {
                req = impl->pending[tag];
                impl->pending[tag] = NULL;
                if (req) {
                    impl->pending_count--;
                }
            }
            if (req) {
                lamp_aio_cb cb = req->cb;
                void *ctx = req->ctx;
                int status = res < 0 ? res : 0;
                ssize_t result = res < 0 ? -1 : res;
                if (req->cancel_requested) {
                    status = -ECANCELED;
                    result = -1;
                } else if (req->is_watch && status == 0) {
                    result = req->kind == UWATCH_WRITE ? 2 : 1;
                }
                req->free_next = impl->free_list;
                impl->free_list = req;
                pthread_mutex_unlock(&impl->mutex);
                lamp_async_complete(impl->owner, cb, status, result, ctx);
            } else {
                pthread_mutex_unlock(&impl->mutex);
            }
        }
        pthread_mutex_lock(&impl->mutex);
        int stopping = atomic_load_explicit(&impl->owner->stop,
                                            memory_order_acquire);
        if (stopping || impl->cancel_pending) {
            uring_cancel_pending_locked(impl, stopping);
        }
        int drained = stopping && impl->pending_count == 0;
        pthread_mutex_unlock(&impl->mutex);
        if (drained) {
            break;
        }
        /* A bounded wait also observes stop on an entirely idle ring. */
        struct pollfd fd = { .fd = impl->ring_fd, .events = POLLIN };
        (void)poll(&fd, 1, 100);
    }
    return NULL;
}

static int uring_submit(uring_impl_t *impl, uring_req_t *req) {
    pthread_mutex_lock(&impl->mutex);
    if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire) ||
        impl->next_tag == URING_CANCEL_TAG) {
        pthread_mutex_unlock(&impl->mutex);
        return -1;
    }
    uint64_t tag = impl->next_tag++;
    if (uring_grow_pending(impl, tag) != 0) {
        pthread_mutex_unlock(&impl->mutex);
        return -1;
    }
    req->tag = tag;
    impl->pending[tag] = req;
    struct io_uring_sqe sqe;
    uring_fill_sqe(&sqe, req);
    if (uring_submit_sqe_locked(impl, &sqe) != 0) {
        impl->pending[tag] = NULL;
        pthread_mutex_unlock(&impl->mutex);
        return -1;
    }
    impl->pending_count++;
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

static int uring_submit_file(lamp_async_t *a, int fd, void *buf,
                             const void *cbuf, size_t len, uint64_t off,
                             int kind, int is_watch, lamp_aio_cb cb,
                             void *ctx) {
    if (len > UINT_MAX) {
        return -1;
    }
    uring_impl_t *impl = a->impl;
    uring_req_t *req = uring_req_acquire(impl);
    if (!req) {
        return -1;
    }
    memset(req, 0, sizeof(*req));
    req->fd = fd;
    req->buf = buf;
    req->cbuf = cbuf ? cbuf : buf;
    req->len = len;
    req->off = off;
    req->kind = kind;
    req->is_watch = is_watch;
    req->cb = cb;
    req->ctx = ctx;
    if (uring_submit(impl, req) != 0) {
        uring_req_release(impl, req);
        return -1;
    }
    return 0;
}

static int uring_op_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                          uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return uring_submit_file(a, fd, buf, NULL, len, offset, UREAD, 0, cb, ctx);
}

static int uring_op_pwrite(lamp_async_t *a, int fd, const void *buf,
                           size_t len, uint64_t offset, lamp_aio_cb cb,
                           void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return uring_submit_file(a, fd, NULL, buf, len, offset, UPWRITE, 0, cb,
                             ctx);
}

static int uring_op_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                          lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return uring_submit_file(a, fd, NULL, buf, len, 0, UWRITE, 0, cb, ctx);
}

static int uring_op_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                         lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return uring_submit_file(a, fd, NULL, buf, len, 0, USEND, 0, cb, ctx);
}

static int uring_op_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                         lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return uring_submit_file(a, fd, buf, NULL, len, 0, URECV, 0, cb, ctx);
}

static int uring_op_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb,
                               void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return uring_submit_file(a, fd, NULL, NULL, 0, 0, UWATCH_READ, 1, cb, ctx);
}

static int uring_op_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb,
                                void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return uring_submit_file(a, fd, NULL, NULL, 0, 0, UWATCH_WRITE, 1, cb,
                             ctx);
}

static int uring_op_unwatch(lamp_async_t *a, int fd) {
    uring_impl_t *impl;
    if (!a || fd < 0) {
        return -1;
    }
    impl = a->impl;
    pthread_mutex_lock(&impl->mutex);
    for (size_t i = 0; i < impl->pending_cap; i++) {
        uring_req_t *req = impl->pending[i];
        if (req && req->is_watch && req->fd == fd) {
            /* Keep the request alive until its original CQE is consumed. */
            req->cancel_requested = 1;
            impl->cancel_pending = 1;
        }
    }
    if (impl->cancel_pending) {
        uring_cancel_pending_locked(impl, 0);
    }
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

static void uring_op_destroy(lamp_async_t *a) {
    if (!a) {
        return;
    }
    uring_impl_t *impl = a->impl;
    if (impl) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        if (impl->valid) {
            pthread_join(impl->loop, NULL);
        }
        /* The loop has delivered every original CQE before any buffers or
         * mappings can be released. Remaining cancellation CQEs own no data. */
        uring_req_t *fr = impl->free_list;
        while (fr) {
            uring_req_t *next = fr->free_next;
            free(fr);
            fr = next;
        }
        free(impl->pending);
        if (impl->sq_ptr) {
            munmap(impl->sq_ptr, impl->sq_size);
        }
        if (impl->cq_ptr && impl->cq_ptr != impl->sq_ptr) {
            munmap(impl->cq_ptr, impl->cq_size);
        }
        if (impl->sqes) {
            munmap(impl->sqes, impl->sqes_size);
        }
        if (impl->ring_fd >= 0) {
            close(impl->ring_fd);
        }
        pthread_mutex_destroy(&impl->mutex);
        free(impl);
    }
    lamp_async_base_teardown(a);
    free(a);
}

lamp_async_t *lamp_async_uring_create(void) {
    lamp_async_t *a = malloc(sizeof(*a));
    uring_impl_t *impl;
    struct io_uring_params params;
    long ring_fd;
    if (!a) {
        return NULL;
    }
    memset(&params, 0, sizeof(params));
    ring_fd = syscall(SYS_io_uring_setup, 128, (long)&params, 0);
    if (ring_fd < 0) {
        free(a);
        return NULL;
    }
    if (lamp_async_base_init(a, LAMP_ASYNC_URING) != 0) {
        close((int)ring_fd);
        free(a);
        return NULL;
    }
    impl = calloc(1, sizeof(*impl));
    if (!impl) {
        close((int)ring_fd);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    impl->owner = a;
    impl->ring_fd = (int)ring_fd;
    impl->entries = params.sq_entries;
    impl->params = params;
    impl->ring_fd = (int)ring_fd;
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(unsigned);
    size_t cq_size =
        params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (page == 0) {
        page = 4096;
    }
    sq_size = (sq_size + page - 1) & ~(page - 1);
    cq_size = (cq_size + page - 1) & ~(page - 1);
    int single_mmap = (params.features & IORING_FEAT_SINGLE_MMAP) != 0;
    if (single_mmap && cq_size > sq_size) {
        sq_size = cq_size;
    }
    impl->sq_ptr =
        mmap(NULL, sq_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
             impl->ring_fd, IORING_OFF_SQ_RING);
    if (impl->sq_ptr == MAP_FAILED) {
        impl->sq_ptr = NULL;
        close(impl->ring_fd);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    impl->sq_size = sq_size;
    if (single_mmap) {
        impl->cq_ptr = impl->sq_ptr;
        impl->cq_size = sq_size;
    } else {
        impl->cq_ptr = mmap(NULL, cq_size, PROT_READ | PROT_WRITE,
                            MAP_SHARED | MAP_POPULATE, impl->ring_fd,
                            IORING_OFF_CQ_RING);
        if (impl->cq_ptr == MAP_FAILED) {
            impl->cq_ptr = NULL;
            munmap(impl->sq_ptr, impl->sq_size);
            close(impl->ring_fd);
            free(impl);
            lamp_async_base_teardown(a);
            free(a);
            return NULL;
        }
        impl->cq_size = cq_size;
    }
    impl->sqes_size = params.sq_entries * sizeof(struct io_uring_sqe);
    impl->sqes =
        mmap(NULL, impl->sqes_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_POPULATE, impl->ring_fd, IORING_OFF_SQES);
    if (impl->sqes == MAP_FAILED) {
        impl->sqes = NULL;
        if (!single_mmap && impl->cq_ptr) {
            munmap(impl->cq_ptr, impl->cq_size);
        }
        munmap(impl->sq_ptr, impl->sq_size);
        close(impl->ring_fd);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    pthread_mutex_init(&impl->mutex, NULL);
    a->impl = impl;
    a->op_pread = uring_op_pread;
    a->op_pwrite = uring_op_pwrite;
    a->op_write = uring_op_write;
    a->op_send = uring_op_send;
    a->op_recv = uring_op_recv;
    a->op_watch_read = uring_op_watch_read;
    a->op_watch_write = uring_op_watch_write;
    a->op_unwatch = uring_op_unwatch;
    a->op_destroy = uring_op_destroy;
    if (pthread_create(&impl->loop, NULL, uring_loop_main, impl) != 0) {
        uring_op_destroy(a);
        return NULL;
    }
    impl->valid = 1;
    return a;
}

#else

lamp_async_t *lamp_async_uring_create(void) {
    return NULL;
}

#endif

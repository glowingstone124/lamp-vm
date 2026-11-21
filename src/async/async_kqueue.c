#include "async_backend.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#define LAMP_HAVE_KQUEUE 1
#include <fcntl.h>
#include <pthread.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#else
#define LAMP_HAVE_KQUEUE 0
#endif

#if LAMP_HAVE_KQUEUE

typedef struct lamp_job lamp_job_t;
struct lamp_job {
    void (*fn)(void *arg);
    void *arg;
    lamp_job_t *next;
};

typedef struct lamp_file_op {
    lamp_async_t *owner;
    int fd;
    void *buf;
    const void *cbuf;
    size_t len;
    uint64_t off;
    int kind;
    lamp_aio_cb cb;
    void *ctx;
} lamp_file_op_t;

enum { OP_READ = 0, OP_WRITE = 1, OP_SEND = 2, OP_RECV = 3, OP_PWRITE = 4 };

typedef struct kq_watch {
    int fd;
    int is_write;
    int cancelled;
    lamp_aio_cb cb;
    void *ctx;
    struct kq_watch *next;
} kq_watch_t;

typedef struct kq_impl {
    lamp_async_t *owner;
    int kq;
    pthread_t loop;
    pthread_mutex_t mutex;
    kq_watch_t *active;
    kq_watch_t *zombies;
    lamp_job_t *job_head;
    lamp_job_t *job_tail;
    pthread_mutex_t job_mutex;
    pthread_cond_t job_cond;
    pthread_t *workers;
    int worker_count;
} kq_impl_t;

static int kq_job_push(kq_impl_t *impl, void (*fn)(void *), void *arg) {
    lamp_job_t *job = malloc(sizeof(*job));
    if (!job) {
        return -1;
    }
    job->fn = fn;
    job->arg = arg;
    job->next = NULL;
    pthread_mutex_lock(&impl->job_mutex);
    if (impl->job_tail) {
        impl->job_tail->next = job;
    } else {
        impl->job_head = job;
    }
    impl->job_tail = job;
    pthread_cond_signal(&impl->job_cond);
    pthread_mutex_unlock(&impl->job_mutex);
    return 0;
}

static void kq_file_op_run(void *arg) {
    lamp_file_op_t *op = arg;
    ssize_t done = 0;
    int status = 0;
    if (op->kind == OP_SEND) {
        ssize_t n = send(op->fd, op->cbuf, op->len, 0);
        if (n < 0) {
            status = -errno;
            done = -1;
        } else {
            done = n;
        }
    } else if (op->kind == OP_RECV) {
        ssize_t n = recv(op->fd, op->buf, op->len, 0);
        if (n < 0) {
            status = -errno;
            done = -1;
        } else {
            done = n;
        }
    } else if (op->kind == OP_WRITE) {
        ssize_t n = write(op->fd, op->cbuf, op->len);
        if (n < 0) {
            status = -errno;
            done = -1;
        } else {
            done = n;
        }
    } else if (op->kind == OP_READ) {
        uint8_t *p = op->buf;
        size_t left = op->len;
        uint64_t off = op->off;
        while (left > 0) {
            ssize_t n = pread(op->fd, p, left, (off_t)off);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                status = -errno;
                done = -1;
                break;
            }
            if (n == 0) {
                break;
            }
            p += n;
            off += (uint64_t)n;
            left -= (size_t)n;
            done += n;
        }
    } else {
        const uint8_t *p = op->cbuf;
        size_t left = op->len;
        uint64_t off = op->off;
        while (left > 0) {
            ssize_t n = pwrite(op->fd, p, left, (off_t)off);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                status = -errno;
                done = -1;
                break;
            }
            if (n == 0) {
                break;
            }
            p += n;
            off += (uint64_t)n;
            left -= (size_t)n;
            done += n;
        }
        if (status == 0 && done == 0 && op->len != 0) {
            status = -EIO;
            done = -1;
        }
    }
    lamp_async_complete(op->owner, op->cb, status, done, op->ctx);
    free(op);
}

static void *kq_worker_main(void *arg) {
    kq_impl_t *impl = arg;
    for (;;) {
        lamp_job_t *job;
        pthread_mutex_lock(&impl->job_mutex);
        while (!impl->job_head &&
               !atomic_load_explicit(&impl->owner->stop,
                                     memory_order_acquire)) {
            pthread_cond_wait(&impl->job_cond, &impl->job_mutex);
        }
        if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire) &&
            !impl->job_head) {
            pthread_mutex_unlock(&impl->job_mutex);
            break;
        }
        job = impl->job_head;
        impl->job_head = job->next;
        if (!impl->job_head) {
            impl->job_tail = NULL;
        }
        pthread_mutex_unlock(&impl->job_mutex);
        job->fn(job->arg);
        free(job);
    }
    return NULL;
}

static void *kq_loop_main(void *arg) {
    kq_impl_t *impl = arg;
    struct kevent events[64];
    for (;;) {
        struct timespec timeout = { .tv_sec = 0, .tv_nsec = 100000000L };
        int n = kevent(impl->kq, NULL, 0, events,
                       (int)(sizeof(events) / sizeof(events[0])), &timeout);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (atomic_load_explicit(&impl->owner->stop,
                                     memory_order_acquire)) {
                break;
            }
            continue;
        }
        for (int i = 0; i < n; i++) {
            kq_watch_t *w = (kq_watch_t *)events[i].udata;
            lamp_aio_cb cb = NULL;
            void *ctx = NULL;
            int result = 0;
            int deliver = 0;
            if (!w) {
                continue;
            }
            pthread_mutex_lock(&impl->mutex);
            kq_watch_t **link = &impl->active;
            while (*link && *link != w) {
                link = &(*link)->next;
            }
            if (*link) {
                *link = w->next;
                if (!w->cancelled) {
                    cb = w->cb;
                    ctx = w->ctx;
                    result = w->is_write ? 2 : 1;
                    deliver = 1;
                }
                free(w);
            } else {
                link = &impl->zombies;
                while (*link && *link != w) {
                    link = &(*link)->next;
                }
                if (*link) {
                    *link = w->next;
                    free(w);
                }
            }
            pthread_mutex_unlock(&impl->mutex);
            if ((events[i].flags & EV_ERROR) != 0 && deliver) {
                lamp_async_complete(impl->owner, cb, -(int)events[i].data,
                                    -1, ctx);
            } else if (deliver) {
                lamp_async_complete(impl->owner, cb, 0, result, ctx);
            }
        }
        if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire)) {
            break;
        }
    }
    return NULL;
}

static int kq_submit_op(lamp_async_t *a, int fd, void *buf, const void *cbuf,
                        size_t len, uint64_t off, int kind, lamp_aio_cb cb,
                        void *ctx) {
    kq_impl_t *impl = a->impl;
    lamp_file_op_t *op = malloc(sizeof(*op));
    if (!op) {
        return -1;
    }
    op->owner = a;
    op->fd = fd;
    op->buf = buf;
    op->cbuf = cbuf ? cbuf : buf;
    op->len = len;
    op->off = off;
    op->kind = kind;
    op->cb = cb;
    op->ctx = ctx;
    if (kq_job_push(impl, kq_file_op_run, op) != 0) {
        free(op);
        return -1;
    }
    return 0;
}

static int kq_op_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                       uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return kq_submit_op(a, fd, buf, NULL, len, offset, OP_READ, cb, ctx);
}

static int kq_op_pwrite(lamp_async_t *a, int fd, const void *buf, size_t len,
                        uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return kq_submit_op(a, fd, NULL, buf, len, offset, OP_PWRITE, cb, ctx);
}

static int kq_op_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                       lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return kq_submit_op(a, fd, NULL, buf, len, 0, OP_WRITE, cb, ctx);
}

static int kq_op_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                      lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return kq_submit_op(a, fd, NULL, buf, len, 0, OP_SEND, cb, ctx);
}

static int kq_op_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                      lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return kq_submit_op(a, fd, buf, NULL, len, 0, OP_RECV, cb, ctx);
}

static int kq_op_watch(lamp_async_t *a, int fd, int is_write, lamp_aio_cb cb,
                       void *ctx) {
    kq_impl_t *impl = a->impl;
    kq_watch_t *w = malloc(sizeof(*w));
    struct kevent change;
    if (!w) {
        return -1;
    }
    if (lamp_async_set_nonblock(fd) != 0) {
        free(w);
        return -1;
    }
    w->fd = fd;
    w->is_write = is_write;
    w->cancelled = 0;
    w->cb = cb;
    w->ctx = ctx;
    pthread_mutex_lock(&impl->mutex);
    w->next = impl->active;
    impl->active = w;
    EV_SET(&change, (uintptr_t)fd, is_write ? EVFILT_WRITE : EVFILT_READ,
           EV_ADD | EV_ONESHOT, 0, 0, w);
    if (kevent(impl->kq, &change, 1, NULL, 0, NULL) != 0) {
        impl->active = w->next;
        pthread_mutex_unlock(&impl->mutex);
        free(w);
        return -1;
    }
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

static int kq_op_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb,
                            void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    return kq_op_watch(a, fd, 0, cb, ctx);
}

static int kq_op_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb,
                             void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    return kq_op_watch(a, fd, 1, cb, ctx);
}

static int kq_op_unwatch(lamp_async_t *a, int fd) {
    kq_impl_t *impl;
    if (!a || fd < 0) {
        return -1;
    }
    impl = a->impl;
    pthread_mutex_lock(&impl->mutex);
    kq_watch_t **link = &impl->active;
    while (*link) {
        kq_watch_t *w = *link;
        if (w->fd == fd) {
            struct kevent change;
            *link = w->next;
            w->cancelled = 1;
            w->next = impl->zombies;
            impl->zombies = w;
            EV_SET(&change, (uintptr_t)fd,
                   w->is_write ? EVFILT_WRITE : EVFILT_READ, EV_DELETE, 0, 0,
                   NULL);
            (void)kevent(impl->kq, &change, 1, NULL, 0, NULL);
        } else {
            link = &(*link)->next;
        }
    }
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

static void kq_op_destroy(lamp_async_t *a) {
    if (!a) {
        return;
    }
    kq_impl_t *impl = a->impl;
    if (impl) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        pthread_mutex_lock(&impl->job_mutex);
        pthread_cond_broadcast(&impl->job_cond);
        pthread_mutex_unlock(&impl->job_mutex);
        pthread_join(impl->loop, NULL);
        for (int i = 0; i < impl->worker_count; i++) {
            pthread_join(impl->workers[i], NULL);
        }
        lamp_job_t *job = impl->job_head;
        while (job) {
            lamp_job_t *next = job->next;
            free(job->arg);
            free(job);
            job = next;
        }
        kq_watch_t *w = impl->active;
        while (w) {
            kq_watch_t *next = w->next;
            free(w);
            w = next;
        }
        w = impl->zombies;
        while (w) {
            kq_watch_t *next = w->next;
            free(w);
            w = next;
        }
        close(impl->kq);
        free(impl->workers);
        pthread_mutex_destroy(&impl->mutex);
        pthread_mutex_destroy(&impl->job_mutex);
        pthread_cond_destroy(&impl->job_cond);
        free(impl);
    }
    lamp_async_base_teardown(a);
    free(a);
}

lamp_async_t *lamp_async_kqueue_create(void) {
    lamp_async_t *a = malloc(sizeof(*a));
    kq_impl_t *impl;
    int kq;
    if (!a) {
        return NULL;
    }
    kq = kqueue();
    if (kq < 0) {
        free(a);
        return NULL;
    }
    if (lamp_async_base_init(a, LAMP_ASYNC_KQUEUE) != 0) {
        close(kq);
        free(a);
        return NULL;
    }
    impl = calloc(1, sizeof(*impl));
    if (!impl) {
        close(kq);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    impl->owner = a;
    impl->kq = kq;
    pthread_mutex_init(&impl->mutex, NULL);
    pthread_mutex_init(&impl->job_mutex, NULL);
    pthread_cond_init(&impl->job_cond, NULL);
    impl->worker_count = 2;
    impl->workers = malloc(sizeof(pthread_t) * (size_t)impl->worker_count);
    if (!impl->workers) {
        close(kq);
        pthread_mutex_destroy(&impl->mutex);
        pthread_mutex_destroy(&impl->job_mutex);
        pthread_cond_destroy(&impl->job_cond);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    a->impl = impl;
    a->op_pread = kq_op_pread;
    a->op_pwrite = kq_op_pwrite;
    a->op_write = kq_op_write;
    a->op_send = kq_op_send;
    a->op_recv = kq_op_recv;
    a->op_watch_read = kq_op_watch_read;
    a->op_watch_write = kq_op_watch_write;
    a->op_unwatch = kq_op_unwatch;
    a->op_destroy = kq_op_destroy;
    for (int i = 0; i < impl->worker_count; i++) {
        if (pthread_create(&impl->workers[i], NULL, kq_worker_main, impl) !=
            0) {
            atomic_store_explicit(&a->stop, true, memory_order_release);
            pthread_cond_broadcast(&impl->job_cond);
            for (int j = 0; j < i; j++) {
                pthread_join(impl->workers[j], NULL);
            }
            close(kq);
            free(impl->workers);
            pthread_mutex_destroy(&impl->mutex);
            pthread_mutex_destroy(&impl->job_mutex);
            pthread_cond_destroy(&impl->job_cond);
            free(impl);
            lamp_async_base_teardown(a);
            free(a);
            return NULL;
        }
    }
    if (pthread_create(&impl->loop, NULL, kq_loop_main, impl) != 0) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        pthread_mutex_lock(&impl->job_mutex);
        pthread_cond_broadcast(&impl->job_cond);
        pthread_mutex_unlock(&impl->job_mutex);
        for (int i = 0; i < impl->worker_count; i++) {
            pthread_join(impl->workers[i], NULL);
        }
        close(kq);
        free(impl->workers);
        pthread_mutex_destroy(&impl->mutex);
        pthread_mutex_destroy(&impl->job_mutex);
        pthread_cond_destroy(&impl->job_cond);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    return a;
}

#else

lamp_async_t *lamp_async_kqueue_create(void) {
    return NULL;
}

#endif

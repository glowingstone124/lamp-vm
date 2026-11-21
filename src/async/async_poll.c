#include "async_backend.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

typedef struct lamp_job lamp_job_t;
struct lamp_job {
    void (*fn)(void *arg);
    void *arg;
    lamp_job_t *next;
};

typedef struct lamp_watch lamp_watch_t;
struct lamp_watch {
    int fd;
    short events;
    lamp_aio_cb cb;
    void *ctx;
    lamp_watch_t *next;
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

enum { OP_READ = 0, OP_WRITE = 1, OP_STREAM_READ = 2, OP_SEND = 3, OP_RECV = 4, OP_PWRITE = 5 };

typedef struct poll_impl {
    lamp_async_t *owner;
    pthread_mutex_t mutex;
    pthread_cond_t work_cond;
    lamp_job_t *job_head;
    lamp_job_t *job_tail;
    lamp_watch_t *watches;
    int wake_r;
    int wake_w;
    pthread_t *workers;
    int worker_count;
    pthread_t watcher;
} poll_impl_t;

static int poll_job_push(poll_impl_t *impl, void (*fn)(void *), void *arg) {
    lamp_job_t *job = malloc(sizeof(*job));
    if (!job) {
        return -1;
    }
    job->fn = fn;
    job->arg = arg;
    job->next = NULL;
    pthread_mutex_lock(&impl->mutex);
    if (impl->job_tail) {
        impl->job_tail->next = job;
    } else {
        impl->job_head = job;
    }
    impl->job_tail = job;
    pthread_cond_signal(&impl->work_cond);
    pthread_mutex_unlock(&impl->mutex);
    return 0;
}

#if !defined(_WIN32)
static void file_op_run(void *arg) {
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
        const uint8_t *p = op->cbuf;
        size_t left = op->len;
        while (left > 0) {
            ssize_t n = write(op->fd, p, left);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                if ((errno == EAGAIN || errno == EWOULDBLOCK) && done > 0) {
                    break;
                }
                status = -errno;
                done = -1;
                break;
            }
            if (n == 0) {
                break;
            }
            p += n;
            left -= (size_t)n;
            done += n;
            break;
        }
    } else if (op->kind == OP_STREAM_READ) {
        uint8_t *p = op->buf;
        ssize_t n = read(op->fd, p, op->len);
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
#endif

static void *poll_worker_main(void *arg) {
    poll_impl_t *impl = arg;
    for (;;) {
        lamp_job_t *job;
        pthread_mutex_lock(&impl->mutex);
        while (!impl->job_head &&
               !atomic_load_explicit(&impl->owner->stop, memory_order_acquire)) {
            pthread_cond_wait(&impl->work_cond, &impl->mutex);
        }
        if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire) &&
            !impl->job_head) {
            pthread_mutex_unlock(&impl->mutex);
            break;
        }
        job = impl->job_head;
        impl->job_head = job->next;
        if (!impl->job_head) {
            impl->job_tail = NULL;
        }
        pthread_mutex_unlock(&impl->mutex);
        job->fn(job->arg);
        free(job);
    }
    return NULL;
}

#if !defined(_WIN32)
static void *poll_watcher_main(void *arg) {
    poll_impl_t *impl = arg;
    for (;;) {
        lamp_watch_t *w;
        size_t count = 0;
        struct pollfd *fds;
        lamp_watch_t **owners;
        pthread_mutex_lock(&impl->mutex);
        for (w = impl->watches; w; w = w->next) {
            count++;
        }
        fds = malloc(sizeof(*fds) * (count + 1));
        owners = malloc(sizeof(*owners) * (count + 1));
        if (!fds || !owners) {
            free(fds);
            free(owners);
            pthread_mutex_unlock(&impl->mutex);
            usleep(10000);
            continue;
        }
        fds[0].fd = impl->wake_r;
        fds[0].events = POLLIN;
        owners[0] = NULL;
        size_t i = 1;
        for (w = impl->watches; w; w = w->next, i++) {
            fds[i].fd = w->fd;
            fds[i].events = w->events;
            owners[i] = w;
        }
        pthread_mutex_unlock(&impl->mutex);
        int n = poll(fds, count + 1, 100);
        if (n > 0) {
            if ((fds[0].revents & POLLIN) != 0) {
                char tmp[64];
                while (read(impl->wake_r, tmp, sizeof(tmp)) > 0) {
                }
            }
            for (i = 1; i < count + 1; i++) {
                if (fds[i].revents == 0) {
                    continue;
                }
                lamp_aio_cb cb = NULL;
                void *ctx = NULL;
                int result = 0;
                int failed = 0;
                pthread_mutex_lock(&impl->mutex);
                lamp_watch_t **link = &impl->watches;
                while (*link && *link != owners[i]) {
                    link = &(*link)->next;
                }
                if (*link) {
                    lamp_watch_t *hit = *link;
                    *link = hit->next;
                    cb = hit->cb;
                    ctx = hit->ctx;
                    if ((fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                        failed = 1;
                    } else {
                        if ((fds[i].revents & POLLIN) != 0) {
                            result |= 1;
                        }
                        if ((fds[i].revents & POLLOUT) != 0) {
                            result |= 2;
                        }
                    }
                    free(hit);
                }
                pthread_mutex_unlock(&impl->mutex);
                if (cb) {
                    lamp_async_complete(impl->owner, cb,
                                        failed ? -EIO : 0, result, ctx);
                }
            }
        }
        free(fds);
        free(owners);
        if (atomic_load_explicit(&impl->owner->stop, memory_order_acquire)) {
            break;
        }
    }
    return NULL;
}

static void poll_wake(poll_impl_t *impl) {
    char c = 0;
    (void)write(impl->wake_w, &c, 1);
}
#endif

static int poll_submit_op(lamp_async_t *a, int fd, void *buf,
                          const void *cbuf, size_t len, uint64_t off, int kind,
                          lamp_aio_cb cb, void *ctx) {
    poll_impl_t *impl = a->impl;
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
    if (poll_job_push(impl, file_op_run, op) != 0) {
        free(op);
        return -1;
    }
    return 0;
}

static int poll_op_pread(lamp_async_t *a, int fd, void *buf, size_t len,
                         uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return poll_submit_op(a, fd, buf, NULL, len, offset, OP_READ, cb, ctx);
}

static int poll_op_pwrite(lamp_async_t *a, int fd, const void *buf, size_t len,
                          uint64_t offset, lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return poll_submit_op(a, fd, NULL, buf, len, offset, OP_PWRITE, cb, ctx);
}

static int poll_op_write(lamp_async_t *a, int fd, const void *buf, size_t len,
                         lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    return poll_submit_op(a, fd, NULL, buf, len, 0, OP_WRITE, cb, ctx);
}

static int poll_op_send(lamp_async_t *a, int fd, const void *buf, size_t len,
                        lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return poll_submit_op(a, fd, NULL, buf, len, 0, OP_SEND, cb, ctx);
}

static int poll_op_recv(lamp_async_t *a, int fd, void *buf, size_t len,
                        lamp_aio_cb cb, void *ctx) {
    if (!a || fd < 0 || !buf || !cb || len == 0) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    return poll_submit_op(a, fd, buf, NULL, len, 0, OP_RECV, cb, ctx);
}

static int poll_op_watch(lamp_async_t *a, int fd, short events, lamp_aio_cb cb,
                         void *ctx) {
    poll_impl_t *impl = a->impl;
    lamp_watch_t *w = malloc(sizeof(*w));
    if (!w) {
        return -1;
    }
    lamp_async_set_nonblock(fd);
    w->fd = fd;
    w->events = events;
    w->cb = cb;
    w->ctx = ctx;
    pthread_mutex_lock(&impl->mutex);
    w->next = impl->watches;
    impl->watches = w;
    pthread_mutex_unlock(&impl->mutex);
    poll_wake(impl);
    return 0;
}

static int poll_op_watch_read(lamp_async_t *a, int fd, lamp_aio_cb cb,
                              void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    return poll_op_watch(a, fd, POLLIN, cb, ctx);
}

static int poll_op_watch_write(lamp_async_t *a, int fd, lamp_aio_cb cb,
                               void *ctx) {
    if (!a || fd < 0 || !cb) {
        return -1;
    }
    return poll_op_watch(a, fd, POLLOUT, cb, ctx);
}

static int poll_op_unwatch(lamp_async_t *a, int fd) {
    poll_impl_t *impl;
    if (!a || fd < 0) {
        return -1;
    }
    impl = a->impl;
    pthread_mutex_lock(&impl->mutex);
    lamp_watch_t **link = &impl->watches;
    while (*link) {
        if ((*link)->fd == fd) {
            lamp_watch_t *hit = *link;
            *link = hit->next;
            free(hit);
        } else {
            link = &(*link)->next;
        }
    }
    pthread_mutex_unlock(&impl->mutex);
    poll_wake(impl);
    return 0;
}

static void poll_op_destroy(lamp_async_t *a) {
    if (!a) {
        return;
    }
    poll_impl_t *impl = a->impl;
    if (impl) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        pthread_mutex_lock(&impl->mutex);
        pthread_cond_broadcast(&impl->work_cond);
        pthread_mutex_unlock(&impl->mutex);
        poll_wake(impl);
        for (int i = 0; i < impl->worker_count; i++) {
            pthread_join(impl->workers[i], NULL);
        }
        pthread_join(impl->watcher, NULL);
        lamp_job_t *job = impl->job_head;
        while (job) {
            lamp_job_t *next = job->next;
            free(job->arg);
            free(job);
            job = next;
        }
        lamp_watch_t *w = impl->watches;
        while (w) {
            lamp_watch_t *next = w->next;
            free(w);
            w = next;
        }
        close(impl->wake_r);
        close(impl->wake_w);
        free(impl->workers);
        pthread_mutex_destroy(&impl->mutex);
        pthread_cond_destroy(&impl->work_cond);
        free(impl);
    }
    lamp_async_base_teardown(a);
    free(a);
}

lamp_async_t *lamp_async_poll_create(void) {
#if defined(_WIN32)
    (void)poll_op_destroy;
    (void)poll_worker_main;
    return NULL;
#else
    lamp_async_t *a = malloc(sizeof(*a));
    poll_impl_t *impl;
    int pipefd[2];
    if (!a) {
        return NULL;
    }
    if (lamp_async_base_init(a, LAMP_ASYNC_POLL) != 0) {
        free(a);
        return NULL;
    }
    impl = calloc(1, sizeof(*impl));
    if (!impl) {
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    if (pipe(pipefd) != 0) {
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    impl->owner = a;
    impl->wake_r = pipefd[0];
    impl->wake_w = pipefd[1];
    lamp_async_set_nonblock(impl->wake_r);
    lamp_async_set_nonblock(impl->wake_w);
    pthread_mutex_init(&impl->mutex, NULL);
    pthread_cond_init(&impl->work_cond, NULL);
    impl->worker_count = 2;
    impl->workers = malloc(sizeof(pthread_t) * (size_t)impl->worker_count);
    if (!impl->workers) {
        close(pipefd[0]);
        close(pipefd[1]);
        pthread_mutex_destroy(&impl->mutex);
        pthread_cond_destroy(&impl->work_cond);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    a->impl = impl;
    a->op_pread = poll_op_pread;
    a->op_pwrite = poll_op_pwrite;
    a->op_write = poll_op_write;
    a->op_send = poll_op_send;
    a->op_recv = poll_op_recv;
    a->op_watch_read = poll_op_watch_read;
    a->op_watch_write = poll_op_watch_write;
    a->op_unwatch = poll_op_unwatch;
    a->op_destroy = poll_op_destroy;
    for (int i = 0; i < impl->worker_count; i++) {
        if (pthread_create(&impl->workers[i], NULL, poll_worker_main, impl) != 0) {
            atomic_store_explicit(&a->stop, true, memory_order_release);
            pthread_cond_broadcast(&impl->work_cond);
            for (int j = 0; j < i; j++) {
                pthread_join(impl->workers[j], NULL);
            }
            close(pipefd[0]);
            close(pipefd[1]);
            free(impl->workers);
            pthread_mutex_destroy(&impl->mutex);
            pthread_cond_destroy(&impl->work_cond);
            free(impl);
            lamp_async_base_teardown(a);
            free(a);
            return NULL;
        }
    }
    if (pthread_create(&impl->watcher, NULL, poll_watcher_main, impl) != 0) {
        atomic_store_explicit(&a->stop, true, memory_order_release);
        pthread_mutex_lock(&impl->mutex);
        pthread_cond_broadcast(&impl->work_cond);
        pthread_mutex_unlock(&impl->mutex);
        for (int i = 0; i < impl->worker_count; i++) {
            pthread_join(impl->workers[i], NULL);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        free(impl->workers);
        pthread_mutex_destroy(&impl->mutex);
        pthread_cond_destroy(&impl->work_cond);
        free(impl);
        lamp_async_base_teardown(a);
        free(a);
        return NULL;
    }
    return a;
#endif
}

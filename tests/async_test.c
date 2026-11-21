#include "../src/async/async_backend.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(1); \
} } while (0)

enum { THREADS = 4, REQUESTS = 512, BLOCK_SIZE = 512 };

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    int completed;
} completions_t;

typedef struct {
    completions_t *group;
    int calls;
    int status;
    ssize_t result;
    uint8_t data[BLOCK_SIZE];
} request_t;

typedef struct {
    lamp_async_t *aio;
    int fd;
    int first;
    int reading;
    request_t *requests;
} producer_t;

static void pause_ms(long ms) {
    struct timespec delay = { .tv_sec = ms / 1000,
                              .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&delay, NULL);
}

static void complete(int status, ssize_t result, void *ctx) {
    request_t *req = ctx;
    pthread_mutex_lock(&req->group->mutex);
    CHECK(++req->calls == 1);
    req->status = status;
    req->result = result;
    req->group->completed++;
    pthread_cond_broadcast(&req->group->cond);
    pthread_mutex_unlock(&req->group->mutex);
}

static void wait_for(completions_t *group, int expected) {
    struct timespec deadline;
    CHECK(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 10;
    pthread_mutex_lock(&group->mutex);
    while (group->completed < expected) {
        CHECK(pthread_cond_timedwait(&group->cond, &group->mutex, &deadline) == 0);
    }
    CHECK(group->completed == expected);
    pthread_mutex_unlock(&group->mutex);
}

static void *produce(void *ctx) {
    producer_t *p = ctx;
    for (int i = p->first; i < REQUESTS; i += THREADS) {
        request_t *req = &p->requests[i];
        int accepted = 0;
        for (int retry = 0; retry < 1000 && !accepted; retry++) {
            int rc = p->reading
                ? lamp_async_pread(p->aio, p->fd, req->data, BLOCK_SIZE,
                                   (uint64_t)i * BLOCK_SIZE, complete, req)
                : lamp_async_pwrite(p->aio, p->fd, req->data, BLOCK_SIZE,
                                    (uint64_t)i * BLOCK_SIZE, complete, req);
            accepted = rc == 0;
            if (!accepted) pause_ms(1);
        }
        CHECK(accepted);
    }
    /* Linux cancels a task's outstanding io_uring work when that task exits.
     * Keep submitters alive until the operations under test have completed. */
    wait_for(p->requests[0].group, REQUESTS);
    return NULL;
}

static void test_file_io(lamp_async_t *aio) {
    char path[] = "/tmp/lampvm-async-test-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    CHECK(unlink(path) == 0);
    completions_t group = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    request_t *requests = calloc(REQUESTS, sizeof(*requests));
    CHECK(requests != NULL);
    for (int reading = 0; reading < 2; reading++) {
        group.completed = 0;
        for (int i = 0; i < REQUESTS; i++) {
            requests[i].group = &group;
            requests[i].calls = 0;
            for (int j = 0; j < BLOCK_SIZE; j++) {
                requests[i].data[j] = reading ? 0 : (uint8_t)(i * 17 + j);
            }
        }
        pthread_t threads[THREADS];
        producer_t producers[THREADS];
        for (int i = 0; i < THREADS; i++) {
            producers[i] = (producer_t){ aio, fd, i, reading, requests };
            CHECK(pthread_create(&threads[i], NULL, produce, &producers[i]) == 0);
        }
        for (int i = 0; i < THREADS; i++) pthread_join(threads[i], NULL);
        wait_for(&group, REQUESTS);
        for (int i = 0; i < REQUESTS; i++) {
            if (requests[i].status != 0 || requests[i].result != BLOCK_SIZE) {
                fprintf(stderr, "%s request %d: status=%d result=%zd\n",
                        reading ? "read" : "write", i,
                        requests[i].status, requests[i].result);
            }
            CHECK(requests[i].status == 0 && requests[i].result == BLOCK_SIZE);
            for (int j = 0; j < BLOCK_SIZE; j++) {
                CHECK(requests[i].data[j] == (uint8_t)(i * 17 + j));
            }
        }
    }
    free(requests);
    close(fd);
    pthread_cond_destroy(&group.cond);
    pthread_mutex_destroy(&group.mutex);
}

static void test_watch(lamp_async_t *aio) {
    completions_t group = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    request_t req = { .group = &group };
    int fds[2];
    CHECK(pipe(fds) == 0);
    CHECK(lamp_async_watch_read(aio, fds[0], complete, &req) == 0);
    CHECK(write(fds[1], "x", 1) == 1);
    wait_for(&group, 1);
    CHECK(req.status == 0 && req.result == 1);
    close(fds[0]);
    close(fds[1]);
    pthread_cond_destroy(&group.cond);
    pthread_mutex_destroy(&group.mutex);
}

static void test_uring_cancel(lamp_async_t *aio) {
    completions_t group = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
    request_t requests[32] = {0};
    int fds[2];
    CHECK(pipe(fds) == 0);
    for (int i = 0; i < 32; i++) {
        requests[i].group = &group;
        CHECK(lamp_async_watch_read(aio, fds[0], complete, &requests[i]) == 0);
    }
    CHECK(lamp_async_unwatch(aio, fds[0]) == 0);
    wait_for(&group, 32);
    for (int i = 0; i < 32; i++) {
        CHECK(requests[i].status == -ECANCELED && requests[i].result == -1);
    }
    /* Cancellation must leave the same descriptor usable for a new watch. */
    request_t ready = { .group = &group };
    CHECK(lamp_async_watch_read(aio, fds[0], complete, &ready) == 0);
    CHECK(write(fds[1], "x", 1) == 1);
    wait_for(&group, 33);
    CHECK(ready.status == 0 && ready.result == 1);
    char byte;
    CHECK(read(fds[0], &byte, 1) == 1);

    /* Destruction must cancel pending watches, deliver exactly one callback
     * each, and stop even though these descriptors will never become ready. */
    group.completed = 0;
    memset(requests, 0, sizeof(requests));
    for (int i = 0; i < 32; i++) {
        requests[i].group = &group;
        CHECK(lamp_async_watch_read(aio, fds[0], complete, &requests[i]) == 0);
    }
    /* Exercise ASYNC_CANCEL as well as POLL_REMOVE: no peer data will arrive. */
    int sockets[2];
    request_t receive = { .group = &group };
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    CHECK(lamp_async_recv(aio, sockets[0], receive.data, sizeof(receive.data),
                          complete, &receive) == 0);
    lamp_async_destroy(aio);
    CHECK(group.completed == 33);
    CHECK(receive.status == -ECANCELED && receive.result == -1);
    for (int i = 0; i < 32; i++) {
        CHECK(requests[i].status == -ECANCELED && requests[i].result == -1);
    }
    close(fds[0]);
    close(fds[1]);
    close(sockets[0]);
    close(sockets[1]);
    pthread_cond_destroy(&group.cond);
    pthread_mutex_destroy(&group.mutex);
}

static void test_backend(lamp_async_t *(*create)(void), int required) {
    lamp_async_t *aio = create();
    if (!aio) {
        CHECK(!required);
        puts("[async] optional backend unavailable: SKIP");
        return;
    }
    const char *name = lamp_async_backend_name(aio);
    printf("[async] testing %s\n", name);
    fflush(stdout);
    /* Give an idle completion thread time to enter its wait before destroy. */
    pause_ms(30);
    lamp_async_destroy(aio);
    aio = create();
    CHECK(aio != NULL);
    test_file_io(aio);
    test_watch(aio);
    if (lamp_async_kind(aio) == LAMP_ASYNC_URING) test_uring_cancel(aio);
    else lamp_async_destroy(aio);
    printf("[async] %s: PASS\n", name);
}

int main(int argc, char **argv) {
    test_backend(lamp_async_poll_create, 1);
#if defined(__linux__)
    test_backend(lamp_async_uring_create,
                 argc > 1 && strcmp(argv[1], "--require-uring") == 0);
#elif defined(__APPLE__)
    (void)argc;
    (void)argv;
    test_backend(lamp_async_kqueue_create, 1);
#else
    (void)argc;
    (void)argv;
#endif
    return 0;
}

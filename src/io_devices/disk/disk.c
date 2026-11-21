//
// Created by Max Wang on 2025/12/30.
//
#include "../../vm.h"
#include "../../runtime_log.h"
#include "../../async/async_io.h"
#include "disk.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../panic.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "../../memory.h"
#include "../../io.h"
#include "../iommu/iommu_mmio_register.h"

#include "../../interrupt.h"

static int disk_count_to_bytes(uint32_t count, uint64_t *bytes_out) {
    if (!bytes_out || count == 0u) {
        return 0;
    }
    *bytes_out = (uint64_t)count * (uint64_t)DISK_SECTOR_SIZE;
    return 1;
}

static int is_valid_dma(VM *vm, uint64_t addr, uint64_t bytes) {
    if (!vm || bytes == 0u) {
        return 0;
    }
    if (addr >= (uint64_t)vm->memory_size) {
        return 0;
    }
    if (bytes > ((uint64_t)vm->memory_size - addr)) {
        return 0;
    }
    return 1;
}

static int is_valid_lba(VM *vm, uint64_t lba, uint32_t count, uint64_t *disk_off_out) {
    uint64_t start;
    uint64_t bytes;
    if (!vm || count == 0u) {
        return 0;
    }
    if (lba > (UINT64_MAX / (uint64_t)DISK_SECTOR_SIZE)) {
        return 0;
    }
    start = lba * (uint64_t)DISK_SECTOR_SIZE;
    bytes = (uint64_t)count * (uint64_t)DISK_SECTOR_SIZE;
    if (start >= vm->disk_size_bytes) {
        return 0;
    }
    if (bytes > (vm->disk_size_bytes - start)) {
        return 0;
    }
    if (disk_off_out) {
        *disk_off_out = start;
    }
    return 1;
}

typedef struct disk_aio_req {
    VM *vm;
    int cmd;
    uint64_t dma_addr;
    uint64_t disk_off;
    uint64_t bytes;
    uint8_t *buf;
} disk_aio_req_t;

#if defined(_WIN32)
static uint64_t disk_detect_size_bytes(FILE *fp) {
    long current;
    long end;
    if (!fp) {
        return DISK_SIZE;
    }
    current = ftell(fp);
    if (fseek(fp, 0, SEEK_END) != 0) {
        return DISK_SIZE;
    }
    end = ftell(fp);
    if (current >= 0) {
        (void)fseek(fp, current, SEEK_SET);
    }
    if (end < 0) {
        return DISK_SIZE;
    }
    return (uint64_t)(unsigned long)end;
}
#else
static uint64_t disk_detect_size_bytes(int fd) {
    off_t end;
    if (fd < 0) {
        return DISK_SIZE;
    }
    end = lseek(fd, 0, SEEK_END);
    if (end < 0) {
        return DISK_SIZE;
    }
    return (uint64_t)end;
}
#endif

static void disk_finish_locked(VM *vm, int ok) {
    vm->disk.current_cmd = DISK_CMD_NONE;
    vm->disk.in_flight = 0;
    vm->disk.status = ok ? DISK_STATUS_FREE : DISK_STATUS_ERROR;
    vm->io[DISK_STATUS] = vm->disk.status;
    pthread_cond_broadcast(&vm->disk.cond_var);
}

static void disk_complete_req(disk_aio_req_t *req, int ok) {
    VM *vm;
    if (!req) {
        return;
    }
    vm = req->vm;
    if (ok && req->cmd == DISK_CMD_READ && vm &&
        !atomic_is_vm_stopped(vm)) {
        if (req->bytes <= (uint64_t)SIZE_MAX &&
            req->dma_addr <= (uint64_t)SIZE_MAX &&
            req->bytes <= vm->memory_size &&
            req->dma_addr <= (uint64_t)vm->memory_size - req->bytes) {
            vm_shared_lock(vm);
            memcpy(&vm->memory[(size_t)req->dma_addr], req->buf,
                   (size_t)req->bytes);
            vm_ram_mark_written(vm, (uint32_t)req->dma_addr,
                                (size_t)req->bytes);
            vm_shared_unlock(vm);
        } else {
            ok = 0;
        }
    }
    free(req->buf);
    free(req);
    if (!vm) {
        return;
    }
    pthread_mutex_lock(&vm->disk.mutex);
    disk_finish_locked(vm, ok);
    pthread_mutex_unlock(&vm->disk.mutex);
    if (!atomic_is_vm_stopped(vm)) {
        trigger_interrupt(vm, INT_DISK_COMPLETE);
    }
}

static void disk_on_read(int status, ssize_t result, void *ctx) {
    disk_aio_req_t *req = ctx;
    int ok = status == 0 && req && result == (ssize_t)req->bytes;
    if (!ok && req) {
        fprintf(stderr,
                "[Disk] async READ failed status=%d got=%zd want=%llu\n",
                status, result, (unsigned long long)req->bytes);
    }
    disk_complete_req(req, ok);
}

static void disk_on_write(int status, ssize_t result, void *ctx) {
    disk_aio_req_t *req = ctx;
    int ok = status == 0 && req && result == (ssize_t)req->bytes;
    if (!ok && req) {
        fprintf(stderr,
                "[Disk] async WRITE failed status=%d got=%zd want=%llu\n",
                status, result, (unsigned long long)req->bytes);
    }
    disk_complete_req(req, ok);
}

static int disk_submit_async(VM *vm, int cmd, uint64_t dma_addr,
                             uint64_t disk_off, uint64_t bytes, uint8_t *buf) {
    disk_aio_req_t *req;
#if defined(_WIN32)
    (void)vm;
    (void)cmd;
    (void)dma_addr;
    (void)disk_off;
    (void)bytes;
    free(buf);
    return -1;
#else
    int fd;
    lamp_async_t *aio;
    if (!vm || !buf) {
        free(buf);
        return -1;
    }
    fd = vm->disk.fd;
    aio = vm->aio;
    if (fd < 0 || !aio) {
        free(buf);
        return -1;
    }
    req = malloc(sizeof(*req));
    if (!req) {
        free(buf);
        return -1;
    }
    req->vm = vm;
    req->cmd = cmd;
    req->dma_addr = dma_addr;
    req->disk_off = disk_off;
    req->bytes = bytes;
    req->buf = buf;
    if (cmd == DISK_CMD_READ) {
        if (lamp_async_pread(aio, fd, buf, (size_t)bytes, disk_off,
                             disk_on_read, req) != 0) {
            free(req);
            free(buf);
            return -1;
        }
    } else {
        if (lamp_async_pwrite(aio, fd, buf, (size_t)bytes, disk_off,
                              disk_on_write, req) != 0) {
            free(req);
            free(buf);
            return -1;
        }
    }
    return 0;
#endif
}

#if defined(_WIN32)
static void *disk_worker(void *arg) {
    VM *vm = arg;
    while (1) {
        int ok = 1;
        int cmd;
        uint64_t lba;
        uint64_t mem_addr;
        uint64_t dma_addr;
        uint32_t count;
        uint64_t bytes = 0u;
        uint64_t disk_off = 0u;

        pthread_mutex_lock(&vm->disk.mutex);

        while (vm->disk.current_cmd == DISK_CMD_NONE &&
               vm->disk.thread_running) {
            pthread_cond_wait(&vm->disk.cond_var, &vm->disk.mutex);
        }

        if (!vm->disk.thread_running) {
            pthread_mutex_unlock(&vm->disk.mutex);
            break;
        }

        cmd = vm->disk.current_cmd;
        lba = vm->disk.lba;
        mem_addr = vm->disk.mem_addr;
        count = vm->disk.count;

        pthread_mutex_unlock(&vm->disk.mutex);

        if (cmd != DISK_CMD_READ && cmd != DISK_CMD_WRITE) {
            fprintf(stderr, "[Disk] Invalid CMD %d\n", cmd);
            ok = 0;
        }

        if (!disk_count_to_bytes(count, &bytes)) {
            fprintf(stderr, "[Disk] Invalid DMA count=%u\n",
                    (unsigned int)count);
            ok = 0;
        }

        dma_addr = mem_addr;
        if (ok && !vm_iommu_translate_dma_ex(vm, IOMMU_DEV_DISK, mem_addr,
                                             bytes,
                                             (cmd == DISK_CMD_READ)
                                                 ? IOMMU_DMA_WRITE
                                                 : IOMMU_DMA_READ,
                                             &dma_addr)) {
            fprintf(stderr, "[Disk] IOMMU reject iova=0x%llx len=%llu\n",
                    (unsigned long long)mem_addr, (unsigned long long)bytes);
            ok = 0;
        }
        if (ok && !is_valid_dma(vm, dma_addr, bytes)) {
            fprintf(stderr, "[Disk] DMA violation @ Addr 0x%llx, Count %u\n",
                    (unsigned long long)dma_addr, (unsigned int)count);
            ok = 0;
        }

        if (!is_valid_lba(vm, lba, count, &disk_off)) {
            fprintf(stderr,
                    "[Disk] LBA out of range @ LBA %llu, Count %u, DiskBytes %llu\n",
                    (unsigned long long)lba, (unsigned int)count,
                    (unsigned long long)vm->disk_size_bytes);
            ok = 0;
        }

        if (ok) {
            if (disk_off > (uint64_t)LONG_MAX) {
                ok = 0;
            } else if (fseek(vm->disk.fp, (long)disk_off, SEEK_SET) != 0) {
                fprintf(stderr, "[Disk] fseek failed: %s\n", strerror(errno));
                ok = 0;
            }
        }

        if (ok) {
            if (bytes > (uint64_t)SIZE_MAX) {
                ok = 0;
            } else if (cmd == DISK_CMD_READ) {
                uint8_t *buf = malloc((size_t)bytes);
                if (!buf) {
                    fprintf(stderr, "[Disk] OOM during READ DMA\n");
                    ok = 0;
                } else {
                    size_t got = fread(buf, 1, (size_t)bytes, vm->disk.fp);
                    if (got != (size_t)bytes) {
                        fprintf(stderr,
                                "[Disk] READ short I/O got=%zu want=%zu\n",
                                got, (size_t)bytes);
                        ok = 0;
                    } else {
                        vm_shared_lock(vm);
                        memcpy(&vm->memory[(size_t)dma_addr], buf,
                               (size_t)bytes);
                        vm_ram_mark_written(vm, (uint32_t)dma_addr,
                                            (size_t)bytes);
                        vm_shared_unlock(vm);
                    }
                    free(buf);
                }
            } else {
                uint8_t *buf = malloc((size_t)bytes);
                if (!buf) {
                    fprintf(stderr, "[Disk] OOM during WRITE DMA\n");
                    ok = 0;
                } else {
                    vm_shared_lock(vm);
                    memcpy(buf, &vm->memory[(size_t)dma_addr], (size_t)bytes);
                    vm_shared_unlock(vm);

                    size_t put = fwrite(buf, 1, (size_t)bytes, vm->disk.fp);
                    if (put != (size_t)bytes) {
                        fprintf(stderr,
                                "[Disk] WRITE short I/O got=%zu want=%zu\n",
                                put, (size_t)bytes);
                        ok = 0;
                    } else if (fflush(vm->disk.fp) != 0) {
                        fprintf(stderr, "[Disk] fflush failed: %s\n",
                                strerror(errno));
                        ok = 0;
                    }
                    free(buf);
                }
            }
        }

        pthread_mutex_lock(&vm->disk.mutex);
        vm->disk.current_cmd = DISK_CMD_NONE;
        vm->disk.status = ok ? DISK_STATUS_FREE : DISK_STATUS_ERROR;
        vm->io[DISK_STATUS] = vm->disk.status;
        pthread_mutex_unlock(&vm->disk.mutex);

        trigger_interrupt(vm, INT_DISK_COMPLETE);
    }
    return NULL;
}
#else
/* Return nonzero when the command completed synchronously. The caller raises
 * its completion IRQ after releasing the disk mutex. */
static int disk_kick_locked(VM *vm) {
    int cmd;
    uint64_t lba;
    uint64_t mem_addr;
    uint32_t count;
    uint64_t bytes = 0u;
    uint64_t disk_off = 0u;
    uint64_t dma_addr = 0u;
    uint8_t *buf = NULL;
    int ok = 1;

    if (!vm->disk.initialized || vm->disk.in_flight ||
        vm->disk.current_cmd == DISK_CMD_NONE || vm->disk.closing) {
        return 0;
    }
    cmd = vm->disk.current_cmd;
    lba = vm->disk.lba;
    mem_addr = vm->disk.mem_addr;
    count = vm->disk.count;

    if (cmd != DISK_CMD_READ && cmd != DISK_CMD_WRITE) {
        fprintf(stderr, "[Disk] Invalid CMD %d\n", cmd);
        ok = 0;
    }
    if (ok && !disk_count_to_bytes(count, &bytes)) {
        fprintf(stderr, "[Disk] Invalid DMA count=%u\n", (unsigned int)count);
        ok = 0;
    }
    if (ok && !vm_iommu_translate_dma_ex(vm, IOMMU_DEV_DISK, mem_addr, bytes,
                                         (cmd == DISK_CMD_READ)
                                             ? IOMMU_DMA_WRITE
                                             : IOMMU_DMA_READ,
                                         &dma_addr)) {
        fprintf(stderr, "[Disk] IOMMU reject iova=0x%llx len=%llu\n",
                (unsigned long long)mem_addr, (unsigned long long)bytes);
        ok = 0;
    }
    if (ok && !is_valid_dma(vm, dma_addr, bytes)) {
        fprintf(stderr, "[Disk] DMA violation @ Addr 0x%llx, Count %u\n",
                (unsigned long long)dma_addr, (unsigned int)count);
        ok = 0;
    }
    if (ok && !is_valid_lba(vm, lba, count, &disk_off)) {
        fprintf(stderr,
                "[Disk] LBA out of range @ LBA %llu, Count %u, DiskBytes %llu\n",
                (unsigned long long)lba, (unsigned int)count,
                (unsigned long long)vm->disk_size_bytes);
        ok = 0;
    }
    if (ok && bytes > (uint64_t)SIZE_MAX) {
        ok = 0;
    }
    if (ok) {
        buf = malloc((size_t)bytes);
        if (!buf) {
            fprintf(stderr, "[Disk] OOM size=%llu\n",
                    (unsigned long long)bytes);
            ok = 0;
        }
    }
    if (ok && cmd == DISK_CMD_WRITE) {
        vm_shared_lock(vm);
        memcpy(buf, &vm->memory[(size_t)dma_addr], (size_t)bytes);
        vm_shared_unlock(vm);
    }
    if (!ok) {
        disk_finish_locked(vm, 0);
        return 1;
    }
    vm->disk.in_flight = 1;
    if (disk_submit_async(vm, cmd, dma_addr, disk_off, bytes, buf) != 0) {
        fprintf(stderr, "[Disk] async submit failed, failing command\n");
        disk_finish_locked(vm, 0);
        return 1;
    }
    return 0;
}
#endif

void disk_init(VM *vm, const char *path) {
    if (!vm || vm->disk.initialized) {
        return;
    }
    pthread_mutex_init(&vm->disk.mutex, NULL);
    pthread_cond_init(&vm->disk.cond_var, NULL);
#if defined(_WIN32)
    vm->disk.fp = fopen(path, "r+b");
    if (!vm->disk.fp) {
        VM_RUNTIME_LOG("[Disk] Creating new image: %s\n", path);
        vm->disk.fp = fopen(path, "w+b");
        if (!vm->disk.fp) {
            perror("fopen");
            pthread_mutex_destroy(&vm->disk.mutex);
            pthread_cond_destroy(&vm->disk.cond_var);
            panic("Cannot create disk image", vm);
            return;
        }
        {
            char zero[4096];
            uint64_t left = DISK_SIZE;
            memset(zero, 0, sizeof(zero));
            while (left > 0) {
                size_t chunk = left > sizeof(zero) ? sizeof(zero) : (size_t)left;
                if (fwrite(zero, 1, chunk, vm->disk.fp) != chunk) {
                    fclose(vm->disk.fp);
                    vm->disk.fp = NULL;
                    pthread_mutex_destroy(&vm->disk.mutex);
                    pthread_cond_destroy(&vm->disk.cond_var);
                    panic("disk image init failed", vm);
                    return;
                }
                left -= chunk;
            }
        }
        fclose(vm->disk.fp);
        vm->disk.fp = fopen(path, "r+b");
        if (!vm->disk.fp) {
            pthread_mutex_destroy(&vm->disk.mutex);
            pthread_cond_destroy(&vm->disk.cond_var);
            panic("Cannot reopen disk image", vm);
            return;
        }
    }
    vm->disk_size_bytes = disk_detect_size_bytes(vm->disk.fp);
#else
    {
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            VM_RUNTIME_LOG("[Disk] Creating new image: %s\n", path);
            fd = open(path, O_RDWR | O_CREAT, 0644);
            if (fd < 0) {
                perror("open");
                pthread_mutex_destroy(&vm->disk.mutex);
                pthread_cond_destroy(&vm->disk.cond_var);
                panic("Cannot create disk image", vm);
                return;
            }
            if (ftruncate(fd, DISK_SIZE) != 0) {
                close(fd);
                pthread_mutex_destroy(&vm->disk.mutex);
                pthread_cond_destroy(&vm->disk.cond_var);
                panic("ftruncate failed", vm);
                return;
            }
        }
        vm->disk.fd = fd;
        vm->disk_size_bytes = disk_detect_size_bytes(fd);
    }
#endif
    vm->disk.lba = 0;
    vm->disk.mem_addr = 0;
    vm->disk.count = 0;
    vm->disk.status = DISK_STATUS_FREE;
    vm->disk.current_cmd = DISK_CMD_NONE;
    vm->disk.in_flight = 0;
    vm->disk.closing = false;
    vm->disk.thread_running = false;
    vm->io[DISK_STATUS] = DISK_STATUS_FREE;
    vm->disk.initialized = true;

#if defined(_WIN32)
    if (pthread_create(&vm->disk.worker_thread, NULL, disk_worker, vm) != 0) {
        vm->disk.thread_running = false;
        pthread_mutex_destroy(&vm->disk.mutex);
        pthread_cond_destroy(&vm->disk.cond_var);
        fclose(vm->disk.fp);
        vm->disk.fp = NULL;
        vm->disk.initialized = false;
        panic("Failed to create disk worker", vm);
        return;
    }
    vm->disk.thread_running = true;
    VM_RUNTIME_LOG("[Disk] Created disk worker thread. Image: %s\n", path);
#else
    VM_RUNTIME_LOG("[Disk] async disk ready. Image: %s backend=%s\n", path,
                   vm->aio ? lamp_async_backend_name(vm->aio) : "none");
#endif
}

void disk_close(VM *vm) {
    if (!vm || !vm->disk.initialized) {
        return;
    }
#if defined(_WIN32)
    pthread_mutex_lock(&vm->disk.mutex);
    vm->disk.thread_running = false;
    pthread_cond_signal(&vm->disk.cond_var);
    pthread_mutex_unlock(&vm->disk.mutex);

    pthread_join(vm->disk.worker_thread, NULL);
    pthread_mutex_destroy(&vm->disk.mutex);
    pthread_cond_destroy(&vm->disk.cond_var);

    if (vm->disk.fp) {
        fclose(vm->disk.fp);
    }
    vm->disk.fp = NULL;
#else
    pthread_mutex_lock(&vm->disk.mutex);
    vm->disk.closing = true;
    while (vm->disk.in_flight) {
        pthread_cond_wait(&vm->disk.cond_var, &vm->disk.mutex);
    }
    pthread_mutex_unlock(&vm->disk.mutex);

    pthread_mutex_destroy(&vm->disk.mutex);
    pthread_cond_destroy(&vm->disk.cond_var);

    if (vm->disk.fd >= 0) {
        close(vm->disk.fd);
    }
    vm->disk.fd = -1;
#endif
    vm->disk.thread_running = false;
    vm->disk.initialized = false;
}

void disk_cmd(VM *vm, const int value) {
    int signal_completion = 0;

    if (!vm || !vm->disk.initialized) {
        return;
    }
    pthread_mutex_lock(&vm->disk.mutex);

    if (vm->disk.status == DISK_STATUS_BUSY || vm->disk.closing) {
        pthread_mutex_unlock(&vm->disk.mutex);
        return;
    }

    if (value != DISK_CMD_READ && value != DISK_CMD_WRITE) {
        vm->disk.current_cmd = DISK_CMD_NONE;
        vm->disk.status = DISK_STATUS_ERROR;
        vm->io[DISK_STATUS] = DISK_STATUS_ERROR;
        signal_completion = 1;
    } else {
        vm->disk.current_cmd = value;
        vm->disk.status = DISK_STATUS_BUSY;
        vm->io[DISK_STATUS] = DISK_STATUS_BUSY;
#if defined(_WIN32)
        pthread_cond_signal(&vm->disk.cond_var);
#else
        signal_completion = disk_kick_locked(vm);
#endif
    }

    pthread_mutex_unlock(&vm->disk.mutex);

    if (signal_completion) {
        trigger_interrupt(vm, INT_DISK_COMPLETE);
    }
}

int disk_read_status(VM *vm) {
    int status;

    if (!vm || !vm->disk.initialized) {
        return DISK_STATUS_ERROR;
    }

    pthread_mutex_lock(&vm->disk.mutex);
    status = (int)vm->disk.status;
    pthread_mutex_unlock(&vm->disk.mutex);
    return status;
}

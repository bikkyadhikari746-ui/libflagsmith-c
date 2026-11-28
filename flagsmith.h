#ifndef LIBFLAGSMITH_H
#define LIBFLAGSMITH_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared memory contract constants */
#define FLAGSMITH_SHM_NAME      "/flagsmith_flags"
#define FLAGSMITH_SHM_MAGIC     0x464C4753U /* "FLGS" */
#define FLAGSMITH_SHM_VERSION   1U

#define FLAGSMITH_MAX_FLAGS     128U
#define FLAGSMITH_MAX_NAME_LEN  64U
#define FLAGSMITH_MAX_VAL_LEN   128U

/* Local override states */
#define FLAGSMITH_OVERRIDE_NONE 0
#define FLAGSMITH_OVERRIDE_ON   1
#define FLAGSMITH_OVERRIDE_OFF  (-1)

typedef struct {
    char name[FLAGSMITH_MAX_NAME_LEN];
    char value[FLAGSMITH_MAX_VAL_LEN];
    bool remote_enabled;
    bool effective_enabled;
    int8_t override_state; /* 0 = none, 1 = forced ON, -1 = forced OFF */
} FlagEntry;

typedef struct {
    uint32_t magic;
    uint32_t version;
    atomic_uint_fast64_t seq;
    atomic_uint_fast64_t last_sync_ts;
    atomic_bool server_reachable;
    uint32_t count;
    FlagEntry entries[FLAGSMITH_MAX_FLAGS];
} FlagsmithShmRegion;

/* Internal process-wide read-only mapping pointer */
static const FlagsmithShmRegion *g_flagsmith_shm = NULL;

/* Cross-architecture spin-wait hint */
static inline void flagsmith_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#else
    atomic_thread_fence(memory_order_seq_cst);
#endif
}

/**
 * Attach to the POSIX shared memory segment maintained by flagsmithd.
 * Returns 0 on success, or -1 on error (with errno set).
 */
static inline int flagsmith_init(void) {
    if (g_flagsmith_shm != NULL) {
        return 0;
    }

    int fd = shm_open(FLAGSMITH_SHM_NAME, O_RDONLY, 0);
    if (fd < 0) {
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(FlagsmithShmRegion)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    void *addr = mmap(NULL, sizeof(FlagsmithShmRegion), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);

    if (addr == MAP_FAILED) {
        return -1;
    }

    const FlagsmithShmRegion *region = (const FlagsmithShmRegion *)addr;
    if (region->magic != FLAGSMITH_SHM_MAGIC || region->version != FLAGSMITH_SHM_VERSION) {
        munmap((void *)addr, sizeof(FlagsmithShmRegion));
        errno = EPROTO;
        return -1;
    }

    g_flagsmith_shm = region;
    return 0;
}

/**
 * Detach from the shared memory region.
 */
static inline void flagsmith_close(void) {
    if (g_flagsmith_shm != NULL) {
        munmap((void *)g_flagsmith_shm, sizeof(FlagsmithShmRegion));
        g_flagsmith_shm = NULL;
    }
}

/**
 * Lock-free, zero-allocation seqlock lookup for boolean feature state.
 * Falls back to `default_val` if uninitialized or if the flag is absent.
 */
static inline bool flagsmith_is_enabled(const char *flag_name, bool default_val) {
    if (g_flagsmith_shm == NULL || flag_name == NULL || flag_name[0] == '\0') {
        return default_val;
    }

    const FlagsmithShmRegion *shm = g_flagsmith_shm;
    bool result = default_val;

    for (;;) {
        uint64_t seq1 = atomic_load_explicit(&shm->seq, memory_order_acquire);
        if ((seq1 & 1ULL) != 0ULL) {
            flagsmith_cpu_relax();
            continue;
        }

        uint32_t count = shm->count;
        if (count > FLAGSMITH_MAX_FLAGS) {
            count = FLAGSMITH_MAX_FLAGS;
        }

        bool found = default_val;
        for (uint32_t i = 0; i < count; ++i) {
            if (strncmp(shm->entries[i].name, flag_name, FLAGSMITH_MAX_NAME_LEN) == 0) {
                found = shm->entries[i].effective_enabled;
                break;
            }
        }

        atomic_thread_fence(memory_order_acquire);
        uint64_t seq2 = atomic_load_explicit(&shm->seq, memory_order_relaxed);
        if (seq1 == seq2) {
            result = found;
            break;
        }
    }

    return result;
}

/**
 * Lock-free, zero-allocation seqlock lookup for remote configuration string value.
 * Copies the NUL-terminated value into `out_buf`.
 * Returns true if the flag exists, false otherwise.
 */
static inline bool flagsmith_get_value(const char *flag_name, char *out_buf, size_t buf_size) {
    if (out_buf != NULL && buf_size > 0) {
        out_buf[0] = '\0';
    }
    if (g_flagsmith_shm == NULL || flag_name == NULL || flag_name[0] == '\0' ||
        out_buf == NULL || buf_size == 0) {
        return false;
    }

    const FlagsmithShmRegion *shm = g_flagsmith_shm;
    char local_copy[FLAGSMITH_MAX_VAL_LEN];
    bool exists = false;

    for (;;) {
        uint64_t seq1 = atomic_load_explicit(&shm->seq, memory_order_acquire);
        if ((seq1 & 1ULL) != 0ULL) {
            flagsmith_cpu_relax();
            continue;
        }

        uint32_t count = shm->count;
        if (count > FLAGSMITH_MAX_FLAGS) {
            count = FLAGSMITH_MAX_FLAGS;
        }

        bool found = false;
        local_copy[0] = '\0';

        for (uint32_t i = 0; i < count; ++i) {
            if (strncmp(shm->entries[i].name, flag_name, FLAGSMITH_MAX_NAME_LEN) == 0) {
                memcpy(local_copy, shm->entries[i].value, FLAGSMITH_MAX_VAL_LEN);
                local_copy[FLAGSMITH_MAX_VAL_LEN - 1] = '\0';
                found = true;
                break;
            }
        }

        atomic_thread_fence(memory_order_acquire);
        uint64_t seq2 = atomic_load_explicit(&shm->seq, memory_order_relaxed);
        if (seq1 == seq2) {
            exists = found;
            break;
        }
    }

    if (exists) {
        size_t copy_len = strnlen(local_copy, FLAGSMITH_MAX_VAL_LEN - 1);
        if (copy_len >= buf_size) {
            copy_len = buf_size - 1;
        }
        memcpy(out_buf, local_copy, copy_len);
        out_buf[copy_len] = '\0';
    }

    return exists;
}

/**
 * Returns the Unix epoch timestamp (seconds) of the last successful sync with Flagsmith.
 */
static inline uint64_t flagsmith_last_sync_epoch(void) {
    if (g_flagsmith_shm == NULL) {
        return 0ULL;
    }
    return atomic_load_explicit(&g_flagsmith_shm->last_sync_ts, memory_order_acquire);
}

/**
 * Returns true if the sidecar daemon reached the Flagsmith API on its last poll.
 */
static inline bool flagsmith_is_server_reachable(void) {
    if (g_flagsmith_shm == NULL) {
        return false;
    }
    return atomic_load_explicit(&g_flagsmith_shm->server_reachable, memory_order_acquire);
}

#ifdef __cplusplus
}
#endif

#endif /* LIBFLAGSMITH_H */

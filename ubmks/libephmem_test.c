#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <libephmem.h>

/*
 * Size of each copy into/out of ephemeral memory. Large enough that glibc's
 * memcpy uses rep movsb on CPUs with ERMS (its threshold is at most 8KB),
 * which is what the RocksDB secondary cache does for multi-KB blocks.
 */
#define COPY_SIZE (16 * 1024)

/*
 * How to copy data in and out of ephemeral memory while waiting for a
 * revocation.
 * - MODE_MEMCPY: libephmem_get()/libephmem_put(), i.e., glibc memcpy, the
 *   same path the RocksDB secondary cache uses.
 * - MODE_REP: rep movsb, which always performs many accesses per instruction.
 * - MODE_SCALAR: one 8-byte volatile access per instruction.
 */
enum copy_mode {
    MODE_MEMCPY,
    MODE_REP,
    MODE_SCALAR,
};

struct copy_args {
    char *buf;
    size_t offset;
    enum copy_mode mode;
};

void fill_eph_mem(void *ptr, size_t size, void *) {
    int *int_ptr = (int *)ptr;
    size_t num_ints = size / sizeof(int);

    for (size_t i = 0; i < num_ints; i++) {
        int_ptr[i] = (int)i;
    }
}

void eph_sum(void *ptr, size_t size, void *arg) {
    int *int_ptr = (int *)ptr;
    size_t num_ints = size / sizeof(int);
    long *sum = (long *)arg;

    *sum = 0;
    for (size_t i = 0; i < num_ints; i++) {
        *sum += int_ptr[i];
    }
}

static void rep_movsb(void *dst, const void *src, size_t n) {
    asm volatile("rep movsb"
                 : "+D"(dst), "+S"(src), "+c"(n)
                 :
                 : "memory");
}

static void scalar_copy(void *dst, const void *src, size_t n) {
    volatile uint64_t *d = (volatile uint64_t *)dst;
    const volatile uint64_t *s = (const volatile uint64_t *)src;

    for (size_t i = 0; i < n / sizeof(uint64_t); i++) {
        d[i] = s[i];
    }
}

/* Read a block out of ephemeral memory, then write it back unchanged. */
void copy_block(void *ptr, size_t, void *arg) {
    struct copy_args *args = (struct copy_args *)arg;
    char *eph = (char *)ptr + args->offset;

    if (args->mode == MODE_REP) {
        rep_movsb(args->buf, eph, COPY_SIZE);
        rep_movsb(eph, args->buf, COPY_SIZE);
    } else {
        scalar_copy(args->buf, eph, COPY_SIZE);
        scalar_copy(eph, args->buf, COPY_SIZE);
    }
}

/*
 * Continuously copy blocks in and out of ephemeral memory, cycling through the
 * whole allocation, so that accesses are in flight when the memory is revoked.
 * Stops after wait_time seconds, or never if wait_time is 0.
 * Returns 0 if the time ran out, 1 if the memory was revoked, and -1 on error.
 */
static int copy_until_revoked(struct libephmem_handle *handle,
                              enum copy_mode mode, unsigned int wait_time) {
    size_t size = libephmem_size(handle);
    time_t end = time(NULL) + wait_time;
    unsigned long copies = 0;
    size_t offset = 0;
    char *buf;
    int ret = 0;

    buf = malloc(COPY_SIZE);
    if (buf == NULL) {
        fprintf(stderr, "Failed to allocate copy buffer\n");
        return -1;
    }

    while (wait_time == 0 || time(NULL) < end) {
        if (mode == MODE_MEMCPY) {
            ret = libephmem_get(handle, buf, offset, COPY_SIZE);
            if (ret == 0) {
                ret = libephmem_put(buf, handle, offset, COPY_SIZE);
            }
        } else {
            struct copy_args args = {buf, offset, mode};
            ret = libephmem_attempt(handle, copy_block, &args);
        }
        if (ret) {
            break;
        }

        copies++;
        offset += COPY_SIZE;
        if (offset + COPY_SIZE > size) {
            offset = 0;
        }
    }

    if (ret == 1) {
        printf("Ephemeral memory revoked after %lu copies (offset %zu)\n",
               copies, offset);
    } else if (ret == 0) {
        printf("Finished %lu copies without a revocation\n", copies);
    } else {
        fprintf(stderr, "Copying failed: %d\n", ret);
    }

    free(buf);
    return ret;
}

void eph_mem_granted_callback(void *arg, size_t size) {
    atomic_fetch_add((atomic_size_t *)arg, size);
}

int main(int argc, char **argv) {
    size_t request_size = LIBEPHMEM_RESERVATION_GRANULARITY;
    int alloc_size = 256 * 1024 * 1024; // 256 MB
    struct libephmem_handle *handle;
    atomic_size_t eph_mem_granted = 0;
    enum copy_mode mode = MODE_MEMCPY;
    int ret;
    int exit_code = 1;
    long sum;
    unsigned int wait_time = 0;

    if (argc > 4) {
        fprintf(stderr, "Usage: %s [request size in GB] [copy time (s), 0 = until revoked]"
                " [memcpy|rep|scalar]\n", argv[0]);
        return 1;
    }

    if (argc >= 2) {
        request_size = (size_t)atoll(argv[1]) * 1024 * 1024 * 1024;
        if (request_size == 0) {
            fprintf(stderr, "Invalid request size: %s\n", argv[1]);
            return 1;
        }
    }
    if (argc >= 3) {
        int wait_arg = atoi(argv[2]);
        if (wait_arg < 0) {
            fprintf(stderr, "Invalid wait time: %s\n", argv[2]);
            return 1;
        }
        wait_time = (unsigned int)wait_arg;
    }
    if (argc == 4) {
        if (strcmp(argv[3], "memcpy") == 0) {
            mode = MODE_MEMCPY;
        } else if (strcmp(argv[3], "rep") == 0) {
            mode = MODE_REP;
        } else if (strcmp(argv[3], "scalar") == 0) {
            mode = MODE_SCALAR;
        } else {
            fprintf(stderr, "Invalid copy mode: %s\n", argv[3]);
            return 1;
        }
    }

    libephmem_register_callback(eph_mem_granted_callback, &eph_mem_granted);

    if (libephmem_request(request_size)) {
        fprintf(stderr, "Failed to request ephemeral memory\n");
        goto out;
    }

    // One second should be plenty of time to be given ephemeral memory.
    // If we don't get it by then, something is wrong.
    sleep(1);
    if (atomic_load(&eph_mem_granted) < request_size) {
        fprintf(stderr, "Failed to reserve ephemeral memory\n");
        goto out;
    }

    printf("Reserved %zu bytes of ephemeral memory\n", atomic_load(&eph_mem_granted));

    handle = libephmem_alloc(alloc_size);
    if (handle == NULL) {
        fprintf(stderr, "Failed to allocate ephemeral memory\n");
        goto out;
    }

    printf("Allocated %zu bytes of ephemeral memory\n", libephmem_size(handle));
    printf("Writing to ephemeral memory...\n");

    ret = libephmem_attempt(handle, fill_eph_mem, NULL);
    if (ret) {
        fprintf(stderr, "Writing to ephemeral memory failed: %d\n", ret);
        goto out;
    }

    if (wait_time == 0) {
        printf("Copying %d byte blocks until ephemeral memory is revoked...\n",
               COPY_SIZE);
    } else {
        printf("Copying %d byte blocks for %u seconds...\n", COPY_SIZE, wait_time);
    }

    ret = copy_until_revoked(handle, mode, wait_time);
    if (ret == 1) {
        // A revocation is the expected outcome, not a failure.
        libephmem_free(handle);
        exit_code = 0;
        goto out;
    } else if (ret) {
        goto out;
    }

    printf("Reading from ephemeral memory...\n");

    ret = libephmem_attempt(handle, eph_sum, &sum);
    if (ret) {
        fprintf(stderr, "Reading from ephemeral memory failed: %d\n", ret);
        goto out;
    }
    printf("Sum of integers in ephemeral memory: %ld\n", sum);

    libephmem_free(handle);
    exit_code = 0;

out:
    // eph_mem_granted lives on this stack frame, so stop grants from
    // reaching it before returning.
    libephmem_register_callback(NULL, NULL);
    return exit_code;
}

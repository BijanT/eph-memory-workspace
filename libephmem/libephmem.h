#ifndef _LIBEPHMEM_H_
#define _LIBEPHMEM_H_

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
#include <type_traits>
extern "C" {
#endif

/*
 * The granularity, in bytes, of ephemeral memory reservations
 */
static const size_t LIBEPHMEM_RESERVATION_GRANULARITY = 256 * 1024 * 1024; /* 256 MiB */

/*
 * Opaque declaration of the private libephmem_handle structure.
 * Applications use pointers to libephmem_handle as a handle to their ephemeral
 * memory allocations.
 */
struct libephmem_handle;

/*
 * Gets the size of the ephemeral memory allocation associated with the specified handle.
 * @param handle: A pointer to a struct libephmem_handle representing the
 * ephemeral memory allocation.
 * @return: The size of the ephemeral memory allocation in bytes.
 */
size_t libephmem_size(struct libephmem_handle *handle);

typedef void (*libephmem_callback_fn)(void *arg, size_t size);
/*
 * Registers a callback function to be called when ephemeral memory is granted.
 * The callback is called in the internal thread that processes granted
 * ephemeral memory from ephemerald and should return relatively quickly.
 * Calling this function inside of the callback will result in a deadlock.
 * @param callback: A function pointer to the user-provided callback function.
 * @param arg: A pointer to user-provided data that will be passed to the callback function.
 */
void libephmem_register_callback(libephmem_callback_fn callback, void *arg);

/*
 * Increases the amount of ephemeral memory requested by this process to
 * the specified amount. If that amount is less than the current request size,
 * an error will be returned and no message will be sent to the orchestrator.
 * @param amount: The amount of ephemeral memory to request in bytes, rounded
 * up to the nearest multiple of LIBEPHMEM_RESERVATION_GRANULARITY.
 * @return 0 on success, -EINVAL on invalid arguments, -errno on other failures.
 */
int libephmem_request(size_t amount);

/*
 * Lowers the total amount of ephemeral memory requested by this process to
 * the specified amount. If that amount is greater than the current request
 * size, an error will be returned and no message will be sent to the
 * orchestrator.
 * @param amount: The amount of ephemeral memory to request in bytes, rounded
 * up to the nearest multiple of LIBEPHMEM_RESERVATION_GRANULARITY.
 * @return 0 on success, -EINVAL on invalid arguments, -errno on other failures.
 */
int libephmem_release(size_t amount);

/*
 * Allocates ephemeral memory of the specified size.
 * @param size: The size of the ephemeral memory allocation in bytes. Must be a
 * multiple of the page size.
 * @return: A pointer to a struct libephmem_handle representing the ephemeral
 * memory allocation, or NULL if the allocation fails.
 */
struct libephmem_handle *libephmem_alloc(size_t size);
/*
 * Allocates count ephemeral memory handles of size bytes each, all backed by a
 * single file. Each handle can be used and freed independently of the others.
 * @param size: The size of each ephemeral memory allocation in bytes. Must be
 * a multiple of the page size.
 * @param count: The number of handles to allocate.
 * @param handles: An array of at least count entries. The first N entries are
 * set to the new handles, where N is the return value. The rest are untouched.
 * @return: The number of handles allocated, which is less than count if
 * allocation failed part way through. -EINVAL on invalid arguments, -errno on
 * other errors.
 */
ssize_t libephmem_alloc_multi(size_t size, size_t count, struct libephmem_handle **handles);
/*
 * Frees the ephemeral memory allocation associated with the specified handle.
 * Calling this while the handle is in an attempt context will result in
 * undefined behavior.
 * @param handle: A pointer to a struct libephmem_handle representing the
 * ephemeral memory allocation to be freed.
 */
void libephmem_free(struct libephmem_handle *handle);

/*
 * Copies data from main memory into ephemeral memory. The contents of dst is
 * indeterminate if the ephemeral memory was revoked mid copy.
 * @param src: A pointer to the source data in main memory.
 * @param dst: A pointer to the destination ephemeral memory handle.
 * @param offset: The offset in bytes from the start of the ephemeral memory
 * allocation to begin copying data to.
 * @param len: The number of bytes to copy from src to dst.
 * @return: 0 on success, 1 if the memory was revoked, or -1 on invalid
 * arguments.
 */
int libephmem_put(const void *src, struct libephmem_handle *dst, size_t offset,
	size_t len);
/*
 * Copies data from ephemeral memory into main memory. The contents of dst is
 * indeterminate if the ephemeral memory was revoked mid copy.
 * @param src: A pointer to the source ephemeral memory handle.
 * @param dst: A pointer to the destination main memory.
 * @param offset: The offset in bytes from the start of the ephemeral memory
 * allocation to begin copying data from.
 * @param len: The number of bytes to copy from src to dst.
 * @return: 0 on success, 1 if the memory was revoked, or -1 on invalid
 * arguments.
 */
int libephmem_get(struct libephmem_handle *src, void *dst, size_t offset,
	size_t len);


typedef void (*libephmem_attempt_fn)(void *ptr, size_t size, void *arg);
/*
 * Enters the attempt context for the given handle and runs fn with the raw
 * pointer to the ephemeral memory, the size of the ephemeral memory, and arg.
 * Because the ephemeral memory may be revoked at any time, fn must not take
 * any locks, make changes to global state that can lead to inconsistencies,
 * and be idempotent.
 * Currently can only enter the attempt context of one
 * handle per thread at a time.
 * If ephemeral memory is revoked while in the attempt context, this function
 * will return 1.
 * @param handle: A pointer to a struct libephmem_handle representing the
 * ephemeral memory allocation.
 * @param fn: A function pointer to the user-provided function to be executed
 * within the attempt context.
 * @param arg: A pointer to user-provided data to be passed to fn.
 * @return: 0 if the attempt context has been entered, -1 if already in attempt
 * context or invalid arguments, or 1 if the ephemeral memory was revoked.
 */
int libephmem_attempt(struct libephmem_handle *handle, libephmem_attempt_fn fn,
	void *arg);

#ifdef __cplusplus
} /* extern "C" */

template <typename F>
int libephmem_attempt(struct libephmem_handle *handle, F fn) {
	static_assert(std::is_invocable_v<F, void *, size_t>,
		"fn must be callable with (void*, size_t)");
	libephmem_attempt_fn trampoline = [](void *ptr, size_t size, void *arg) {
		F *fn_tramp = static_cast<F *>(arg);
		(*fn_tramp)(ptr, size);
	};
	return libephmem_attempt(handle, trampoline, &fn);
}
#endif

#endif /* _LIBEPHMEM_H_ */
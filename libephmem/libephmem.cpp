#include <atomic>
#include <climits>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <poll.h>
#include <unistd.h>

#include "json.hpp"
#include "libephmem.h"

using json = nlohmann::json;

static std::once_flag libephmem_initialized;
static const ssize_t MAX_JSON_BUF = 1024;
static const char *EPHMFS_DIR_ENV_VAR = "EPHMFS_DIR";
static const char *EPHEMERALD_SOCK_ENV_VAR = "EPHEMERALD_PATH";
static std::string libephmfs_ephmfs_dir = "/mnt/ephmfs";
static std::string libephmfs_ephemerald_sock = "/run/ephemerald.sock";
static libephmem_callback_fn libephmem_callback = nullptr;
static void * libephmem_callback_arg = nullptr;
static int ephemerald_sock_fd = -1;
static int ephmem_pkey = -1;
static std::mutex ephmem_mutex;
static std::mutex callback_mutex;
static bool libephmem_setup_succeeded = false;
static size_t libephmem_requested_size = 0;

// Definitions for the wire protocol between libephmem and ephemerald
static const char *EPHEMERALD_JSON_FUNC_KEY = "function";
static const char *EPHEMERALD_JSON_SIZE_KEY = "size";

enum EphemeraldFunction {
	EPHEMERALD_FUNC_REQUEST = 0,
	EPHEMERALD_FUNC_GRANT = 1,
	EPHEMERALD_FUNC_MAX,
};

static const char *EphemeralFuncStrings[] = {
	"eph-mem-request",
	"eph-mem-grant",
};

struct libephmem_file {
	int fd;
	std::atomic<bool> revoked;
	libephmem_file(int fd) : fd(fd), revoked(false) {}
	~libephmem_file() { close(fd); }
};

struct libephmem_mapping {
	int fd;
	size_t size;
	void *ptr;
};

struct libephmem_handle {
	void *ptr;
	size_t size;
	off_t file_offset;
	std::shared_ptr<struct libephmem_file> file;
};

struct libephmem_attempt_context {
	sigjmp_buf env;
	struct libephmem_handle *handle;
	volatile sig_atomic_t in_attempt;
};
static thread_local struct libephmem_attempt_context cur_attempt_context;

static bool libephmem_using_pkey() {
	return ephmem_pkey != -1;
}

static bool addr_in_range(void *addr, struct libephmem_handle *handle) {
	uintptr_t addr_int = reinterpret_cast<uintptr_t>(addr);
	uintptr_t handle_start = reinterpret_cast<uintptr_t>(handle->ptr);
	return addr_int >= handle_start && addr_int < (handle_start + handle->size);
}

static void libephmem_sig_handler(int signum, siginfo_t *info, void *) {
	bool in_attempt = cur_attempt_context.in_attempt;
	bool sync_sigbus = info->si_code == BUS_MCEERR_AR
		|| info->si_code == BUS_ADRERR || info->si_code == BUS_OBJERR;

	/* Recoverable SIGBUS in attempt context. Jump to the recovery address */
	if (in_attempt && sync_sigbus && addr_in_range(info->si_addr, cur_attempt_context.handle)) {
		siglongjmp(cur_attempt_context.env, 1);
	}

	/* We can't handle the signal. Perform the default action. */
	signal(signum, SIG_DFL);
	return;
}

static int connect_to_ephemerald(char *path) {
	int sock_fd;
	struct sockaddr_un addr;

	if (strlen(path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "Socket path is too long: %s\n", path);
		return -1;
	}

	sock_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (sock_fd == -1) {
		perror("Failed to create socket");
		return -1;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	addr.sun_path[sizeof(addr.sun_path) - 1] = '\0';

	if (connect(sock_fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
		perror("Failed to connect to ephemerald");
		close(sock_fd);
		return -1;
	}

	return sock_fd;
}

size_t libephmem_size(struct libephmem_handle *handle) {
	return handle->size;
}

static int libephmem_send(int sock, std::string &req) {
	ssize_t bytes_to_send = req.size();
	ssize_t total_bytes_sent = 0;
	int ret;

	while (bytes_to_send) {
		ssize_t bytes_sent = send(sock, &req.c_str()[total_bytes_sent],
					  bytes_to_send, MSG_NOSIGNAL);
		if (bytes_sent == -1) {
			if (errno == EINTR) {
				continue; // Interrupted by signal, retry
			}
			ret = -errno;
			perror("Failed to send request to ephemerald");
			return ret;
		}
		bytes_to_send -= bytes_sent;
		total_bytes_sent += bytes_sent;
	}
	return 0;
}

static int libephmem_recv(int sock, int timeout_ms, std::string &buf) {
	struct pollfd pfd;
	char chunk[MAX_JSON_BUF];

	pfd.fd = sock;
	pfd.events = POLLIN;

	while (buf.size() < MAX_JSON_BUF) {
		int poll_result = poll(&pfd, 1, timeout_ms);
		if (poll_result == -1) {
			if (errno == EINTR) {
				continue; // Interrupted by signal, retry
			}
			perror("Failed to poll socket");
			return -1;
		} else if (poll_result == 0) {
			fprintf(stderr, "Timeout while waiting for response from ephemerald\n");
			return -1;
		}

		if (!(pfd.revents & POLLIN)) {
			fprintf(stderr, "Unexpected poll event: %d\n", pfd.revents);
			return -1;
		}

		ssize_t n = recv(sock, chunk, sizeof(chunk), MSG_NOSIGNAL);
		if (n == -1) {
			// This shouldn't happen since we polled for
			// readability, but handle it just in case.
			if (errno == EINTR) {
				continue; // Interrupted by signal, retry
			}
			perror("Failed to receive response from ephemerald");
			return -1;
		} else if (n == 0) {
			fprintf(stderr, "Connection closed by ephemerald\n");
			return -1;
		}
		size_t bytes_received = static_cast<size_t>(n);
		buf.append(chunk, bytes_received);

		for (size_t i = 0; i < bytes_received; i++) {
			if (chunk[i] == '\n') {
				return 0;
			}
		}
	}

	fprintf(stderr, "Buffer overflow while receiving response from ephemerald\n");
	return -1;
}

static void libephmem_handle_message(std::string msg) {
	// Process the response from ephemerald.
	json response = json::parse(msg, nullptr, false);
	if (response.is_discarded()) {
		fprintf(stderr, "Failed to parse response from ephemerald\n");
		return;
	}

	auto func_it = response.find(EPHEMERALD_JSON_FUNC_KEY);
	auto size_it = response.find(EPHEMERALD_JSON_SIZE_KEY);
	if (func_it == response.end() || size_it == response.end()) {
		fprintf(stderr, "Invalid message from ephemerald: missing required keys\n");
	} else if (!func_it->is_string()) {
		fprintf(stderr, "Invalid message from ephemerald: %s is not a string\n",
			EPHEMERALD_JSON_FUNC_KEY);
	} else if (!size_it->is_number_unsigned()) {
		fprintf(stderr, "Invalid message from ephemerald: %s is not an unsigned number\n",
			EPHEMERALD_JSON_SIZE_KEY);
	} else if (func_it->get<std::string>() != EphemeralFuncStrings[EPHEMERALD_FUNC_GRANT]) {
		fprintf(stderr, "Invalid message from ephemerald: unexpected function value %s\n",
			func_it->get<std::string>().c_str());
	} else {
		// Valid grant message from ephemerald. Pass it on via the callback.
		std::lock_guard<std::mutex> lock(callback_mutex);
		if (libephmem_callback != nullptr) {
			libephmem_callback(libephmem_callback_arg, size_it->get<size_t>());
		} else {
			fprintf(stderr, "libephmem_read_thread: No callback registered for grant message\n");
		}
	}
}

static void libephmem_read_thread(int sock_fd) {
	std::string buffer;

	while (true) {
		// Wait for a message from ephemerald
		int result = libephmem_recv(sock_fd, -1, buffer);
		if (result == -1) {
			fprintf(stderr, "libephmem_read_thread: Failed to receive message from ephemerald\n");
			break;
		}

		// recv may return multiple messages in the buffer, so handle each of them
		size_t pos;
		while ((pos = buffer.find('\n')) != std::string::npos) {
			std::string msg = buffer.substr(0, pos);
			buffer.erase(0, pos + 1);
			libephmem_handle_message(msg);
		}
		// There may be partial messages remaining in the buffer. We
		// will handle them in the next iteration of the loop.
	}

	// We are no longer reading from ephemerald, so invalidate the fd
	std::lock_guard<std::mutex> lock(ephmem_mutex);
	close(sock_fd);
	ephemerald_sock_fd = -1;
	fprintf(stderr, "libephmem_read_thread: Exiting\n");
}

static void libephmem_init() {
	char *ephmfs_dir;
	char *ephemerald_sock;
	struct sigaction sa = {};

	ephmfs_dir = std::getenv(EPHMFS_DIR_ENV_VAR);
	if (ephmfs_dir != nullptr) {
		libephmfs_ephmfs_dir = std::string(ephmfs_dir);
	}

	ephemerald_sock = std::getenv(EPHEMERALD_SOCK_ENV_VAR);
	if (ephemerald_sock != nullptr) {
		libephmfs_ephemerald_sock = std::string(ephemerald_sock);
	}

	ephemerald_sock_fd = connect_to_ephemerald(libephmfs_ephemerald_sock.data());
	if (ephemerald_sock_fd == -1) {
		return;
	}

	sa.sa_sigaction = libephmem_sig_handler;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGBUS, &sa, nullptr) == -1) {
		perror("Failed to install signal handler");
		goto cleanup;
	}

	/*
	 * Failure means either the CPU does not support protection keys or for
	 * some other reason, this process has run out. I don't think that's
	 * reason enough to fail, but we should at least print something to let
	 * the user know.
	 */
	ephmem_pkey = pkey_alloc(0, PKEY_DISABLE_ACCESS);
	if (ephmem_pkey == -1) {
		perror("Failed to allocate protection key for ephemeral memory");
		fprintf(stderr, "Proceeding without protection keys. Ephemeral memory"
			" will be accessible outside of attempt contexts.\n");
	}

	try {
		std::thread read_thread(libephmem_read_thread, ephemerald_sock_fd);
		read_thread.detach();
	} catch (const std::system_error &e) {
		fprintf(stderr, "libephmem_init: Exception occurred: %s\n", e.what());
		goto cleanup;
	}

	libephmem_setup_succeeded = true;
	return;
cleanup:
	if (ephemerald_sock_fd != -1) {
		close(ephemerald_sock_fd);
		ephemerald_sock_fd = -1;
	}
	if (ephmem_pkey != -1) {
		pkey_free(ephmem_pkey);
		ephmem_pkey = -1;
	}
}


void libephmem_register_callback(libephmem_callback_fn callback, void *arg) {
	std::lock_guard<std::mutex> cb_lock(callback_mutex);
	std::lock_guard<std::mutex> lock(ephmem_mutex);
	libephmem_callback = callback;
	libephmem_callback_arg = arg;
}

static int libephmem_change_request(size_t amount, bool increase) {
	int ret;
	const char *func_name;
	std::call_once(libephmem_initialized, libephmem_init);

	if (increase)
		func_name = "libephmem_request";
	else
		func_name = "libephmem_release";

	if (!libephmem_setup_succeeded) {
		fprintf(stderr, "%s: Initialization failed\n", func_name);
		return -EINVAL;
	}

	// Round up the amount to the nearest multiple of LIBEPHMEM_RESERVATION_GRANULARITY
	// But first, check for overflow
	size_t granularity_mask = LIBEPHMEM_RESERVATION_GRANULARITY - 1;
	if (amount > SIZE_MAX - granularity_mask) {
		fprintf(stderr, "%s: Amount too large, would overflow\n", func_name);
		return -EINVAL;
	}
	amount = (amount + granularity_mask) & ~granularity_mask;

	std::lock_guard<std::mutex> lock(ephmem_mutex);
	// Check under ephmem_mutex, not callback_mutex, so this can be called
	// from within the callback.
	if (libephmem_callback == nullptr) {
		fprintf(stderr, "%s: No callback registered\n", func_name);
		return -EINVAL;
	}
	if (ephemerald_sock_fd == -1) {
		fprintf(stderr, "%s: Not connected to ephemerald\n", func_name);
		return -ENOTCONN;
	}

	if (increase && amount < libephmem_requested_size) {
		fprintf(stderr, "%s: Candidate request amount %zu is less than already requested amount %zu\n",
			func_name, amount, libephmem_requested_size);
		return -EINVAL;
	} else if (!increase && amount > libephmem_requested_size) {
		fprintf(stderr, "%s: Candidate request amount %zu is greater than already requested amount %zu\n",
			func_name, amount, libephmem_requested_size);
		return -EINVAL;
	}

	// Ask ephemerald to reserve ephemeral memory for this process.
	json request = {
		{EPHEMERALD_JSON_FUNC_KEY, EphemeralFuncStrings[EPHEMERALD_FUNC_REQUEST]},
		{EPHEMERALD_JSON_SIZE_KEY, amount}
	};

	std::string request_str = request.dump();
	// Messages are newline delimited
	request_str.push_back('\n');

	ret = libephmem_send(ephemerald_sock_fd, request_str);
	if (ret < 0) {
		// Consider the connection dead
		shutdown(ephemerald_sock_fd, SHUT_RDWR);
		ephemerald_sock_fd = -1;
		return ret;
	}

	// Only update the granted size after successfully sending the request
	libephmem_requested_size = amount;

	return 0;
}

int libephmem_request(size_t amount) {
	return libephmem_change_request(amount, true);
}

int libephmem_release(size_t amount) {
	return libephmem_change_request(amount, false);
}

/*
 * Creates a file of the given size in EphMFS and maps it. On failure, returns
 * std::nullopt and sets *err to -errno.
 */
static std::optional<struct libephmem_mapping> libephmem_create_file(size_t size, int *err) {
	int fd;
	void *ptr;
	int open_flags = O_RDWR | O_EXCL | O_TMPFILE;

	fd = open(libephmfs_ephmfs_dir.c_str(), open_flags, 0600);
	if (fd == -1) {
		*err = -errno;
		perror("Failed to create temporary file in EphMFS");
		return std::nullopt;
	}

	if (ftruncate(fd, size)) {
		*err = -errno;
		perror("Failed to truncate file!\n");
		close(fd);
		return std::nullopt;
	}

	ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (ptr == MAP_FAILED) {
		*err = -errno;
		perror("mmap failed");
		close(fd);
		return std::nullopt;
	}

	if (libephmem_using_pkey()) {
		int ret = pkey_mprotect(ptr, size, PROT_READ | PROT_WRITE,
			ephmem_pkey);
		if (ret == -1) {
			*err = -errno;
			perror("pkey_mprotect failed");
			munmap(ptr, size);
			close(fd);
			return std::nullopt;
		}
	}

	return libephmem_mapping{fd, size, ptr};
}

ssize_t libephmem_alloc_multi(size_t size, size_t count, struct libephmem_handle **handles) {
	size_t num_allocated;
	int err = 0;

	std::call_once(libephmem_initialized, libephmem_init);
	if (!libephmem_setup_succeeded) {
		fprintf(stderr, "libephmem_alloc_multi: Initialization failed\n");
		return -EINVAL;
	}
	if (size == 0 || count == 0 || count > SSIZE_MAX || handles == nullptr) {
		fprintf(stderr, "libephmem_alloc_multi: Invalid arguments\n");
		return -EINVAL;
	}
	if (size % sysconf(_SC_PAGESIZE) != 0) {
		fprintf(stderr, "libephmem_alloc_multi: size must be a multiple of the page size\n");
		return -EINVAL;
	}
	if (count > SIZE_MAX / size) {
		fprintf(stderr, "libephmem_alloc_multi: size * count would overflow\n");
		return -EINVAL;
	}

	/* One file and one mapping back every handle */
	std::optional<struct libephmem_mapping> mapping = libephmem_create_file(size * count, &err);
	if (!mapping) {
		return err;
	}
	std::shared_ptr<struct libephmem_file> file(new (std::nothrow) libephmem_file{mapping->fd});
	if (file == nullptr) {
		munmap(mapping->ptr, mapping->size);
		close(mapping->fd);
		return -ENOMEM;
	}

	for (num_allocated = 0; num_allocated < count; num_allocated++) {
		struct libephmem_handle *handle = new (std::nothrow) struct libephmem_handle();
		if (handle == nullptr) {
			break;
		}
		handle->ptr = static_cast<char *>(mapping->ptr) + num_allocated * size;
		handle->size = size;
		handle->file_offset = num_allocated * size;
		handle->file = file;
		handles[num_allocated] = handle;
	}

	/*
	 * Unmap the part of the mapping that no handle covers. The fd is closed
	 * when the last handle is freed, or when `file` goes out of scope if there
	 * are none.
	 */
	if (num_allocated < count) {
		munmap(static_cast<char *>(mapping->ptr) + num_allocated * size,
		       (count - num_allocated) * size);
	}

	if (num_allocated == 0) {
		return -ENOMEM;
	}
	return num_allocated;
}

/*
 * We return a raw pointer here instead of a unique_ptr to be more generic for
 * different programming languages.
 * The pointer will be freed by libephmem_free() when the user is done with it.
 */
struct libephmem_handle *libephmem_alloc(size_t size) {
	struct libephmem_handle *handle;

	if (libephmem_alloc_multi(size, 1, &handle) != 1) {
		return nullptr;
	}
	return handle;
}

void libephmem_free(struct libephmem_handle *handle) {
	if (handle == nullptr) {
		return;
	}

	if (fallocate(handle->file->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
		      handle->file_offset, handle->size)) {
		perror("libephmem_free: Failed to punch hole in EphMFS file");
	}
	munmap(handle->ptr, handle->size);

	/* The file is closed when the last handle that references it is deleted */
	delete handle;
}

int libephmem_attempt(struct libephmem_handle *handle, libephmem_attempt_fn fn,
		      void *args) {
	bool using_pkeys;

	if (handle == nullptr || fn == nullptr) {
		fprintf(stderr, "libephmem_attempt: NULL handle or function pointer\n");
		return -1;
	}
	if (cur_attempt_context.in_attempt) {
		fprintf(stderr, "libephmem_attempt: Already in attempt context\n");
		return -1;
	}
	if (handle->file->revoked.load(std::memory_order_relaxed)) {
		/*
		 * The ephemeral memory has been revoked. No need to print to
		 * stderr, since this is not out of the ordinary.
		 */
		return 1;
	}

	using_pkeys = libephmem_using_pkey();
	if (using_pkeys) {
		if (pkey_set(ephmem_pkey, 0) == -1) {
			perror("Failed to enable access to ephemeral memory");
			return -1;
		}
	}

	if (!sigsetjmp(cur_attempt_context.env, 1)) {
		cur_attempt_context.handle = handle;
		cur_attempt_context.in_attempt = 1;

		fn(handle->ptr, handle->size, args);

		cur_attempt_context.in_attempt = 0;
		if (using_pkeys) {
			if (pkey_set(ephmem_pkey, PKEY_DISABLE_ACCESS) == -1) {
				perror("Failed to disable access to ephemeral memory");
				return -1;
			}
		}
		return 0;
	}

	/* The attempt failed */
	cur_attempt_context.in_attempt = 0;
	handle->file->revoked.store(true, std::memory_order_relaxed);
	if (using_pkeys) {
		if (pkey_set(ephmem_pkey, PKEY_DISABLE_ACCESS) == -1) {
			perror("Failed to disable access to ephemeral memory");
			return -1;
		}
	}
	return 1;
}

int libephmem_put(const void *src, struct libephmem_handle *dst, size_t offset,
		  size_t len) {
	if (offset > dst->size || len > dst->size - offset) {
		fprintf(stderr, "libephmem_put: Attempt to write beyond allocated memory\n");
		return -1;
	}

	return libephmem_attempt(dst, [&offset, &src, &len](void *dst_ptr, size_t) {
		memcpy(static_cast<char *>(dst_ptr) + offset, src, len);
	});
}

int libephmem_get(struct libephmem_handle *src, void *dst, size_t offset,
		  size_t len) {
	if (offset > src->size || len > src->size - offset) {
		fprintf(stderr, "libephmem_get: Attempt to read beyond allocated memory\n");
		return -1;
	}

	return libephmem_attempt(src, [&offset, &dst, &len](void *src_ptr, size_t) {
		memcpy(dst, static_cast<char *>(src_ptr) + offset, len);
	});
}

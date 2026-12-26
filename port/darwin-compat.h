#ifndef PIPEWIRE_DARWIN_COMPAT_H
#define PIPEWIRE_DARWIN_COMPAT_H

#define _DARWIN_C_SOURCE 1
#define _XOPEN_SOURCE 700
#define _POSIX_C_SOURCE 200809L

#include <alloca.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0x80
#endif
#ifndef ECHRNG
#define ECHRNG ENOTRECOVERABLE
#endif
#ifndef MAP_LOCKED
#define MAP_LOCKED 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0x01000000
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0x00200000
#endif
#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE _SC_PAGE_SIZE
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 48
#endif
#ifndef SO_PASSCRED
#define SO_PASSCRED 0
#endif
#ifndef EBADFD
#define EBADFD EBADF
#endif

#define SOCK_CLOEXEC 0x10000000
#define SOCK_NONBLOCK 0x20000000
#define SOCK_FLAGS (SOCK_CLOEXEC | SOCK_NONBLOCK)

static inline int pw_darwin_socket_flags(int fd, int flags)
{
	const int yes = 1;
	int status;

	if ((flags & SOCK_CLOEXEC) && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
		return -1;
	if (flags & SOCK_NONBLOCK) {
		status = fcntl(fd, F_GETFL);
		if (status < 0 || fcntl(fd, F_SETFL, status | O_NONBLOCK) < 0)
			return -1;
	}
	return setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
}

static inline int pw_darwin_close_error(int fd)
{
	int error = errno;
	close(fd);
	errno = error;
	return -1;
}

static inline int pw_darwin_socket(int family, int type, int protocol)
{
	int fd = socket(family, type & ~SOCK_FLAGS, protocol);
	if (fd >= 0 && pw_darwin_socket_flags(fd, type) < 0)
		return pw_darwin_close_error(fd);
	return fd;
}

static inline int pw_darwin_socketpair(int family, int type, int protocol, int fds[2])
{
	if (socketpair(family, type & ~SOCK_FLAGS, protocol, fds) < 0)
		return -1;
	if (pw_darwin_socket_flags(fds[0], type) < 0 ||
	    pw_darwin_socket_flags(fds[1], type) < 0) {
		pw_darwin_close_error(fds[0]);
		return pw_darwin_close_error(fds[1]);
	}
	return 0;
}

static inline int pw_darwin_accept4(int fd, struct sockaddr *addr, socklen_t *len, int flags)
{
	int client = accept(fd, addr, len);
	if (client >= 0 && pw_darwin_socket_flags(client, flags) < 0)
		return pw_darwin_close_error(client);
	return client;
}

#define socket(...) pw_darwin_socket(__VA_ARGS__)
#define socketpair(...) pw_darwin_socketpair(__VA_ARGS__)
#define accept4(...) pw_darwin_accept4(__VA_ARGS__)

#ifndef strdupa
#define strdupa(s) __extension__ ({ \
	const char *pw_string = (s); \
	size_t pw_length = strlen(pw_string) + 1; \
	memcpy(__builtin_alloca(pw_length), pw_string, pw_length); \
})
#endif

#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0
#endif

#define ppoll(fds, count, timeout, sigmask) \
	epoll_shim_ppoll(fds, count, timeout, sigmask)

struct itimerspec {
	struct timespec it_interval;
	struct timespec it_value;
};

static inline int pw_darwin_pipe2(int fds[2], int flags)
{
	if (pipe(fds) < 0)
		return -1;
	if ((flags & O_CLOEXEC) && fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0)
		goto fail;
	if ((flags & O_CLOEXEC) && fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0)
		goto fail;
	if (flags & O_NONBLOCK) {
		for (int i = 0; i < 2; i++) {
			int status = fcntl(fds[i], F_GETFL);
			if (status < 0 || fcntl(fds[i], F_SETFL, status | O_NONBLOCK) < 0)
				goto fail;
		}
	}
	return 0;
fail:
	{
		int error = errno;
		close(fds[0]);
		close(fds[1]);
		errno = error;
		return -1;
	}
}
#define pipe2(fds, flags) pw_darwin_pipe2(fds, flags)

#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif

static inline int pw_darwin_clock_nanosleep(int clock_id, int flags,
		const struct timespec *request, struct timespec *remain)
{
	struct timespec sleep = *request;
	if (flags == TIMER_ABSTIME) {
		struct timespec now;
		clock_gettime(clock_id, &now);
		sleep.tv_sec -= now.tv_sec;
		sleep.tv_nsec -= now.tv_nsec;
		while (sleep.tv_nsec < 0) {
			sleep.tv_nsec += 1000000000L;
			sleep.tv_sec--;
		}
		if (sleep.tv_sec < 0)
			return 0;
	}
	int result = nanosleep(&sleep, remain);
	return result < 0 ? errno : 0;
}
#define clock_nanosleep(...) pw_darwin_clock_nanosleep(__VA_ARGS__)

static inline int sched_getcpu(void)
{
	return 0;
}

#ifndef SIOCGIFINDEX
#define SIOCGIFINDEX 0
#endif
#define ifr_ifindex ifr_metric

static inline uint16_t htobe16(uint16_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap16(value);
#else
	return value;
#endif
}
static inline uint16_t be16toh(uint16_t value) { return htobe16(value); }
static inline uint32_t htobe32(uint32_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap32(value);
#else
	return value;
#endif
}
static inline uint32_t be32toh(uint32_t value) { return htobe32(value); }
static inline uint64_t htobe64(uint64_t value)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return __builtin_bswap64(value);
#else
	return value;
#endif
}
static inline uint64_t be64toh(uint64_t value) { return htobe64(value); }

#include <semaphore.h>
static inline int pw_darwin_sem_timedwait(sem_t *sem, const struct timespec *abs_timeout)
{
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	while (sem_trywait(sem) < 0) {
		struct timespec current;
		if (errno != EAGAIN)
			return -1;
		clock_gettime(CLOCK_REALTIME, &current);
		if (current.tv_sec > abs_timeout->tv_sec ||
		    (current.tv_sec == abs_timeout->tv_sec &&
		     current.tv_nsec >= abs_timeout->tv_nsec)) {
			errno = ETIMEDOUT;
			return -1;
		}
		usleep(1000);
	}
	(void)now;
	return 0;
}
#define sem_timedwait(sem, timeout) pw_darwin_sem_timedwait(sem, timeout)

#endif

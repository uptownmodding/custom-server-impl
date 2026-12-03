/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef UPTOWN_PLATFORM_H
#define UPTOWN_PLATFORM_H

#include <stdint.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>

typedef SOCKET uptown_socket_t;
typedef int uptown_socklen_t;
#define UPTOWN_INVALID_SOCKET INVALID_SOCKET
#define UPTOWN_SEND_FLAGS 0

static inline int uptown_net_init(void)
{
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

static inline void uptown_net_cleanup(void) { WSACleanup(); }
static inline void uptown_close_socket(uptown_socket_t fd) { closesocket(fd); }
static inline int uptown_socket_retry(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static inline int uptown_connect_pending(void)
{
    int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
}

static inline int uptown_nonblocking(uptown_socket_t fd)
{
    u_long enabled = 1;
    return ioctlsocket(fd, FIONBIO, &enabled) == 0;
}

static inline int uptown_exclusive_listener(uptown_socket_t fd)
{
    BOOL exclusive = TRUE;
    return setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&exclusive, sizeof(exclusive)) == 0;
}

static inline uint32_t uptown_ticks(void) { return GetTickCount(); }
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef int uptown_socket_t;
typedef socklen_t uptown_socklen_t;
#define UPTOWN_INVALID_SOCKET (-1)
#define UPTOWN_SEND_FLAGS MSG_NOSIGNAL

static inline int uptown_net_init(void) { return 1; }
static inline void uptown_net_cleanup(void) {}
static inline void uptown_close_socket(uptown_socket_t fd) { close(fd); }
static inline int uptown_socket_retry(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static inline int uptown_connect_pending(void)
{
    return errno == EINPROGRESS || errno == EINTR;
}

static inline int uptown_nonblocking(uptown_socket_t fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags != -1 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
        fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}

static inline int uptown_exclusive_listener(uptown_socket_t fd)
{
    /* Allow a restart while the old TCP connections are in TIME_WAIT. */
    int reuse = 1;
    return setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == 0;
}

static inline uint32_t uptown_ticks(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)now.tv_sec * 1000u + (uint32_t)now.tv_nsec / 1000000u;
}
#endif
#endif

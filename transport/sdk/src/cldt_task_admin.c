#include "cldt_task_admin.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET cldt_admin_sock;
#define CLDT_ADMIN_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
typedef int cldt_admin_sock;
#define CLDT_ADMIN_INVALID (-1)
#endif

void cldt_task_admin_init(cldt_task_admin *admin)
{
    if (!admin) return;
    memset(admin, 0, sizeof(*admin));
    admin->timeout_ms = 5000;
}

int cldt_task_admin_set_endpoint(cldt_task_admin *admin,
                                 const char *host,
                                 uint16_t port,
                                 const char *bearer_token)
{
    if (!admin || !host || !*host || port == 0 || !bearer_token || !*bearer_token)
        return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    if (strlen(host) >= sizeof(admin->host) ||
        strlen(bearer_token) >= sizeof(admin->bearer_token))
        return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    memset(admin->host, 0, sizeof(admin->host));
    memset(admin->bearer_token, 0, sizeof(admin->bearer_token));
    strncpy(admin->host, host, sizeof(admin->host) - 1);
    strncpy(admin->bearer_token, bearer_token, sizeof(admin->bearer_token) - 1);
    admin->port = port;
    if (admin->timeout_ms == 0) admin->timeout_ms = 5000;
    return CLDT_TASK_ADMIN_OK;
}

static void admin_close(cldt_admin_sock fd)
{
    if (fd == CLDT_ADMIN_INVALID) return;
#if defined(_WIN32)
    closesocket(fd);
#else
    close(fd);
#endif
}

static int admin_apply_timeouts(cldt_admin_sock fd, uint32_t timeout_ms)
{
#if defined(_WIN32)
    DWORD ms = (DWORD)timeout_ms;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms)) != 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms)) != 0) return -1;
#else
    struct timeval tv;
    tv.tv_sec = (time_t)(timeout_ms / 1000);
    tv.tv_usec = (suseconds_t)((timeout_ms % 1000) * 1000);
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) return -1;
#endif
    return 0;
}

static int admin_connect(const cldt_task_admin *admin, cldt_admin_sock *out_fd)
{
    char portbuf[16];
    snprintf(portbuf, sizeof(portbuf), "%u", (unsigned)admin->port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = NULL;
    if (getaddrinfo(admin->host, portbuf, &hints, &res) != 0) return CLDT_TASK_ADMIN_CONNECT_FAILED;

    cldt_admin_sock fd = CLDT_ADMIN_INVALID;
    int last = CLDT_TASK_ADMIN_CONNECT_FAILED;
    for (struct addrinfo *it = res; it; it = it->ai_next)
    {
        fd = (cldt_admin_sock)socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd == CLDT_ADMIN_INVALID) continue;

#if defined(_WIN32)
        u_long nonblock = 1;
        ioctlsocket(fd, FIONBIO, &nonblock);
        const int crc = connect(fd, it->ai_addr, (int)it->ai_addrlen);
        if (crc == 0) {
            nonblock = 0;
            ioctlsocket(fd, FIONBIO, &nonblock);
            break;
        }
        if (WSAGetLastError() != WSAEWOULDBLOCK) {
            admin_close(fd);
            fd = CLDT_ADMIN_INVALID;
            continue;
        }
        fd_set wset;
        FD_ZERO(&wset);
        FD_SET(fd, &wset);
        struct timeval tv;
        tv.tv_sec = (long)(admin->timeout_ms / 1000);
        tv.tv_usec = (long)((admin->timeout_ms % 1000) * 1000);
        const int pr = select(0, NULL, &wset, NULL, &tv);
        int soerr = 0;
        int len = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&soerr, &len);
        nonblock = 0;
        ioctlsocket(fd, FIONBIO, &nonblock);
        if (pr <= 0 || soerr != 0) {
            last = (pr == 0) ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_CONNECT_FAILED;
            admin_close(fd);
            fd = CLDT_ADMIN_INVALID;
            continue;
        }
        break;
#else
        const int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        const int crc = connect(fd, it->ai_addr, (socklen_t)it->ai_addrlen);
        if (crc == 0) {
            fcntl(fd, F_SETFL, flags);
            break;
        }
        if (errno != EINPROGRESS) {
            admin_close(fd);
            fd = CLDT_ADMIN_INVALID;
            continue;
        }
        struct pollfd pfd;
        memset(&pfd, 0, sizeof(pfd));
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int pr = poll(&pfd, 1, (int)admin->timeout_ms);
        int soerr = 0;
        socklen_t len = sizeof(soerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
        fcntl(fd, F_SETFL, flags);
        if (pr <= 0 || soerr != 0) {
            last = (pr == 0) ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_CONNECT_FAILED;
            admin_close(fd);
            fd = CLDT_ADMIN_INVALID;
            continue;
        }
        break;
#endif
    }
    freeaddrinfo(res);
    if (fd == CLDT_ADMIN_INVALID) return last;
    if (admin_apply_timeouts(fd, admin->timeout_ms) != 0) {
        admin_close(fd);
        return CLDT_TASK_ADMIN_IO_ERROR;
    }
    *out_fd = fd;
    return CLDT_TASK_ADMIN_OK;
}

static int admin_request(const cldt_task_admin *admin,
                         const char *method,
                         const char *path_and_query,
                         char *response_body,
                         size_t response_capacity,
                         int *http_status)
{
    if (!admin || !method || !path_and_query || !response_body || response_capacity < 2)
        return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    response_body[0] = '\0';
    if (http_status) *http_status = 0;

#if defined(_WIN32)
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return CLDT_TASK_ADMIN_CONNECT_FAILED;
#endif

    cldt_admin_sock fd = CLDT_ADMIN_INVALID;
    const int connect_rc = admin_connect(admin, &fd);
    if (connect_rc != CLDT_TASK_ADMIN_OK)
    {
#if defined(_WIN32)
        WSACleanup();
#endif
        return connect_rc;
    }

    char request[1024];
    const int n = snprintf(request, sizeof(request),
                           "%s %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
                           "Connection: close\r\nContent-Length: 0\r\n\r\n",
                           method, path_and_query, admin->host, admin->bearer_token);
    if (n <= 0 || (size_t)n >= sizeof(request))
    {
        admin_close(fd);
#if defined(_WIN32)
        WSACleanup();
#endif
        return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    }

    size_t sent = 0;
    while (sent < (size_t)n)
    {
#if defined(_WIN32)
        const int got = send(fd, request + sent, (int)((size_t)n - sent), 0);
        if (got == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            admin_close(fd);
            WSACleanup();
            return (err == WSAETIMEDOUT) ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_IO_ERROR;
        }
#else
        const ssize_t got = send(fd, request + sent, (size_t)n - sent, 0);
        if (got < 0) {
            const int timed_out = (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT);
            admin_close(fd);
            return timed_out ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_IO_ERROR;
        }
#endif
        if (got == 0)
        {
            admin_close(fd);
#if defined(_WIN32)
            WSACleanup();
#endif
            return CLDT_TASK_ADMIN_IO_ERROR;
        }
        sent += (size_t)got;
    }

    char raw[8192];
    size_t total = 0;
    for (;;)
    {
        if (total + 1 >= sizeof(raw))
        {
            admin_close(fd);
#if defined(_WIN32)
            WSACleanup();
#endif
            return CLDT_TASK_ADMIN_TOO_LARGE;
        }
#if defined(_WIN32)
        const int got = recv(fd, raw + total, (int)(sizeof(raw) - 1 - total), 0);
        if (got == 0) break;
        if (got < 0) {
            const int err = WSAGetLastError();
            admin_close(fd);
            WSACleanup();
            return (err == WSAETIMEDOUT) ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_IO_ERROR;
        }
#else
        const ssize_t got = recv(fd, raw + total, sizeof(raw) - 1 - total, 0);
        if (got == 0) break;
        if (got < 0) {
            const int timed_out = (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT);
            admin_close(fd);
            return timed_out ? CLDT_TASK_ADMIN_TIMEOUT : CLDT_TASK_ADMIN_IO_ERROR;
        }
#endif
        total += (size_t)got;
    }
    raw[total] = '\0';
    admin_close(fd);
#if defined(_WIN32)
    WSACleanup();
#endif

    int status = 0;
    if (sscanf(raw, "HTTP/1.%*d %d", &status) != 1) return CLDT_TASK_ADMIN_HTTP_ERROR;
    if (http_status) *http_status = status;
    const char *body = strstr(raw, "\r\n\r\n");
    if (!body) return CLDT_TASK_ADMIN_HTTP_ERROR;
    body += 4;
    if (strlen(body) + 1 > response_capacity) return CLDT_TASK_ADMIN_TOO_LARGE;
    memcpy(response_body, body, strlen(body) + 1);
    return (status >= 200 && status < 300) ? CLDT_TASK_ADMIN_OK : CLDT_TASK_ADMIN_HTTP_ERROR;
}

int cldt_task_admin_list(const cldt_task_admin *admin,
                         uint64_t cursor,
                         uint32_t limit,
                         const char *state,
                         char *response_body,
                         size_t response_capacity,
                         int *http_status)
{
    char path[256];
    if (limit == 0) limit = 50;
    if (state && *state)
        snprintf(path, sizeof(path), "/tasks?cursor=%llu&limit=%u&state=%s",
                 (unsigned long long)cursor, limit, state);
    else
        snprintf(path, sizeof(path), "/tasks?cursor=%llu&limit=%u",
                 (unsigned long long)cursor, limit);
    return admin_request(admin, "GET", path, response_body, response_capacity, http_status);
}

int cldt_task_admin_get(const cldt_task_admin *admin,
                        const char *task_id,
                        char *response_body,
                        size_t response_capacity,
                        int *http_status)
{
    if (!task_id || !*task_id) return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    char path[320];
    snprintf(path, sizeof(path), "/tasks/%s", task_id);
    return admin_request(admin, "GET", path, response_body, response_capacity, http_status);
}

int cldt_task_admin_cancel(const cldt_task_admin *admin,
                           const char *task_id,
                           char *response_body,
                           size_t response_capacity,
                           int *http_status)
{
    if (!task_id || !*task_id) return CLDT_TASK_ADMIN_INVALID_ARGUMENT;
    char path[336];
    snprintf(path, sizeof(path), "/tasks/%s/cancel", task_id);
    return admin_request(admin, "POST", path, response_body, response_capacity, http_status);
}

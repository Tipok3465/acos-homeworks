#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int number(const char *text, int minimum, int maximum, int *out) {
    char *end;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || end == text || *end || value < minimum || value > maximum) return 0;
    *out = (int)value;
    return 1;
}

int fields(const char *line, char command[16], int *values, int count) {
    char copy[LINE_SIZE], *save;
    if (strlen(line) >= sizeof(copy)) return 0;
    strcpy(copy, line);
    char *token = strtok_r(copy, " ", &save);
    if (!token || strlen(token) > 15) return 0;
    strcpy(command, token);
    for (int i = 0; i < count; ++i) {
        token = strtok_r(NULL, " ", &save);
        if (!token || !number(token, 0, 1000000000, &values[i])) return 0;
    }
    return strtok_r(NULL, " ", &save) == NULL;
}

int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int socket_tcp(const char *host, const char *port, int server) {
    int value;
    if (!number(port, 1, 65535, &value)) { errno = EINVAL; return -1; }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *addresses;
    if (getaddrinfo(host, port, &hints, &addresses) != 0) { errno = EINVAL; return -1; }
    int fd = -1;
    for (struct addrinfo *a = addresses; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (server) {
            int yes = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            if (bind(fd, a->ai_addr, a->ai_addrlen) == 0 && listen(fd, 32) == 0 && nonblocking(fd) == 0) break;
        } else if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 && nonblocking(fd) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    return fd;
}

int listen_tcp(const char *host, const char *port) { return socket_tcp(host, port, 1); }
int connect_tcp(const char *host, const char *port) { return socket_tcp(host, port, 0); }

int queue_line(Connection *c, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int size = vsnprintf(c->output + c->queued, sizeof(c->output) - c->queued, format, args);
    va_end(args);
    if (size < 0 || (size_t)size >= sizeof(c->output) - c->queued) return -1;
    c->queued += (size_t)size;
    return 0;
}

int flush_output(Connection *c) {
    while (c->queued) {
        ssize_t n = send(c->fd, c->output, c->queued, MSG_NOSIGNAL);
        if (n > 0) {
            c->queued -= (size_t)n;
            memmove(c->output, c->output + n, c->queued);
        } else if (n < 0 && errno == EINTR) continue;
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        else return -1;
    }
    return 0;
}

int read_line(Connection *c, char line[LINE_SIZE]) {
    for (;;) {
        char *end = memchr(c->input, '\n', c->used);
        if (end) {
            size_t size = (size_t)(end - c->input);
            memcpy(line, c->input, size);
            line[size] = '\0';
            c->used -= size + 1;
            memmove(c->input, end + 1, c->used);
            return 1;
        }
        if (c->used == sizeof(c->input) - 1) return -1;
        ssize_t n = recv(c->fd, c->input + c->used, sizeof(c->input) - 1 - c->used, 0);
        if (n > 0) {
            if (memchr(c->input + c->used, '\0', (size_t)n)) return -1;
            c->used += (size_t)n;
        } else if (n == 0) return -1;
        else if (errno == EINTR) continue;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        else return -1;
    }
}


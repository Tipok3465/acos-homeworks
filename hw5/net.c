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

static int socket_udp(const char *host, const char *port, int server) {
    int value;
    if (!number(port, 1, 65535, &value)) { errno = EINVAL; return -1; }
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *addresses;
    if (getaddrinfo(host, port, &hints, &addresses) != 0) { errno = EINVAL; return -1; }
    int fd = -1;
    for (struct addrinfo *a = addresses; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (server) {
            int yes = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
            if (bind(fd, a->ai_addr, a->ai_addrlen) == 0 && nonblocking(fd) == 0) break;
        } else if (connect(fd, a->ai_addr, a->ai_addrlen) == 0 && nonblocking(fd) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(addresses);
    return fd;
}

int bind_udp(const char *host, const char *port) { return socket_udp(host, port, 1); }
int connect_udp(const char *host, const char *port) { return socket_udp(host, port, 0); }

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
        char *end = memchr(c->output, '\n', c->queued);
        if (!end) return -1;
        size_t length = (size_t)(end - c->output) + 1;
        ssize_t n = sendto(c->fd, c->output, length, 0,
                           c->address_size ? (struct sockaddr *)&c->address : NULL, c->address_size);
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
    ssize_t n = recv(c->fd, line, LINE_SIZE, MSG_TRUNC);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    if (n < 1 || n >= LINE_SIZE || line[n - 1] != '\n' || memchr(line, 0, (size_t)n)) return -1;
    line[n - 1] = 0;
    return 1;
}

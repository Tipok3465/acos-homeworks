#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <sys/socket.h>

#define LINE_SIZE 1024
#define QUEUE_SIZE 32768

typedef struct {
    int fd;
    struct sockaddr_storage address;
    socklen_t address_size;
    char output[QUEUE_SIZE];
    size_t queued;
} Connection;

long long now_ms(void);
int number(const char *text, int minimum, int maximum, int *out);
int fields(const char *line, char command[16], int *values, int count);
int bind_udp(const char *host, const char *port);
int connect_udp(const char *host, const char *port);
int nonblocking(int fd);
int queue_line(Connection *connection, const char *format, ...);
int flush_output(Connection *connection);
int read_line(Connection *connection, char line[LINE_SIZE]);

#endif

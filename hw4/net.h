#ifndef NET_H
#define NET_H

#include <stddef.h>

#define LINE_SIZE 1024
#define QUEUE_SIZE 32768

typedef struct {
    int fd;
    char input[LINE_SIZE];
    size_t used;
    char output[QUEUE_SIZE];
    size_t queued;
} Connection;

long long now_ms(void);
int number(const char *text, int minimum, int maximum, int *out);
int fields(const char *line, char command[16], int *values, int count);
int listen_tcp(const char *host, const char *port);
int connect_tcp(const char *host, const char *port);
int nonblocking(int fd);
int queue_line(Connection *connection, const char *format, ...);
int flush_output(Connection *connection);
int read_line(Connection *connection, char line[LINE_SIZE]);

#endif

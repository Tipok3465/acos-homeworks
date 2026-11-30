#include "net.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failures;
static void check(int condition, const char *name) {
    printf("%s %s\n", condition ? "PASS" : "FAIL", name);
    failures += !condition;
}

int main(void) {
    int value, values[5];
    char command[16], line[LINE_SIZE];
    check(number("65535", 1, 65535, &value) && value == 65535, "port upper bound");
    check(!number("99999999999999999999999999", 0, 100, &value), "integer overflow");
    check(!number("12x", 0, 100, &value), "trailing number data");
    check(fields("JOB 1 100 2 3 4", command, values, 5) && !strcmp(command, "JOB") && values[4] == 4, "job fields");
    check(!fields("LOCO -1", command, values, 1), "negative protocol identifier");
    check(!fields("LOCO 1 extra", command, values, 1), "extra protocol field");
    check(!fields("DONE 999999999999999999999999", command, values, 1), "protocol overflow");

    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) return 1;
    if (nonblocking(sockets[0]) < 0 || nonblocking(sockets[1]) < 0) return 1;
    Connection connection = {.fd = sockets[0]};
    check(write(sockets[1], "LO", 2) == 2 && read_line(&connection, line) == 0, "partial TCP frame retained");
    check(write(sockets[1], "CO 1\nDONE 2\n", 12) == 12 && read_line(&connection, line) == 1 && !strcmp(line, "LOCO 1"), "fragmented frame assembled");
    check(read_line(&connection, line) == 1 && !strcmp(line, "DONE 2"), "coalesced frames separated");
    check(queue_line(&connection, "STOP %d\n", 5) == 0 && flush_output(&connection) == 0 && connection.queued == 0, "output flushed");
    char buffer[64];
    check(read(sockets[1], buffer, sizeof(buffer)) == 7 && !memcmp(buffer, "STOP 5\n", 7), "output bytes");
    memset(buffer, 'x', sizeof(buffer));
    for (int i = 0; i < 16; ++i)
        if (write(sockets[1], buffer, sizeof(buffer)) != sizeof(buffer)) return 1;
    check(read_line(&connection, line) == -1, "oversized frame rejected");
    connection.used = 0;
    char nul[] = {'A', '\0', '\n'};
    check(write(sockets[1], nul, sizeof(nul)) == sizeof(nul) && read_line(&connection, line) == -1, "embedded NUL rejected");
    close(sockets[1]);
    check(read_line(&connection, line) == -1, "closed connection detected");
    close(sockets[0]);
    return failures != 0;
}

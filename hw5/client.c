#include "station.h"
#include "net.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void interrupt_handler(int signal) { interrupted = signal; }

#ifdef OBSERVER
static char frame[8192], recent[8][240];
static size_t frame_size;
static unsigned events;

static int observe_line(const char *line) {
    if (strncmp(line, "EVENT ", 6) == 0) {
        snprintf(recent[events++ % 8], sizeof(recent[0]), "%.239s", line + 6);
        if (!isatty(STDOUT_FILENO)) puts(line + 6);
        return 1;
    }
    if (strncmp(line, "SNAPSHOT ", 9) == 0) {
        frame_size = (size_t)snprintf(frame, sizeof(frame),
            "SORTING STATION | elapsed %s ms\n", line + 9);
        return 1;
    }
    if (strcmp(line, "END") == 0) {
        if (isatty(STDOUT_FILENO)) printf("\033[H\033[2J");
        printf("%s", frame);
        if (isatty(STDOUT_FILENO)) {
            puts("RECENT EVENTS");
            unsigned start = events > 8 ? events - 8 : 0;
            for (unsigned i = start; i < events; ++i) puts(recent[i % 8]);
        }
        fflush(stdout);
        return 1;
    }
    int n = snprintf(frame + frame_size, sizeof(frame) - frame_size, "%s\n", line);
    if (n < 0 || (size_t)n >= sizeof(frame) - frame_size) return 0;
    frame_size += (size_t)n;
    return 1;
}
#endif

int main(int argc, char **argv) {
#ifdef OBSERVER
    if (argc != 3) { fprintf(stderr, "Usage: %s server_address port\n", argv[0]); return ERROR; }
#else
    int loco;
    if (argc != 4 || !number(argv[3], 0, MAX_NUMBER, &loco)) {
        fprintf(stderr, "Usage: %s server_address port locomotive_id\n", argv[0]);
        return ERROR;
    }
#endif
    Connection connection = {.fd = connect_udp(argv[1], argv[2])};
    if (connection.fd < 0) { perror("connect"); return ERROR; }
    struct sigaction action = {.sa_handler = interrupt_handler};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
#ifdef OBSERVER
    queue_line(&connection, "OBSERVE\n");
#else
    queue_line(&connection, "LOCO %d\n", loco);
    int phase = 0;
    unsigned token = 0;
    long long due = 0;
#endif
    int result = ERROR;
    long long next_retry = now_ms() + 200;
    long long last_packet = now_ms();
    while (!interrupted && now_ms() - last_packet < 35000) {
        if (now_ms() >= next_retry) {
            next_retry = now_ms() + 200;
#ifdef OBSERVER
            queue_line(&connection, "OBSERVE\n");
#else
            if (phase == 2) queue_line(&connection, "START %u\n", token);
            else if (phase == 0 && token) queue_line(&connection, "DONE %u\n", token);
            else if (!token) queue_line(&connection, "LOCO %d\n", loco);
#endif
        }
        struct pollfd fd = {.fd = connection.fd, .events = POLLIN | (connection.queued ? POLLOUT : 0)};
        int status = poll(&fd, 1, 20);
        if (status < 0 && errno == EINTR) continue;
        if (status < 0) break;
        if (flush_output(&connection) < 0) break;
        if (fd.revents & (POLLIN | POLLHUP | POLLERR)) {
            char line[LINE_SIZE];
            int received;
            while ((received = read_line(&connection, line)) == 1) {
                last_packet = now_ms();
                if (strncmp(line, "STOP ", 5) == 0) {
                    if (!number(line + 5, OK, INTERRUPTED, &result)) result = ERROR;
                    goto finished;
                }
#ifdef OBSERVER
                if (!observe_line(line)) goto finished;
#else
                char command[16];
                int values[5];
                if (strncmp(line, "WELCOME ", 8) == 0) { puts(line); continue; }
                if (fields(line, command, values, 5) && strcmp(command, "JOB") == 0 &&
                    values[1] > 0) {
                    if (phase != 0 || (unsigned)values[0] <= token) continue;
                    token = (unsigned)values[0];
                    due = now_ms() + values[1] + 2;
                    phase = 1;
                    printf("Locomotive %d: couple wagon %d, route %d, target track %d\n",
                           loco, values[2], values[3], values[4]);
                } else {
                    if (!fields(line, command, values, 2) || strcmp(command, "MOVE") ||
                        values[1] < 1) goto finished;
                    if (phase != 2 || (unsigned)values[0] != token) continue;
                    due = now_ms() + values[1] + 2;
                    phase = 3;
                    printf("Locomotive %d: maneuver started, duration %d ms\n", loco, values[1]);
                }
                fflush(stdout);
#endif
            }
            if (received < 0) break;
        }
#ifndef OBSERVER
        if ((phase == 1 || phase == 3) && now_ms() >= due) {
            if (queue_line(&connection, "%s %u\n", phase == 1 ? "START" : "DONE", token) < 0) break;
            phase = phase == 1 ? 2 : 0;
        }
#endif
    }
    if (interrupted) {
        queue_line(&connection, "BYE\n");
        flush_output(&connection);
        result = INTERRUPTED;
    }
finished:
    close(connection.fd);
    return result;
}

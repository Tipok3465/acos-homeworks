#include "station.h"
#include "net.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_PEERS 64

typedef struct {
    Connection io;
    int role, loco, bad;
    long long connected;
} Peer;

typedef struct {
    int wagon, route, target, phase;
    unsigned token;
    long long earliest, next_send;
} Job;

typedef struct {
    Scenario s;
    Peer peers[MAX_PEERS];
    Job jobs[MAX_LOCOMOTIVES];
    int fd, tick, result, active, peak, log_failed;
    unsigned sequence, token;
    long long epoch, progress;
} Server;

static volatile sig_atomic_t interrupted;
static void interrupt_handler(int signal) { interrupted = signal; }

static void event(Server *s, const char *kind, const char *format, ...) {
    char detail[512], line[768];
    va_list args;
    va_start(args, format);
    vsnprintf(detail, sizeof(detail), format, args);
    va_end(args);
    snprintf(line, sizeof(line), "seq=%05u time_ms=%lld event=%s %s",
             ++s->sequence, now_ms() - s->epoch, kind, detail);
    puts(line);
    if (dprintf(s->fd, "%s\n", line) < 0) { s->result = ERROR; s->log_failed = 1; }
    for (int i = 0; i < MAX_PEERS; ++i)
        if (s->peers[i].io.fd >= 0 && s->peers[i].role == 2 &&
            queue_line(&s->peers[i].io, "EVENT %s\n", line) < 0) s->peers[i].bad = 1;
}

static int track_index(const Scenario *s, int id) {
    for (int i = 0; i < s->track_count; ++i) if (s->tracks[i].id == id) return i;
    return -1;
}

static void snapshot(Server *s, Peer *p) {
    int states[5] = {0};
    for (int w = 0; w < s->s.wagon_count; ++w) ++states[s->s.wagons[w].state];
    if (queue_line(&p->io, "SNAPSHOT %lld\nCOUNTS %d %d %d %d %d\n",
                   now_ms() - s->epoch, states[0], states[1], states[2], states[3], states[4]) < 0) p->bad = 1;
    for (int t = 0; t < s->s.track_count; ++t) {
        Track *track = &s->s.tracks[t];
        int incoming = 0;
        for (int l = 0; l < s->s.locomotive_count; ++l)
            incoming += s->jobs[l].phase && s->jobs[l].target == t;
        if (queue_line(&p->io, "TRACK %d %s %d %d %d\n", track->id, track->purpose,
                       track->occupied, incoming, track->capacity) < 0) p->bad = 1;
    }
    for (int l = 0; l < s->s.locomotive_count; ++l) {
        int online = 0;
        for (int i = 0; i < MAX_PEERS; ++i)
            online |= s->peers[i].io.fd >= 0 && s->peers[i].role == 1 && s->peers[i].loco == l;
        if (queue_line(&p->io, "LOCO %d %d %d %d\n", s->s.locomotives[l].id,
                       online, s->s.locomotives[l].wagon_id, s->s.locomotives[l].route_id) < 0) p->bad = 1;
    }
    if (queue_line(&p->io, "END\n") < 0) p->bad = 1;
}

static void disconnect_peer(Server *s, Peer *p) {
    p->io.fd = -1;
    if (p->role == 1) {
        Job *job = &s->jobs[p->loco];
        int rolled_back = job->phase != 0;
        if (rolled_back) {
            Wagon *w = &s->s.wagons[job->wagon];
            w->state = WAITING;
            w->locomotive_id = -1;
            s->s.routes[job->route].reserved_by = -1;
            job->phase = 0;
            --s->active;
            s->progress = now_ms();
        }
        Locomotive *l = &s->s.locomotives[p->loco];
        l->wagon_id = l->route_id = l->target_track_id = -1;
        l->started = 0;
        event(s, "DISCONNECT", "locomotive=%d assignment=%s", l->id,
              rolled_back ? "rolled_back" : "none");
    }
    p->role = 0;
}

static int process_line(Server *s, Peer *p, const char *line) {
    if (!strcmp(line, "BYE")) return 0;
    if (!p->role) {
        if (strcmp(line, "OBSERVE") == 0) {
            p->role = 2;
            snapshot(s, p);
            return 1;
        }
        char command[16];
        int id;
        if (!fields(line, command, &id, 1) || strcmp(command, "LOCO")) return 0;
        int l = 0;
        while (l < s->s.locomotive_count && s->s.locomotives[l].id != id) ++l;
        if (l == s->s.locomotive_count) return 0;
        for (int i = 0; i < MAX_PEERS; ++i)
            if (&s->peers[i] != p && s->peers[i].io.fd >= 0 && s->peers[i].role == 1 && s->peers[i].loco == l) return 0;
        p->role = 1;
        p->loco = l;
        event(s, "CONNECT", "locomotive=%d", id);
        return queue_line(&p->io, "WELCOME %d\n", id) == 0;
    }
    if (p->role == 2) return !strcmp(line, "OBSERVE");
    if (!strncmp(line, "LOCO ", 5)) return 1;
    if (p->role != 1) return 0;
    char command[16];
    int value;
    if (!fields(line, command, &value, 1)) return 0;
    unsigned token = (unsigned)value;
    Job *job = &s->jobs[p->loco];
    if (!job->phase || token != job->token || now_ms() < job->earliest) return 1;
    Locomotive *loco = &s->s.locomotives[p->loco];
    Wagon *wagon = &s->s.wagons[job->wagon];
    Route *route = &s->s.routes[job->route];
    int movement = (int)ceil(route->length / loco->speed);
    if (movement < s->s.maneuver_duration) movement = s->s.maneuver_duration;
    if (strcmp(command, "START") == 0 && job->phase == 1) {
        job->phase = 2;
        loco->started = 1;
        job->earliest = now_ms() + (long long)movement * s->tick;
        event(s, "START", "wagon=%d locomotive=%d route=%d", wagon->id, loco->id, route->id);
        return queue_line(&p->io, "MOVE %u %lld\n", token, (long long)movement * s->tick) == 0;
    }
    if (strcmp(command, "DONE") != 0 || job->phase != 2) return 1;
    event(s, "FINISH", "wagon=%d locomotive=%d route=%d", wagon->id, loco->id, route->id);
    wagon->state = SORTED;
    wagon->track_id = loco->target_track_id;
    wagon->locomotive_id = -1;
    Track *track = &s->s.tracks[job->target];
    ++track->occupied;
    if (track->occupied > track->peak) track->peak = track->occupied;
    route->reserved_by = -1;
    loco->wagon_id = loco->route_id = loco->target_track_id = -1;
    loco->started = 0;
    job->phase = 0;
    --s->active;
    s->progress = now_ms();
    event(s, "PLACE", "wagon=%d track=%d", wagon->id, track->id);
    return 1;
}

static int free_route(const Scenario *s, int r) {
    if (s->routes[r].reserved_by != -1) return 0;
    for (int c = 0; c < s->routes[r].conflict_count; ++c)
        for (int other = 0; other < s->route_count; ++other)
            if (s->routes[other].id == s->routes[r].conflicts[c] && s->routes[other].reserved_by != -1) return 0;
    return 1;
}

static void advance(Server *server) {
    Scenario *s = &server->s;
    long long elapsed = now_ms() - server->epoch;
    int future = 0, pending = 0;
    for (int a = 0; a < s->arrival_count; ++a) {
        Arrival *arrival = &s->arrivals[a];
        if (!arrival->announced && elapsed >= (long long)arrival->time * server->tick) {
            arrival->announced = 1;
            event(server, "ARRIVE", "train=%d track=%d", arrival->id, arrival->track_id);
        }
        if (arrival->announced == 1 && elapsed >= ((long long)arrival->time + s->uncoupling_duration) * server->tick) {
            arrival->announced = 2;
            for (int w = 0; w < s->wagon_count; ++w) if (s->wagons[w].train_id == arrival->id) {
                s->wagons[w].state = WAITING;
                event(server, "UNCOUPLE", "wagon=%d train=%d", s->wagons[w].id, arrival->id);
            }
            server->progress = now_ms();
        }
        future += arrival->announced < 2;
    }
    for (int r = 0; r < s->requirement_count; ++r) {
        Requirement *requirement = &s->requirements[r];
        if (requirement->departed) continue;
        int count = 0;
        for (int w = 0; w < s->wagon_count; ++w)
            count += s->wagons[w].state == SORTED && s->wagons[w].planned_for == requirement->id;
        if (count != requirement->wagon_count) continue;
        event(server, "FORM", "train=%d wagons=%d", requirement->id, count);
        for (int w = 0; w < s->wagon_count; ++w) {
            Wagon *wagon = &s->wagons[w];
            if (wagon->state != SORTED || wagon->planned_for != requirement->id) continue;
            --s->tracks[track_index(s, wagon->track_id)].occupied;
            wagon->state = DEPARTED;
            wagon->departure_id = requirement->id;
            wagon->track_id = -1;
        }
        requirement->departed = 1;
        server->progress = now_ms();
        event(server, "DEPART", "train=%d wagons=%d", requirement->id, count);
    }
    for (int r = 0; r < s->requirement_count; ++r)
        for (int w = 0; w < s->wagon_count; ++w)
            if (!s->requirements[r].departed && s->wagons[w].planned_for == s->requirements[r].id) pending = 1;
    int possible = 0, departed = 0;
    for (int w = 0; w < s->wagon_count; ++w) {
        Wagon *wagon = &s->wagons[w];
        departed += wagon->state == DEPARTED;
        if (wagon->state != WAITING || (pending && wagon->planned_for < 0)) continue;
        int source = -1, target = -1;
        for (int a = 0; a < s->arrival_count; ++a)
            if (s->arrivals[a].id == wagon->train_id) source = s->arrivals[a].track_id;
        for (int r = 0; r < s->requirement_count; ++r)
            if (s->requirements[r].id == wagon->planned_for) target = s->requirements[r].track_id;
        for (int t = 0; t < s->track_count; ++t) {
            Track *track = &s->tracks[t];
            if (strcmp(track->purpose, wagon->destination) || (target >= 0 && target != track->id)) continue;
            int occupied = track->occupied, other = 0;
            for (int l = 0; l < s->locomotive_count; ++l)
                if (server->jobs[l].phase && server->jobs[l].target == t) ++occupied;
            for (int v = 0; v < s->wagon_count; ++v) {
                Wagon *previous = &s->wagons[v];
                if (previous->planned_for == wagon->planned_for) continue;
                if (previous->state == SORTED && previous->track_id == track->id) other = 1;
                for (int l = 0; l < s->locomotive_count; ++l)
                    if (server->jobs[l].phase && server->jobs[l].target == t && server->jobs[l].wagon == v) other = 1;
            }
            if (other || occupied >= track->capacity) continue;
            int route = -1;
            for (int r = 0; r < s->route_count; ++r)
                if (s->routes[r].from_track_id == source && s->routes[r].to_track_id == track->id && free_route(s, r)) { route = r; break; }
            if (route < 0) continue;
            possible = 1;
            Peer *peer = NULL;
            for (int i = 0; i < MAX_PEERS; ++i)
                if (server->peers[i].io.fd >= 0 && server->peers[i].role == 1 && !server->peers[i].bad &&
                    !server->jobs[server->peers[i].loco].phase) { peer = &server->peers[i]; break; }
            if (!peer) continue;
            int l = peer->loco;
            Job *job = &server->jobs[l];
            *job = (Job){.wagon = w, .route = route, .target = t, .phase = 1,
                         .token = ++server->token, .earliest = now_ms() + (long long)s->coupling_duration * server->tick};
            Locomotive *loco = &s->locomotives[l];
            loco->wagon_id = wagon->id;
            loco->route_id = s->routes[route].id;
            loco->target_track_id = track->id;
            wagon->state = MOVING;
            wagon->locomotive_id = loco->id;
            s->routes[route].reserved_by = loco->id;
            ++server->active;
            if (server->active > server->peak) server->peak = server->active;
            event(server, "ASSIGN", "wagon=%d locomotive=%d track=%d", wagon->id, loco->id, track->id);
            event(server, "RESERVE", "route=%d locomotive=%d active=%d", s->routes[route].id, loco->id, server->active);
            if (queue_line(&peer->io, "JOB %u %lld %d %d %d\n", job->token,
                           (long long)s->coupling_duration * server->tick,
                           wagon->id, s->routes[route].id, track->id) < 0) peer->bad = 1;
            break;
        }
    }
    if (!future && !server->active) {
        if (departed == s->wagon_count) server->result = OK;
        else if (!possible) {
            event(server, "REMAINDER", "reason=selected_plan_exhausted remaining=%d", s->wagon_count - departed);
            server->result = REMAINDER;
        } else if (now_ms() - server->progress > 30000) {
            event(server, "ERROR", "reason=missing_worker");
            server->result = ERROR;
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 4 || argc > 6) {
        fprintf(stderr, "Usage: %s bind_address port scenario [tick_ms [until_units]]\n", argv[0]);
        return ERROR;
    }
    static Server server;
    Server *s = &server;
    s->tick = 100;
    int until = 0;
    if ((argc >= 5 && !number(argv[4], 1, 1000, &s->tick)) ||
        (argc == 6 && !number(argv[5], 0, MAX_NUMBER, &until))) return ERROR;
    char error[256];
    if (!load_scenario(argv[3], &s->s, error, sizeof(error))) { fprintf(stderr, "%s\n", error); return ERROR; }
    int listener = bind_udp(argv[1], argv[2]);
    if (listener < 0) { perror("listen"); return ERROR; }
    s->fd = open("station.log", O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (s->fd < 0) { perror("log"); close(listener); return ERROR; }
    for (int i = 0; i < MAX_PEERS; ++i) s->peers[i].io.fd = -1;
    struct sigaction action = {.sa_handler = interrupt_handler};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    s->result = -1;
    s->epoch = s->progress = now_ms();
    plan_trains(&s->s);
    event(s, "READY", "address=%s port=%s", argv[1], argv[2]);
    fflush(stdout);
    long long next_snapshot = 0;
    while (s->result < 0) {
        struct pollfd socket = {.fd = listener, .events = POLLIN};
        if (poll(&socket, 1, 20) < 0 && errno != EINTR) { s->result = ERROR; break; }
        if (interrupted) { s->result = INTERRUPTED; break; }
        if (until && now_ms() - s->epoch >= (long long)until * s->tick) { s->result = TIME_LIMIT; break; }
        for (int packet = 0; packet < 64 && (socket.revents & POLLIN); ++packet) {
            struct sockaddr_storage address = {0};
            socklen_t size = sizeof(address);
            char line[LINE_SIZE];
            ssize_t n = recvfrom(listener, line, sizeof(line), MSG_TRUNC,
                                 (struct sockaddr *)&address, &size);
            if (n < 0) break;
            if (n < 1 || n >= LINE_SIZE || line[n - 1] != '\n' ||
                memchr(line, 0, (size_t)n)) continue;
            line[n - 1] = 0;
            Peer *peer = NULL, *empty = NULL;
            for (int i = 0; i < MAX_PEERS; ++i) {
                Peer *p = &s->peers[i];
                if (p->io.fd < 0) {
                    if (!empty) empty = p;
                } else if (p->io.address_size == size && !memcmp(&p->io.address, &address, size)) {
                    peer = p;
                    break;
                }
            }
            if (!peer && empty) {
                peer = empty;
                *peer = (Peer){.io = {.fd = listener, .address = address, .address_size = size},
                               .loco = -1};
            }
            if (peer) {
                peer->connected = now_ms();
                if (!process_line(s, peer, line)) disconnect_peer(s, peer);
            }
        }
        for (int i = 0; i < MAX_PEERS; ++i) {
            Peer *p = &s->peers[i];
            if (p->io.fd < 0) continue;
            if (p->role == 1 && s->jobs[p->loco].phase &&
                now_ms() > s->jobs[p->loco].earliest + 5000) p->bad = 1;
            if (p->role == 2 && now_ms() - p->connected >= 3000) {
                p->role = 0;
                p->bad = 1;
                event(s, "OBSERVER_EXPIRED", "slot=%d", i);
            }
            if (p->role == 1) {
                Job *job = &s->jobs[p->loco];
                if (job->phase && now_ms() >= job->next_send) {
                    job->next_send = now_ms() + 200;
                    Locomotive *loco = &s->s.locomotives[p->loco];
                    Route *route = &s->s.routes[job->route];
                    int duration = (int)ceil(route->length / loco->speed);
                    if (duration < s->s.maneuver_duration) duration = s->s.maneuver_duration;
                    int queued;
                    if (job->phase == 1)
                        queued = queue_line(&p->io, "JOB %u %lld %d %d %d\n", job->token,
                            (long long)s->s.coupling_duration * s->tick,
                            loco->wagon_id, loco->route_id, loco->target_track_id);
                    else
                        queued = queue_line(&p->io, "MOVE %u %lld\n", job->token, (long long)duration * s->tick);
                    if (queued < 0) p->bad = 1;
                }
            }
            if (p->bad || flush_output(&p->io) < 0) disconnect_peer(s, p);
        }
        if (s->result >= 0) break;

        advance(s);
        if (!validate_state(&s->s, error, sizeof(error))) {
            event(s, "INVARIANT", "%s", error);
            s->result = INVARIANT_ERROR;
        }
        if (now_ms() >= next_snapshot) {
            for (int i = 0; i < MAX_PEERS; ++i)
                if (s->peers[i].io.fd >= 0 && s->peers[i].role == 2) snapshot(s, &s->peers[i]);
            next_snapshot = now_ms() + 200;
        }
    }
    int departed = 0;
    for (int w = 0; w < s->s.wagon_count; ++w) departed += s->s.wagons[w].state == DEPARTED;
    if (s->log_failed) s->result = ERROR;
    event(s, "SUMMARY", "result=%d departed=%d peak_active=%d", s->result, departed, s->peak);
    for (int i = 0; i < MAX_PEERS; ++i) if (s->peers[i].io.fd >= 0) {
        if (s->peers[i].role == 2) snapshot(s, &s->peers[i]);
        for (int repeat = 0; repeat < 3; ++repeat)
            queue_line(&s->peers[i].io, "STOP %d\n", s->result);
    }
    long long deadline = now_ms() + 1000;
    int pending;
    do {
        pending = 0;
        for (int i = 0; i < MAX_PEERS; ++i) if (s->peers[i].io.fd >= 0 && s->peers[i].io.queued) {
            if (flush_output(&s->peers[i].io) < 0) s->peers[i].io.fd = -1;
            else pending |= s->peers[i].io.queued != 0;
        }
        if (pending) poll(NULL, 0, 10);
    } while (pending && now_ms() < deadline);
    close(listener);
    if (close(s->fd) < 0) return ERROR;
    return s->result;
}

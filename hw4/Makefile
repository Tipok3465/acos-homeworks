CC = cc
CPPFLAGS = -D_POSIX_C_SOURCE=200809L
CFLAGS = -std=c17 -Wall -Wextra -Wpedantic -Werror
LDLIBS = -lm

.PHONY: all test clean
all: station-server station-client station-observer

station-server: server.c net.c scenario.c plan.c state.c station.h net.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(filter %.c,$^) $(LDLIBS) -o $@

station-client: client.c net.c station.h net.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(filter %.c,$^) -o $@

station-observer: client.c net.c station.h net.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -DOBSERVER $(filter %.c,$^) -o $@

tests: tests.c net.c net.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(filter %.c,$^) -o $@

test: all tests
	./tests
	timeout -k 3 40 sh test.sh

clean:
	rm -f station-server station-client station-observer tests

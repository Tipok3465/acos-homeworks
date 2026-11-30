#!/bin/sh
set -eu
scratch=$(mktemp -d)
pids=
cleanup() {
    for pid in $pids; do kill -TERM "$pid" 2>/dev/null || :; done
    for pid in $pids; do wait "$pid" 2>/dev/null || :; done
    rm -f "$scratch/server" "$scratch/observer1" "$scratch/observer2" "$scratch/observer3" "$scratch/client1" "$scratch/client2"
    rmdir "$scratch"
}
trap cleanup EXIT
port=$((30000 + $$ % 20000))
address=${STATION_TEST_ADDRESS:-127.0.0.1}

await_line() {
    attempts=0
    until grep -q "$1" "$2"; do
        kill -0 "$server"
        attempts=$((attempts + 1))
        test "$attempts" -lt 200
        sleep .01
    done
}

start() {
    ./station-server "$address" "$port" "$1" 30 > "$scratch/server" 2>&1 &
    server=$!
    pids="$pids $server"
    await_line 'event=READY' "$scratch/server"
}

clients() {
    ./station-client "$address" "$port" 1 > "$scratch/client1" &
    client1=$!
    ./station-client "$address" "$port" 2 > "$scratch/client2" &
    client2=$!
    pids="$pids $client1 $client2"
}

start examples/parallel.scenario
./station-observer "$address" "$port" > "$scratch/observer1" &
observer1=$!
./station-observer "$address" "$port" > "$scratch/observer2" &
observer2=$!
pids="$pids $observer1 $observer2"
clients
await_line '^TRACK ' "$scratch/observer1"
await_line '^TRACK ' "$scratch/observer2"
kill -TERM "$observer1"
status=0
wait "$observer1" || status=$?
test "$status" -eq 5
./station-observer "$address" "$port" > "$scratch/observer3" &
observer3=$!
pids="$pids $observer3"
wait "$server"
wait "$client1"
wait "$client2"
wait "$observer2"
wait "$observer3"
grep -q 'event=SUMMARY result=0 departed=2 peak_active=2' station.log
grep -q '^TRACK ' "$scratch/observer3"
grep -q 'event=SUMMARY result=0' "$scratch/observer2"
grep -q 'event=SUMMARY result=0' "$scratch/observer3"
pids=

start examples/conflicting.scenario
clients
wait "$server"
wait "$client1"
wait "$client2"
grep -q 'event=SUMMARY result=0 departed=2 peak_active=1' station.log
pids=

start examples/parallel.scenario
clients
await_line 'event=START .*locomotive=1 ' station.log
kill -TERM "$client1"
status=0
wait "$client1" || status=$?
test "$status" -eq 5
await_line 'event=DISCONNECT locomotive=1 assignment=rolled_back' station.log
./station-client "$address" "$port" 1 > "$scratch/client1" &
client1=$!
pids="$pids $client1"
wait "$server"
wait "$client1"
wait "$client2"
grep -q 'event=DISCONNECT locomotive=1 assignment=rolled_back' station.log
grep -q 'event=SUMMARY result=0 departed=2' station.log
test "$(grep -c 'event=PLACE ' station.log)" -eq 2
test "$(grep -c 'event=PLACE wagon=1 ' station.log)" -eq 1
test "$(grep -c 'event=PLACE wagon=2 ' station.log)" -eq 1
pids=

start examples/parallel.scenario
./station-observer "$address" "$port" > "$scratch/observer1" &
observer1=$!
pids="$pids $observer1"
clients
await_line '^TRACK ' "$scratch/observer1"
await_line 'event=START ' station.log
kill -TERM "$server"
status=0
wait "$server" || status=$?
test "$status" -eq 5
status=0
wait "$client1" || status=$?
test "$status" -eq 5
status=0
wait "$client2" || status=$?
test "$status" -eq 5
status=0
wait "$observer1" || status=$?
test "$status" -eq 5
pids=
echo 'TCP: parallel work, conflicts, multiple observers, client reconnect and shutdown passed.'

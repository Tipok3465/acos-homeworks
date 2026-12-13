import os
import select
import socket
import subprocess
import tempfile
import time
from pathlib import Path

root = Path(__file__).resolve().parent
processes = []


def launch(name, *args, output=subprocess.DEVNULL):
    child = subprocess.Popen([root / name, *map(str, args)], stdout=output)
    processes.append(child)
    return child


with tempfile.TemporaryDirectory() as directory:
    os.chdir(directory)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(("127.0.0.1", 0))
        target = probe.getsockname()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as proxy:
        proxy.bind(("127.0.0.1", 0))
        try:
            server = launch("station-server", *target, root / "examples/parallel.scenario", 300)
            log = Path("station.log")
            for attempt in range(100):
                if log.exists() and "event=READY" in log.read_text():
                    break
                time.sleep(.02)
            else:
                raise AssertionError("Server did not start")
            with open("first", "w") as first, open("second", "w") as second:
                observer = launch("station-observer", *target, output=first)
                one = launch("station-client", *proxy.getsockname(), 1)
                two = launch("station-client", *target, 2)
                replacement = None
                worker = None
                dropped = set()
                deadline = time.monotonic() + 15
                while server.poll() is None and time.monotonic() < deadline:
                    if replacement is None and "event=START" in log.read_text():
                        assert "SORTING STATION" in Path("first").read_text()
                        observer.kill()
                        observer.wait()
                        replacement = launch("station-observer", *target, output=second)
                    if not select.select([proxy], [], [], .02)[0]:
                        continue
                    packet, source = proxy.recvfrom(1024)
                    if source != target:
                        worker = source
                    destination = worker if source == target else target
                    command = packet.split()[0]
                    if command in {b"JOB", b"START", b"MOVE", b"DONE"} and command not in dropped:
                        dropped.add(command)
                        continue
                    proxy.sendto(packet, destination)
                    proxy.sendto(packet, destination)
                assert server.wait(timeout=1) == 0
                # Forward the final datagrams already queued by the server.
                while select.select([proxy], [], [], .05)[0]:
                    packet, source = proxy.recvfrom(1024)
                    if source == target:
                        proxy.sendto(packet, worker)
                assert one.wait(timeout=2) == two.wait(timeout=2) == replacement.wait(timeout=2) == 0
                assert dropped == {b"JOB", b"START", b"MOVE", b"DONE"}
                journal = log.read_text()
                assert journal.count("event=PLACE ") == 2
                assert all(journal.count(f"event=PLACE wagon={wagon} ") == 1 for wagon in (1, 2))
                assert "event=OBSERVER_EXPIRED" in journal
                assert "event=SUMMARY result=0 departed=2" in Path("second").read_text()
        finally:
            for child in processes:
                if child.poll() is None:
                    child.kill()
                child.wait()
print("UDP loss, duplicates, observer reconnect and expiry passed")

"""End-to-end ClientLib validation with the real Replikator and ClientLibTests.
Run from any directory: py -3 tests/run_client_validation.py
Requires an x64 Release build (or --configuration Debug) and free TCP port 6001.
Only the Python standard library is needed. All results go into a fresh directory.
"""
import argparse
import csv
from datetime import datetime
from pathlib import Path
import re
import socket
import subprocess
import sys
import threading
import time
import traceback

ROOT = Path(__file__).resolve().parents[1]
PEER_PORT = 6001


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


class Process:
    """Starts one owned process, drains output, and waits for fresh log lines."""
    def __init__(self, exe, args, label, directory):
        self.label = label
        self.log = directory / (label + ".log")
        self.lines = []
        self.changed = threading.Condition()
        self.finished = False
        self.p = subprocess.Popen(
            [str(exe), *map(str, args)], cwd=str(directory),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True, encoding="utf-8",
            errors="replace", bufsize=1,
        )
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        try:
            with self.log.open("w", encoding="utf-8") as log, self.p.stdout:
                for line in self.p.stdout:
                    log.write(line)
                    log.flush()
                    with self.changed:
                        self.lines.append(line.rstrip("\r\n"))
                        self.changed.notify_all()
        finally:
            with self.changed:
                self.finished = True
                self.changed.notify_all()

    def mark(self):
        with self.changed:
            return len(self.lines)

    def send(self, command):
        require(self.p.poll() is None, f"{self.label} is not running: {self.log}")
        start = self.mark()
        self.p.stdin.write(command + "\n")
        self.p.stdin.flush()
        return start

    def wait(self, pattern, start=0, timeout=20):
        regex = re.compile(pattern)
        deadline = time.monotonic() + timeout
        with self.changed:
            while True:
                for i in range(start, len(self.lines)):
                    if regex.search(self.lines[i]):
                        return i
                if self.finished:
                    raise RuntimeError(
                        f"{self.label} exited before {pattern!r}. See {self.log}"
                    )
                left = deadline - time.monotonic()
                if left <= 0:
                    tail = "\n".join(self.lines[-12:])
                    raise RuntimeError(
                        f"{self.label}: timeout waiting for {pattern!r}.\n{tail}\n"
                        f"See {self.log}"
                    )
                self.changed.wait(min(left, 0.25))

    def block(self, start, end):
        with self.changed:
            return self.lines[start:end + 1]

    def stop(self, command, timeout=20):
        require(self.p.poll() is None, f"{self.label} stopped unexpectedly")
        self.send(command)
        self.p.wait(timeout=timeout)
        self.reader.join(timeout=5)
        require(self.p.returncode == 0,
                f"{self.label} exited with {self.p.returncode}: {self.log}")
        self.p.stdin.close()

    def kill(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait(timeout=10)
        self.reader.join(timeout=5)
        if not self.p.stdin.closed:
            self.p.stdin.close()


def free_port(used):
    while True:
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        if port not in used:
            used.add(port)
            return port


def check_peer_port():
    try:
        with socket.socket() as probe:
            if hasattr(socket, "SO_EXCLUSIVEADDRUSE"):
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
            probe.bind(("0.0.0.0", PEER_PORT))
    except OSError as exc:
        raise RuntimeError(
            f"TCP port {PEER_PORT} is not free. Close manually started "
            "Replikator and ClientLibTests windows before running this test."
        ) from exc


def csv_rows(path):
    if not path.is_file():
        return []
    with path.open("r", encoding="utf-8-sig", newline="") as f:
        return list(csv.DictReader(f))


def number(lines, label):
    pattern = re.compile(r"^" + re.escape(label) + r":\s*(-?\d+)\s*$")
    results = [int(m.group(1)) for line in lines if (m := pattern.match(line))]
    require(len(results) == 1, f"Expected one integer field {label!r}: {lines}")
    return results[0]


def check_row(row, expected, source):
    for key, value in expected.items():
        require(row.get(key) == str(value),
                f"{source}: {key}={row.get(key)!r}, expected {value!r}")


class Validation:
    def __init__(self, binary, directory, count, timeout):
        self.binary = binary
        self.directory = directory
        self.count = count
        self.timeout = timeout
        self.owned = []
        self.used_ports = {PEER_PORT}
        self.results = []
        self.summary = directory / "validation_summary.csv"
        self.benchmark = directory / "replication_benchmarks.csv"
        self.latency = directory / "replication_latency.csv"
        self.left = self.right = self.sender = self.receiver = None

    def start(self, exe, args, name):
        process = Process(self.binary / exe, args, name, self.directory)
        self.owned.append(process)
        return process

    def replicator(self, port, role, name):
        args = [port, role]
        if role == "connect":
            args.append("127.0.0.1")
        p = self.start("Replikator.exe", args, name)
        p.wait(r"Replikator slusa na portu " + str(port) + r"$")
        return p

    def client(self, port, name):
        p = self.start("ClientLibTests.exe", [port], name)
        p.wait(r"^Service 5 registered\.$")
        p.wait(r"^\s*exit\s*$")
        return p

    def record(self, name, result, started, detail):
        self.results.append({
            "test": name, "result": result,
            "duration_s": round(time.monotonic() - started, 3),
            "detail": detail,
        })
        with self.summary.open("w", encoding="utf-8", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=["test", "result", "duration_s", "detail"])
            writer.writeheader()
            writer.writerows(self.results)
        print(f"[{result}] {name}: {detail}", flush=True)

    def case(self, name, function):
        started = time.monotonic()
        print(f"[RUN ] {name}", flush=True)
        try:
            detail = function()
        except Exception as exc:
            self.record(name, "FAIL", started, str(exc))
            raise
        self.record(name, "PASS", started, detail or "OK")

    def setup(self):
        check_peer_port()
        lp = free_port(self.used_ports)
        rp = free_port(self.used_ports)
        self.left = self.replicator(lp, "listen", "replicator-a")
        self.right = self.replicator(rp, "connect", "replicator-b")
        self.left.wait(r"Veza uspostavljena")
        self.right.wait(r"Veza uspostavljena")
        self.left.wait(r"Heartbeat OK")
        self.right.wait(r"Heartbeat OK")
        self.sender = self.client(lp, "client-a")
        self.receiver = self.client(rp, "client-b")
        return f"registered service 5 on both peers; ports {lp}, {rp}"

    def api_boundaries(self):
        incoming = self.receiver.mark()
        start = self.sender.send("api boundaries")
        end = self.sender.wait(r"^API BOUNDARIES (PASSED|FAILED)$", start, 30)
        lines = self.sender.block(start, end)
        require(lines[-1] == "API BOUNDARIES PASSED", "ClientLib API boundary check failed: " + "; ".join(lines))
        self.stats(self.receiver)
        first = self.receiver.wait(r"^\[RECEIVED\]\s*$", incoming, 10)
        self.receiver.wait(r"^\[RECEIVED\]\s*$", first + 1, 10)
        return "invalid arguments, registration, request IDs and zero SYNC/ASYNC payloads verified"

    def stats(self, client):
        start = client.send("stats")
        end = client.wait(r"^Order errors: \d+$", start)
        lines = client.block(start, end)
        return {k: number(lines, v) for k, v in (
            ("received", "Received"), ("invalid", "Invalid payloads"),
            ("order_errors", "Order errors"))}

    def reset(self, client):
        start = client.send("reset")
        client.wait(r"^Receiver statistics reset\.$", start)

    def delay(self, client, milliseconds):
        start = client.send(f"delay {milliseconds}")
        client.wait(r"^Receive delay: " + str(milliseconds) + r" ms$", start)

    def begin_batch(self, src, mode, count, size):
        before = (len(csv_rows(self.benchmark)), len(csv_rows(self.latency)))
        start = src.send(f"batch {mode} {count} {size}")
        return start, before

    def finish_batch(self, src, mode, count, size, token, expect_pass):
        start, before = token
        verdict_index = src.wait(r"^BATCH (PASSED|FAILED)$", start, self.timeout)
        lines = src.block(start, verdict_index)
        verdict = lines[-1]
        # The final prompt/read flushes stdout; the stats command is a barrier
        # after both CSV streams have been closed in RunBatch.
        src.wait(r"^Results saved to replication_benchmarks\.csv$", verdict_index, 15)
        self.stats(src)
        b, l = csv_rows(self.benchmark), csv_rows(self.latency)
        require(len(b) == before[0] + 1 and len(l) == before[1] + 1,
                "Expected exactly one new benchmark and latency row")
        accepted = number(lines, "Accepted")
        confirmed = number(lines, "Confirmed")
        failed = number(lines, "Failed")
        rejected = number(lines, "Rejected")
        measured = number(lines, "Confirmation latency samples")
        not_submitted = number(lines, "Not submitted")
        require(number(lines, "Requested") == count, "Requested count mismatch")
        require(accepted + rejected + not_submitted == count,
                "Batch submission accounting mismatch")
        require(accepted == confirmed + failed, "Unfinished accepted requests")
        if mode == "async":
            require(number(lines, "Outstanding") == 0, "Outstanding requests remain")
        require(measured == confirmed, "Missing confirmation latency samples")
        common = dict(mode=mode.upper(), payload_bytes=size, requested=count,
                      confirmed=confirmed, passed=int(expect_pass))
        check_row(b[-1], dict(common, accepted=accepted, failed=failed, rejected=rejected),
                  "benchmark CSV")
        check_row(l[-1], dict(common, measured=measured), "latency CSV")
        if expect_pass:
            require(verdict == "BATCH PASSED" and
                    accepted == confirmed == count and failed == rejected == 0,
                    f"Unexpected batch failure: {verdict}, {confirmed}/{count}")
        else:
            require(verdict == "BATCH FAILED" and confirmed < count and failed > 0,
                    "Disconnect did not interrupt an accepted request as expected")
        return b[-1]

    def good_batch(self, mode, count, size, src=None, dst=None):
        src = self.sender if src is None else src
        dst = self.receiver if dst is None else dst
        self.reset(dst)
        token = self.begin_batch(src, mode, count, size)
        row = self.finish_batch(src, mode, count, size, token, True)
        stats = self.stats(dst)
        require(stats == dict(received=count, invalid=0, order_errors=0),
                f"Receiver verification failed: {stats}")
        return f"{count}/{count} confirmed and verified; {row['throughput_mib_s']} MiB/s"

    def queue_stress(self):
        self.delay(self.receiver, 5)
        start = self.sender.send("queue reset")
        self.sender.wait(r"^Queue statistics reset\.$", start)
        detail = self.good_batch("async", 1000, 64)
        start = self.sender.send("queue stats")
        end = self.sender.wait(r"^QUEUE STRESS (PASSED|NOT PASSED)$", start, 15)
        lines = self.sender.block(start, end)
        require(lines[-1] == "QUEUE STRESS PASSED", "Queue stress failed")
        self.stats(self.sender)  # CSV write barrier
        initial = number(lines, "Initial capacity")
        current = number(lines, "Current capacity")
        peak = number(lines, "Peak capacity")
        grows = number(lines, "Grow operations")
        shrinks = number(lines, "Shrink operations")
        require(initial == current and peak > initial and grows > 0 and shrinks > 0
                and number(lines, "Current count") == 0
                and number(lines, "Current queued bytes") == 0
                and number(lines, "Dropped events") == 0, "Queue invariants failed")
        events = csv_rows(self.directory / "queue_resize_events.csv")
        require(len(events) >= 4 and events[0]["event"] == "START"
                and events[-1]["event"] == "END", "Queue trace missing start/end")
        require(sum(e["event"] == "GROW" for e in events) == grows and
                sum(e["event"] == "SHRINK" for e in events) == shrinks,
                "Queue event counters do not match CSV")
        check_row(events[-1], dict(new_capacity=initial, count=0, queued_bytes=0),
                  "queue CSV end")
        capacity, last_time = initial, -1
        for event in events:
            old = int(event["old_capacity"])
            new = int(event["new_capacity"])
            stamp = int(event["timestamp_ms"])
            kind = event["event"]
            require(old == capacity and stamp >= last_time, "Inconsistent queue trace")
            count = int(event["count"])
            queued_bytes = int(event["queued_bytes"])
            require(0 <= count <= new and queued_bytes == count * 64,
                    "Inconsistent queue occupancy")
            require((kind == "GROW" and new == old * 2 and count == old + 1) or
                    (kind == "SHRINK" and new == old // 2 and count < old // 4) or
                    (kind in ("START", "END") and new == old),
                    "Unexpected resize factor or threshold")
            capacity, last_time = new, stamp
        self.delay(self.receiver, 0)
        return f"{detail}; capacity {initial}->{peak}->{current}; grow={grows}, shrink={shrinks}"

    def disconnect(self):
        # Make the batch last long enough to interrupt it deterministically.
        self.delay(self.receiver, 25)
        self.reset(self.receiver)
        token = self.begin_batch(self.sender, "async", 1000, 64)
        deadline = time.monotonic() + 15
        while True:
            stats = self.stats(self.receiver)
            if stats["received"] > 0:
                require(stats["received"] < 1000, "Batch finished before interruption")
                break
            require(time.monotonic() < deadline, "Receiver did not start getting data")
            time.sleep(0.1)
        down_mark = self.left.mark()
        self.right.kill()  # deliberate abrupt loss, only our own process
        self.left.wait(r"Veza prekinuta", down_mark, 30)
        row = self.finish_batch(self.sender, "async", 1000, 64, token, False)
        for message in ("offline-sync", "async offline-async"):
            start = self.sender.send(message)
            end = self.sender.wait(r"^SendData status: \d+$", start)
            require(number(self.sender.block(start, end), "SendData status") == 7,
                    f"Offline send must return CLIENT_CONNECTION_LOST: {message}")
        self.receiver.stop("exit")
        return (f"expected BATCH FAILED: {row['confirmed']} confirmed, "
                f"{row['failed']} failed, no outstanding; offline SYNC/ASYNC status 7")

    def reconnect(self):
        new_port = free_port(self.used_ports)
        up_mark = self.left.mark()
        self.right = self.replicator(new_port, "connect", "replicator-b-recovered")
        self.left.wait(r"Veza uspostavljena", up_mark, 30)
        self.right.wait(r"Veza uspostavljena", timeout=30)
        self.left.wait(r"Heartbeat OK", up_mark, 30)
        self.right.wait(r"Heartbeat OK", timeout=30)
        self.receiver = self.client(new_port, "client-b-recovered")
        a = self.good_batch("sync", 100, 64, self.sender, self.receiver)
        b = self.good_batch("async", 100, 64, self.receiver, self.sender)
        return f"A->B SYNC: {a}; B->A ASYNC: {b}"

    def shutdown(self):
        self.receiver.stop("exit")
        self.sender.stop("exit")
        self.right.stop("q")
        self.left.stop("q")
        return "both clients and both active replicators exited normally"

    def run(self):
        try:
            self.case("startup_and_registration", self.setup)
            self.case("client_api_boundaries", self.api_boundaries)
            for size in (64, 65536):
                for mode in ("sync", "async"):
                    self.case(f"benchmark_{mode}_{size}",
                              lambda m=mode, s=size: self.good_batch(m, self.count, s))
            self.case("dynamic_queue_stress", self.queue_stress)
            self.case("disconnect_during_async", self.disconnect)
            self.case("reconnect_and_reverse_delivery", self.reconnect)
            self.case("graceful_shutdown", self.shutdown)
        finally:
            # Never kill unrelated applications; only handles created here.
            for process in reversed(self.owned):
                try:
                    process.kill()
                except Exception as exc:
                    print(f"Cleanup warning for {process.label}: {exc}", file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configuration", choices=["Release", "Debug"], default="Release")
    parser.add_argument("--count", type=int, default=10000,
                        help="Messages per performance test (1..10000)")
    parser.add_argument("--timeout", type=int, default=150,
                        help="Max seconds to wait for each batch")
    args = parser.parse_args()
    if not 1 <= args.count <= 10000:
        parser.error("--count must be between 1 and 10000")
    if args.timeout < 10:
        parser.error("--timeout must be at least 10 seconds")
    binary = ROOT / "x64" / args.configuration
    for name in ("Replikator.exe", "ClientLibTests.exe"):
        require((binary / name).is_file(),
                f"Missing {binary / name}; build x64 {args.configuration} first")
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    directory = ROOT / "measurements" / ("client-validation-" + stamp)
    directory.mkdir(parents=True, exist_ok=False)
    print(f"Results: {directory}", flush=True)
    suite = Validation(binary, directory, args.count, args.timeout)
    try:
        suite.run()
    except Exception:
        (directory / "failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        print(f"VALIDATION FAILED - see {directory}", file=sys.stderr, flush=True)
        traceback.print_exc()
        return 1
    print(f"ALL {len(suite.results)} TESTS PASSED", flush=True)
    print(f"Summary: {suite.summary}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

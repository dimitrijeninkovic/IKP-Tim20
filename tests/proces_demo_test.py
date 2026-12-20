"""End-to-end test of the actual Proces.exe CLI, using two real replicators."""
import argparse
from datetime import datetime
import re

from run_client_validation import (
    ROOT, PEER_PORT, Process, free_port, check_peer_port, require,
)


def send_checked(sender, receiver, mode, payload):
    received_start = receiver.mark()
    start = sender.send(mode + (" " + payload if payload else ""))
    if mode == "sync":
        sender.wait(r"^\[SYNC RESULT\] status=0 \(OK\)$", start, 15)
    else:
        index = sender.wait(
            r"^\[ASYNC SUBMIT\] requestId=[1-9]\d* status=1 \(OK_QUEUED\)$",
            start, 15,
        )
        request_id = re.search(r"requestId=(\d+)", sender.block(index, index)[0]).group(1)
        # The callback may arrive before the submit line; search from the send mark.
        sender.wait(r"^\[ASYNC RESULT\] requestId=" + request_id +
                    r" status=0 \(OK\)$", start, 15)
    expected = f"[RECEIVED] {len(payload.encode('ascii'))} bytes: {payload}"
    # An empty payload has a trailing space, retained by Process._read.
    receiver.wait("^" + re.escape(expected) + "$", received_start, 15)
    print(f"PASS: {sender.label} -> {receiver.label} {mode}", flush=True)
    return expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configuration", choices=["Debug", "Release"], default="Debug")
    args = parser.parse_args()
    binary = ROOT / "x64" / args.configuration
    for exe in ("Replikator.exe", "Proces.exe"):
        require((binary / exe).is_file(), f"Build required: {binary / exe}")

    check_peer_port()
    directory = ROOT / "measurements" / (
        "proces-demo-" + datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    )
    directory.mkdir(parents=True)
    owned = []
    used = {PEER_PORT}

    def start(exe, arguments, label):
        p = Process(binary / exe, arguments, label, directory)
        owned.append(p)
        return p

    def demo(port, service, label):
        p = start("Proces.exe", [port, service], label)
        p.wait(r"^Registrovan serviceId: " + str(service) + "$")
        p.wait(r"^READY$")
        return p

    try:
        port1, port2 = free_port(used), free_port(used)
        r1 = start("Replikator.exe", [port1, "listen"], "r1")
        r1.wait(r"Replikator slusa na portu " + str(port1) + "$")
        r2 = start("Replikator.exe", [port2, "connect", "127.0.0.1"], "r2")
        r2.wait(r"Replikator slusa na portu " + str(port2) + "$")
        for p in (r1, r2):
            p.wait(r"\[PEER\] Veza uspostavljena\.")

        a, b = demo(port1, 5, "a5"), demo(port2, 5, "b5")
        c, d = demo(port1, 8, "a8"), demo(port2, 8, "b8")
        expected = {p: [] for p in (a, b, c, d)}

        for sender, receiver, mode, payload in (
            (a, b, "sync", "hello from A5"),
            (b, a, "async", "reply from B5"),
            (c, d, "async", "message for ID 8"),
            (d, c, "sync", "reply from B8"),
            (a, b, "sync", ""),
            (b, a, "async", ""),
        ):
            expected[receiver].append(send_checked(sender, receiver, mode, payload))

        # Test normal logout using the original empty-line command.
        d.stop("")
        start_index = c.send("sync receiver absent")
        c.wait(r"^\[SYNC RESULT\] status=8 \(SERVICE_NOT_FOUND\)$", start_index, 15)
        print("PASS: absent remote service", flush=True)

        for p in (a, b, c):
            p.stop("exit")
        for p, wanted in expected.items():
            actual = [line for line in p.block(0, p.mark()) if line.startswith("[RECEIVED]")]
            require(actual == wanted, f"Wrong recipient, payload or order: {p.log}")

        for p in (r2, r1):
            p.stop("q")
        print("PASS: separate service IDs, clean logout and shutdown", flush=True)
        print("ALL PROCES DEMO TESTS PASSED", flush=True)
    finally:
        for p in reversed(owned):
            p.kill()
        print(f"Logs: {directory}", flush=True)


if __name__ == "__main__":
    main()

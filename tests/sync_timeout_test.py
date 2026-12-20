"""Client deadline regression using Proces.exe and a controlled TCP peer."""
import argparse
from datetime import datetime
import socket
import struct
import time

from run_client_validation import ROOT, Process, require


# Independent encoder/decoder for the public wire protocol.
def recv_exact(conn, size):
    data = bytearray()
    while len(data) < size:
        chunk = conn.recv(size - len(data))
        require(chunk, "Unexpected TCP EOF")
        data.extend(chunk)
    return bytes(data)


def read_frame(conn):
    length, = struct.unpack("!I", recv_exact(conn, 4))
    require(14 <= length <= 65550, "Invalid frame length")
    body = recv_exact(conn, length)
    kind, service, request, size, status = struct.unpack("!BIIIB", body[:14])
    require(size == length - 14, "Invalid payload size")
    return kind, service, request, status, body[14:]


def reply(conn, kind, service, request=0, status=0):
    conn.sendall(struct.pack("!IBIIIB", 14, kind, service, request, 0, status))


def open_client(exe, listener, directory, label):
    p = Process(exe, [listener.getsockname()[1], 5], label, directory)
    conn = None
    try:
        conn, _ = listener.accept()
        conn.settimeout(10)
        kind, service, request, status, payload = read_frame(conn)
        require((kind, service, status, payload) == (1, 5, 0, b""),
                "Expected registration")
        reply(conn, 5, service, request)
        reply(conn, 12, service)
        p.wait(r"^READY$")
        return p, conn
    except BaseException:
        if conn is not None:
            conn.close()
        p.kill()
        raise


def listen():
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
    listener.bind(("127.0.0.1", 0))
    listener.listen(1)
    listener.settimeout(10)
    return listener


def ack_timeout(exe, directory):
    with listen() as listener:
        p, conn = open_client(exe, listener, directory, "ack-timeout")
        try:
            started = time.monotonic()
            mark = p.send("sync late-ack")
            kind, service, request, status, payload = read_frame(conn)
            require((kind, service, status, payload) == (2, 5, 0, b"late-ack"),
                    "Unexpected first SYNC frame")
            p.wait(r"^\[SYNC RESULT\] status=6 \(TIMEOUT\)$", mark, 5.5)
            elapsed = time.monotonic() - started
            require(4.8 <= elapsed <= 5.5, f"Expected ~5 s, got {elapsed:.3f} s")
            print(f"PASS: missing ACK: CLIENT_TIMEOUT after {elapsed:.3f} s",
                  flush=True)

            # Late ACK must not complete a later request.
            mark = p.send("sync next")
            kind2, service2, request2, status2, payload2 = read_frame(conn)
            require((kind2, service2, status2, payload2) == (2, 5, 0, b"next")
                    and request2 != request, "Unexpected second SYNC frame")
            reply(conn, 5, service, request)
            time.sleep(0.3)
            require(not any(line.startswith("[SYNC RESULT]")
                            for line in p.block(mark, p.mark())),
                    "Late ACK completed the wrong request")
            reply(conn, 5, service2, request2)
            p.wait(r"^\[SYNC RESULT\] status=0 \(OK\)$", mark, 3)
            print("PASS: late ACK ignored; following SYNC succeeds", flush=True)

            p.send("exit")
            kind, service, request, status, payload = read_frame(conn)
            require((kind, service, status, payload) == (9, 5, 0, b""),
                    "Expected unregister")
            reply(conn, 5, service, request)
            p.p.wait(timeout=5)
            require(p.p.returncode == 0, "Unclean disconnect")
        finally:
            conn.close()
            p.kill()


def congested_send(exe, directory):
    with listen() as listener:
        p, conn = open_client(exe, listener, directory, "congested-send")
        try:
            # Do not read further bytes and do not ACK. The ASYNC worker
            # and SYNC call contend for the same outbound TCP stream.
            payload = "X" * 65536
            began = time.monotonic()
            for _ in range(64):
                mark = p.send("async " + payload)
                p.wait(r"^\[ASYNC SUBMIT\] requestId=[1-9]\d* status=1 "
                       r"\(OK_QUEUED\)$", mark, 3)
            require(time.monotonic() - began < 4.5,
                    "ASYNC preload too slow to exercise concurrent sending")

            started = time.monotonic()
            mark = p.send("sync under-pressure")
            idx = p.wait(r"^\[SYNC RESULT\] status=(6|7) ", mark, 5.5)
            elapsed = time.monotonic() - started
            require(elapsed <= 5.5, f"SYNC exceeded deadline: {elapsed:.3f} s")
            print(f"PASS: stalled receiver: {p.block(idx, idx)[0]}, "
                  f"{elapsed:.3f} s", flush=True)
            # No requirement to retain a connection after a partial frame.
            # Close the mock peer to allow any pending logout to complete.
            conn.close()
            p.stop("exit", timeout=10)
        finally:
            conn.close()
            p.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configuration", choices=["Debug", "Release"],
                        default="Release")
    args = parser.parse_args()
    exe = ROOT / "x64" / args.configuration / "Proces.exe"
    require(exe.is_file(), f"Build required: {exe}")
    directory = ROOT / "measurements" / (
        "sync-timeout-" + datetime.now().strftime("%Y%m%d-%H%M%S-%f"))
    directory.mkdir(parents=True)
    try:
        ack_timeout(exe, directory)
        congested_send(exe, directory)
        print("ALL SYNC TIMEOUT TESTS PASSED", flush=True)
    finally:
        print(f"Logs: {directory}", flush=True)


if __name__ == "__main__":
    main()

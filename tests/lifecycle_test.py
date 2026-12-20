"""Windows x64 resource and concurrent service checks. Requires psutil."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import csv
from pathlib import Path
import socket
import sys
import time

from forwarding_test import (send, expect, REGISTER, UNREGISTER, UP, ACK,
                             ASYNC, SYNC, DELIVER, ERROR, DOWN, HEADER, read_exact)
from heap_validation import start_pair, metrics, Console, BIN


def register(server, sid):
    sock = socket.create_connection(('127.0.0.1', int(server.port)), timeout=8)
    send(sock, REGISTER, 1, service=sid)
    expect(sock, ACK, 1, service=sid)
    expect(sock, UP, 0, service=sid)
    return sock


def cycle(server, sid):
    with register(server, sid) as sock:
        send(sock, UNREGISTER, 2, service=sid)
        expect(sock, ACK, 2, service=sid)


def exchange(pair, sid):
    a, b = pair
    for i in range(1, 51):
        for src, tag in ((a, b'A'), (b, b'B')):
            send(src, SYNC if i % 2 else ASYNC, i, tag + bytes([sid, i]), service=sid)
        for dst, tag in ((a, b'B'), (b, b'A')):
            expect(dst, DELIVER, i, tag + bytes([sid, i]), service=sid)
        for dst in (a, b):
            send(dst, ACK, i, service=sid)
        for src in (a, b):
            expect(src, ACK, i, service=sid)


def run(out):
    out.mkdir(parents=True, exist_ok=False)
    with ExitStack() as stack:
        log = csv.writer(stack.enter_context((out / 'cycles.csv').open('w', newline='')))
        log.writerow('phase,role,handles,threads,private_bytes,established,listeners'.split(','))
        left, right = start_pair(stack, out)
        servers = left, right

        def sample(phase):
            time.sleep(1)
            values = []
            for name, server in zip(('R1', 'R2'), servers):
                row = metrics(server)
                log.writerow([phase, name, *row])
                print(phase, name, *row, flush=True)
                assert row[3:] == (1, 2 if server == left else 1)
                values.append(row)
            return values

        for server in servers:
            cycle(server, 5)
        before = sample('warm')
        for run_id in range(5):
            for _ in range(50):
                for server in servers:
                    cycle(server, 5)
            sample(f'cycle{run_id + 1}')

        with ExitStack() as clients, ThreadPoolExecutor(4) as pool:
            jobs = []
            for sid in (5, 8, 17, 21):
                pair = [clients.enter_context(register(s, sid)) for s in servers]
                jobs.append((pair, sid))
            tasks = [pool.submit(exchange, *job) for job in jobs]
            for task in tasks:
                task.result(timeout=30)
        after = sample('duplex')
        for old, new in zip(before, after):
            assert new[0] <= old[0] + 2 and new[1] <= old[1] + 1, (old, new)

        # Terminate a real receiver before it can ACK, then reuse the same ID.
        receiver = Console(stack, out, BIN / 'ClientLibTests.exe', right.port)
        receiver.until('Service 5 registered')
        receiver.command('delay 1000')
        receiver.until('Receive delay')
        with register(left, 5) as src:
            send(src, ASYNC, 77, b'slow')
            time.sleep(.2)
            receiver.p.kill()
            receiver.p.wait(5)
            expect(src, ERROR, 77, status=9)
            with register(right, 5) as dst:
                send(src, SYNC, 77, b'retry')
                expect(dst, DELIVER, 78, b'retry')
                send(dst, ACK, 78)
                expect(src, ACK, 77)
                # Leave requests open in both directions during shutdown.
                for seq in range(101, 121):
                    send(src, ASYNC, seq, b'A')
                    send(dst, SYNC, seq, b'B')
                    expect(src, DELIVER, seq, b'B')
                    expect(dst, DELIVER, seq, b'A')
                right.stop('q')
                errors = {HEADER.unpack(read_exact(src, HEADER.size)) for _ in range(20)}
                assert errors == {(14, ERROR, 5, seq, 0, 9) for seq in range(101, 121)}, errors
                expect(src, DOWN, 0, status=7)
                assert dst.recv(1) == b''
                left.stop('q')
                assert src.recv(1) == b''
        print('PASS: registration cycles, isolated duplex services, process loss, pending shutdown')


if __name__ == '__main__':
    run(Path(sys.argv[1]).resolve())

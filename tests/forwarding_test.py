"""Run after Debug x64 build with peer port 6001 free."""
from contextlib import ExitStack
import re
import socket
import struct
import time

from peer_test import Server

REGISTER, SYNC, ASYNC, DELIVER, ACK, ERROR, _, _, UNREGISTER = range(1, 10)
DOWN, UP = 11, 12
HEADER = struct.Struct('!IBiIIB')


def send(sock, kind, seq, data=b'', service=5, status=0):
    sock.sendall(HEADER.pack(14 + len(data), kind, service, seq, len(data), status) + data)


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        part = sock.recv(size - len(data))
        assert part, 'unexpected disconnect'
        data.extend(part)
    return bytes(data)


def expect(sock, kind, seq, data=b'', service=5, status=0):
    header = HEADER.unpack(read_exact(sock, HEADER.size))
    assert header == (14 + len(data), kind, service, seq, len(data), status), header
    assert read_exact(sock, len(data)) == data


def main():
    with ExitStack() as stack:
        def start(role):
            server = Server(role)
            stack.callback(server.cleanup)
            server.wait('Replikator slusa')
            server.port = int(re.search(r'slusa na portu (\d+)', ''.join(server.lines))[1])
            return server

        def client(server, service=5):
            sock = stack.enter_context(socket.create_connection(('127.0.0.1', server.port), 8))
            if service:
                send(sock, REGISTER, 1, service=service)
                expect(sock, ACK, 1, service=service)
                expect(sock, UP, 0, service=service)
            return sock

        left = start('listen')
        right = start('connect')
        for server in (left, right):
            server.wait('Veza uspostavljena')
        a, b = client(left), client(right)
        outsider = client(left, 0)
        send(outsider, SYNC, 1, b'x')
        expect(outsider, ERROR, 1, status=11)
        send(a, SYNC, 2, b'x', service=8)
        expect(a, ERROR, 2, service=8, status=11)
        c = client(left, 8)
        send(c, SYNC, 3, b'x', service=8)
        expect(c, ERROR, 3, service=8, status=8)

        # Neither handler may wait for the first ACK. Both directions
        # reuse all keys and the receiver answers in reverse order.
        for src, dst in ((a, b), (b, a)):
            for i in range(10, 30):
                payload = bytes([i, 0, 255]) + (b'x' * 65533 if i == 10 else b'')
                send(src, SYNC, i, payload)
                expect(dst, DELIVER, i, payload)
        send(outsider, ACK, 10)
        for src, dst in ((a, b), (b, a)):
            for i in reversed(range(10, 30)):
                send(dst, ACK, i)
                expect(src, ACK, i)
        print('PASS: sync duplex, reverse ACKs, ownership, missing service', flush=True)
        d = client(right, 8)
        send(a, ASYNC, 31, b'async')
        send(c, SYNC, 31, b'other', service=8)
        expect(b, DELIVER, 31, b'async')
        expect(d, DELIVER, 31, b'other', service=8)
        send(d, ERROR, 31, service=8, status=12)
        expect(c, ERROR, 31, service=8, status=12)
        send(b, ACK, 31)
        expect(a, ACK, 31)

        send(a, SYNC, 32, b'wait')
        expect(b, DELIVER, 32, b'wait')
        started = time.monotonic()
        expect(a, ERROR, 32, status=6)
        assert 4.5 < time.monotonic() - started < 7
        send(b, ACK, 32)  # late ACK must not produce another result
        send(a, ASYNC, 33, b'drop')
        expect(b, DELIVER, 33, b'drop')
        b.close()
        expect(a, ERROR, 33, status=9)
        b = client(right)
        send(a, SYNC, 34, b'unregister')
        expect(b, DELIVER, 34, b'unregister')
        send(b, UNREGISTER, 35)
        expect(b, ACK, 35)
        expect(a, ERROR, 34, status=9)
        print('PASS: async, distinct services, error, timeout, disconnect and unregister', flush=True)

        send(c, ASYNC, 36, b'peer', service=8)
        expect(d, DELIVER, 36, b'peer', service=8)
        right.stop()
        left.wait('Veza prekinuta')
        # Graceful stop can notify about the receiver before closing the peer.
        expect(a, DOWN, 0, status=7)
        pair = [HEADER.unpack(read_exact(c, HEADER.size)) for _ in range(2)]
        pair.remove((14, DOWN, 8, 0, 0, 7))
        result = pair[0]
        assert result[:-1] == (14, ERROR, 8, 36, 0) and result[-1] in (7, 9), result
        send(a, SYNC, 37, b'offline')
        expect(a, ERROR, 37, status=7)
        right = start('connect')
        left.wait('Veza uspostavljena', count=2)
        expect(a, UP, 0)
        expect(c, UP, 0, service=8)
        b = client(right)
        send(b, ASYNC, 38, b'back')
        expect(a, DELIVER, 38, b'back')
        send(a, ACK, 38)
        expect(b, ACK, 38)
        send(a, SYNC, 39, b'old')
        expect(b, DELIVER, 39, b'old')
        send(a, UNREGISTER, 40)
        expect(a, ACK, 40)
        a.close()
        a = client(left)
        send(a, ASYNC, 39, b'new')
        expect(b, DELIVER, 40, b'new')
        send(b, ERROR, 39, status=12)
        send(b, ACK, 40)
        expect(a, ACK, 39)
        # Reuse the very same TCP socket and service ID with both directions
        # pending. Late replies from the old registration must be ignored.
        send(a, SYNC, 41, b'old out')
        send(b, ASYNC, 42, b'old in')
        expect(b, DELIVER, 41, b'old out')
        expect(a, DELIVER, 42, b'old in')
        send(a, UNREGISTER, 50)
        expect(a, ACK, 50)
        expect(b, ERROR, 42, status=9)
        send(a, REGISTER, 51)
        expect(a, ACK, 51)
        expect(a, UP, 0)
        send(a, SYNC, 41, b'new out')
        send(b, ASYNC, 42, b'new in')
        expect(b, DELIVER, 42, b'new out')
        expect(a, DELIVER, 43, b'new in')
        send(a, ERROR, 42, status=12)
        send(b, ERROR, 41, status=12)
        send(a, ACK, 43)
        send(b, ACK, 42)
        expect(a, ACK, 41)
        expect(b, ACK, 42)
        print('PASS: same-socket re-registration with late duplex replies', flush=True)

        send(a, SYNC, 44, b'shutdown')
        expect(b, DELIVER, 44, b'shutdown')
        left.stop()
        right.stop()
        print('PASS: peer loss, recovery and shutdown with outstanding requests')


if __name__ == '__main__':
    main()

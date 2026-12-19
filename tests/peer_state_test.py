"""Peer state ordering with real replicators. Requires free port 6001."""
from contextlib import ExitStack
import re
import socket

from forwarding_test import (ACK, ASYNC, DELIVER, DOWN, ERROR, REGISTER,
                             UNREGISTER, UP, Server, expect, send)


def main():
    with ExitStack() as stack:
        def start(role):
            server = Server(role)
            stack.callback(server.cleanup)
            server.wait('Replikator slusa')
            server.port = int(re.search(r'slusa na portu (\d+)', ''.join(server.lines))[1])
            return server

        def connect(server):
            return stack.enter_context(socket.create_connection(('127.0.0.1', server.port), 12))

        def register(sock, sid, state):
            send(sock, REGISTER, 1, service=sid)
            expect(sock, ACK, 1, service=sid)
            expect(sock, state, 0, service=sid, status=7 if state == DOWN else 0)

        left = start('listen')
        for typ, seq, sid, status, data in (
                (10, 0, 5, 0, b''), (13, 0, 5, 0, b''), (DOWN, 0, 5, 0, b''),
                (UP, 1, 5, 0, b''), (DOWN, 0, 0, 7, b''), (UP, 0, 5, 0, b'x')):
            with connect(left) as invalid:
                send(invalid, typ, seq, data, sid, status)
                try:
                    assert invalid.recv(1) == b''
                except ConnectionResetError:
                    pass

        first, second, idle = (connect(left) for _ in range(3))
        register(first, 5, DOWN)
        register(second, 8, DOWN)
        send(idle, REGISTER, 1)
        expect(idle, ERROR, 1, status=2)
        right = start('connect')
        expect(first, UP, 0)
        expect(second, UP, 0, service=8)
        right.wait('Veza uspostavljena')
        remote = connect(right)
        register(remote, 5, UP)
        send(second, UNREGISTER, 2, service=8)
        expect(second, ACK, 2, service=8)
        send(first, ASYNC, 42, b'outstanding')
        expect(remote, DELIVER, 42, b'outstanding')
        right.cleanup()  # abrupt loss, no unregister
        expect(first, DOWN, 0, status=7)
        expect(first, ERROR, 42, status=7)
        register(second, 9, DOWN)
        register(idle, 8, DOWN)
        right = start('connect')
        for sock, sid in ((first, 5), (second, 9), (idle, 8)):
            expect(sock, UP, 0, service=sid)
        right.wait('Veza uspostavljena')
        remote = connect(right)
        register(remote, 5, UP)
        left.stop()
        expect(remote, DOWN, 0, status=7)
        left = start('listen')
        expect(remote, UP, 0)
        # An extra notification would precede the unregister result.
        send(remote, UNREGISTER, 3)
        expect(remote, ACK, 3)
        right.stop()
        left.stop()
        print('PASS: protocol validation, ACK before snapshot, multiple clients, abrupt loss, both reconnect directions')


if __name__ == '__main__':
    main()

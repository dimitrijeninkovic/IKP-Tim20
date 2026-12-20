"""Peer integration tests. Requires Debug x64 build and free TCP port 6001."""
from pathlib import Path
import socket
import struct
import subprocess
import threading
import time

BIN = Path(__file__).resolve().parents[1] / 'x64' / 'Debug'

class Server:
    def __init__(self, role):
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
        args = [str(BIN / 'Replikator.exe'), str(port), role]
        if role == 'connect':
            args.append('127.0.0.1')
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True)
        self.lines = []
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
    def read(self):
        for line in self.p.stdout:
            self.lines.append(line)
    def count(self, text):
        return sum(text in line for line in self.lines)
    def wait(self, text, count=1, timeout=12):
        until = time.monotonic() + timeout
        while self.count(text) < count:
            assert self.p.poll() is None, ''.join(self.lines)
            assert time.monotonic() < until, (text, ''.join(self.lines))
            time.sleep(.05)
    def stop(self):
        if self.p.poll() is None:
            self.p.stdin.write('q')
            self.p.stdin.flush()
            self.p.wait(timeout=6)
        self.reader.join(timeout=1)
        assert self.p.returncode == 0, ''.join(self.lines)
    def cleanup(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()


def frame(s, typ, seq=0, status=0):
    s.sendall(struct.pack('!IBiIIB', 14, typ, 0, seq, 0, status))

def recv(s):
    data = b''
    while len(data) < 18:
        chunk = s.recv(18 - len(data))
        assert chunk, 'Unexpected disconnect'
        data += chunk
    length, typ, service, seq, size, status = struct.unpack('!IBiIIB', data)
    assert length == 14 and size == 0
    return typ, seq, status


def stop_during_hello():
    # Each fragment arrives before SO_RCVTIMEO, but a full HELLO would take
    # longer than Server.stop permits. The connector must interrupt the read.
    with socket.socket() as listener:
        listener.bind(('127.0.0.1', 6001))
        listener.listen()
        listener.settimeout(5)
        server = Server('connect')
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                assert recv(peer) == (7, 0, 0)
                reply = struct.pack('!IBiIIB', 14, 7, 0, 0, 0, 1)
                peer.sendall(reply[:1])
                done = threading.Event()

                def send_fragments():
                    for byte in reply[1:]:
                        if done.wait(.5):
                            return
                        try:
                            peer.sendall(bytes([byte]))
                        except OSError:
                            return

                writer = threading.Thread(target=send_fragments)
                writer.start()
                try:
                    server.stop()
                    assert not server.count('Veza uspostavljena'), ''.join(server.lines)
                finally:
                    done.set()
                    writer.join()
        finally:
            server.cleanup()
    print('PASS: shutdown interrupts partial HELLO without publishing a session', flush=True)


def main():
    stop_during_hello()
    servers = []
    try:
        r1 = Server('listen'); servers.append(r1)
        r1.wait('Replikator slusa')
        r2 = Server('connect'); servers.append(r2)
        for r in (r1, r2):
            r.wait('Veza uspostavljena')
            r.wait('Heartbeat OK')
        r1.stop()
        r2.wait('Veza prekinuta')
        r1 = Server('listen'); servers.append(r1)
        r1.wait('Replikator slusa')
        r2.wait('Veza uspostavljena', count=2)
        r1.wait('Heartbeat OK')
        r2.wait('Heartbeat OK', count=2)
        r2.stop(); r1.stop()
        print('PASS: HELLO, bidirectional heartbeat, disconnect, reconnect, graceful shutdown', flush=True)

        r1 = Server('listen'); servers.append(r1)
        r1.wait('Replikator slusa')
        with socket.create_connection(('127.0.0.1', 6001), timeout=8) as peer:
            frame(peer, 7)
            assert recv(peer) == (7, 0, 1)
            first = recv(peer)
            second = recv(peer)
            assert first[0] == second[0] == 8 and first[2] == second[2] == 0
            # Confirm the previous ping after a newer one has already arrived.
            frame(peer, 8, first[1], 1)
            r1.wait('Heartbeat OK', timeout=2)
            # Replayed/unknown confirmations must not reset the timeout.
            deadline = time.monotonic() + 19
            while r1.count('Heartbeat timeout') == 0 and time.monotonic() < deadline:
                try:
                    frame(peer, 8, first[1], 1)
                    frame(peer, 8, 0xFFFFFFFF, 1)
                except OSError:
                    break
                time.sleep(.2)
            r1.wait('Heartbeat timeout', timeout=2)
            assert r1.count('Heartbeat OK') == 1, ''.join(r1.lines)
            r1.wait('Veza prekinuta')
        r1.stop()
        print('PASS: delayed pong accepted; replay/unknown pong rejected; silent peer timeout', flush=True)
    finally:
        for server in servers:
            server.cleanup()

if __name__ == '__main__':
    main()

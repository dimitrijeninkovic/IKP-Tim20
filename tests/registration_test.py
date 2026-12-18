"""Run after building Debug|x64; uses only Python's standard library."""
from pathlib import Path
import socket
import struct
import subprocess
import time

BIN = Path(__file__).resolve().parents[1] / 'x64' / 'Debug'

def connect(port):
    return socket.create_connection(('127.0.0.1', port), timeout=2)

def request(s, kind, service, seq=1, data=b''):
    s.sendall(struct.pack('!IBiIIB', 14 + len(data), kind, service, seq, len(data), 0) + data)
    reply = b''
    while len(reply) < 18:
        chunk = s.recv(18 - len(reply))
        assert chunk, 'Connection closed before response'
        reply += chunk
    length, typ, sid, rid, size, status = struct.unpack('!IBiIIB', reply)
    assert (length, sid, rid, size) == (14, service, seq, 0)
    if kind == 1 and typ == 5:
        # Standalone server has no peer.
        notice = b''
        while len(notice) < 18:
            chunk = s.recv(18 - len(notice))
            assert chunk
            notice += chunk
        assert struct.unpack('!IBiIIB', notice) == (14, 11, service, 0, 0, 7)
    return typ, status

def main():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        port = probe.getsockname()[1]
    server = subprocess.Popen([str(BIN / 'Replikator.exe'), str(port)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    sockets = []
    client = None
    try:
        for _ in range(50):
            try:
                a = connect(port)
                break
            except OSError:
                time.sleep(.1)
        else:
            raise AssertionError('Server did not start')
        sockets.append(a)
        b = connect(port)
        sockets.append(b)
        assert request(a, 1, 5) == (5, 0)
        assert request(b, 1, 8) == (5, 0)
        c = connect(port)
        sockets.append(c)
        assert request(c, 1, 5) == (6, 2)
        assert request(a, 1, 6) == (6, 2)
        assert request(b, 9, 5) == (6, 11)
        assert request(a, 9, 5, data=b'x') == (6, 3)
        assert request(c, 1, 5) == (6, 2), 'Malformed unregister removed registration'
        assert request(a, 9, 5, 2) == (5, 0)
        assert request(c, 1, 5) == (5, 0)
        c.close()
        for _ in range(50):
            if request(a, 1, 5) == (5, 0):
                break
            time.sleep(.05)
        else:
            raise AssertionError('Disconnected registration was not removed')
        assert request(a, 9, 5, 3) == (5, 0)
        assert request(a, 1, 0) == (6, 3)
        client = subprocess.Popen([str(BIN / 'Proces.exe'), str(port), '5'],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 5
        while request(a, 1, 5) == (5, 0):
            assert request(a, 9, 5) == (5, 0)
            assert time.monotonic() < deadline, 'Client did not register'
            time.sleep(.05)
        duplicate = subprocess.run([str(BIN / 'Proces.exe'), str(port), '5'],
                                   input=b'\n', capture_output=True, timeout=5)
        assert duplicate.returncode == 1
        output, _ = client.communicate(b'\n', timeout=5)
        assert client.returncode == 0, output
        assert request(a, 1, 5) == (5, 0)
        # Shutdown must unblock a handler waiting for the rest of a frame.
        partial = connect(port)
        sockets.append(partial)
        partial.sendall(b'\x00')
        server.stdin.write(b'q')
        server.stdin.flush()
        server.wait(timeout=5)
        output, _ = server.communicate()
        assert server.returncode == 0, output
        for args in [('5001junk', '5'), (str(port), '5junk'), (str(port), '0')]:
            assert subprocess.run([str(BIN / 'Proces.exe'), *args], capture_output=True, timeout=5).returncode == 1
        print('PASS: registration, duplicates, ownership, malformed unregister, disconnect cleanup, Proces CLI, graceful shutdown')
    finally:
        for s in sockets:
            s.close()
        for process in (client, server):
            if process is not None and process.poll() is None:
                process.kill()
                print(process.communicate()[0].decode(errors="replace"))

if __name__ == '__main__':
    main()

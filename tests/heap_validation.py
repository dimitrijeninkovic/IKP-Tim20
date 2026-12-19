"""Windows x64. Run after building Debug, with psutil installed and port 6001 free."""
import argparse
import csv
import os
from pathlib import Path
import queue
import re
import socket
import subprocess
import threading
import time
from contextlib import ExitStack

import psutil

BIN = Path(__file__).resolve().parents[1] / 'x64' / 'Debug'


class Console:
    def __init__(self, stack, folder, exe, *args):
        self.lines = queue.Queue()
        self.p = subprocess.Popen([exe, *args], cwd=folder, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                  text=True, errors='replace')
        stack.callback(self.cleanup)
        self.process = psutil.Process(self.p.pid)
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.p.stdout:
            self.lines.put(line.rstrip())
        self.lines.put(None)

    def cleanup(self):
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        self.reader.join(3)

    def command(self, cmd):
        self.p.stdin.write(cmd + '\n')
        self.p.stdin.flush()

    def until(self, marker, timeout=15):
        deadline = time.monotonic() + timeout
        lines = []
        while True:
            try:
                line = self.lines.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                raise TimeoutError((marker, lines[-10:])) from None
            if line is None:
                raise RuntimeError((marker, lines[-10:]))
            lines.append(line)
            if marker in line:
                return '\n'.join(lines)

    def stop(self, command):
        self.command(command)
        assert self.p.wait(timeout=10) == 0
        assert not self.process.is_running()


def start_pair(stack, folder, server=BIN / 'Replikator.exe'):
    def start(*role):
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = str(probe.getsockname()[1])
        instance = Console(stack, folder, server, port, *role)
        instance.port = port
        instance.until('Replikator slusa')
        return instance

    left = start('listen')
    right = start('connect', '127.0.0.1')
    for node in (left, right):
        node.until('Veza uspostavljena')
    return left, right


def metrics(node):
    p = node.process
    sockets = p.net_connections(kind='tcp4')
    return (p.num_handles(), p.num_threads(), p.memory_info().private,
            sum(s.status == psutil.CONN_ESTABLISHED for s in sockets),
            sum(s.status == psutil.CONN_LISTEN for s in sockets))


def value(report, label):
    match = re.search(r'^' + re.escape(label) + r': (\d+)', report, re.M)
    assert match, report
    return int(match[1])


def batch(sender, receiver, mode, count, size):
    receiver.command('reset')
    receiver.until('Receiver statistics reset')
    sender.command('queue reset')
    sender.until('Queue statistics reset')
    sender.command(f'batch {mode} {count} {size}')
    sender.until('BATCH RESULTS', 180)
    report = sender.until('BATCH ', 10)
    assert 'BATCH PASSED' in report and value(report, 'Confirmed') == count, report
    if mode == 'async':
        assert value(report, 'Outstanding') == 0, report
    receiver.command('stats')
    stats = receiver.until('Order errors')
    assert value(stats, 'Received') == count, stats
    assert value(stats, 'Order errors') == value(stats, 'Invalid payloads') == 0, stats
    sender.command('queue stats')
    info = sender.until('QUEUE STRESS')
    assert value(info, 'Current count') == value(info, 'Current queued bytes') == 0, info
    assert value(info, 'Current capacity') == value(info, 'Initial capacity'), info
    return [mode, count, size, value(report, 'Confirmed'), value(stats, 'Received'),
            value(info, 'Peak capacity'), value(info, 'Current capacity'), value(info, 'Current count')]


def snapshot(tool, out, label, pid):
    path = out / (label + '.txt')
    result = subprocess.run([tool, f'-p:{pid}', '-f:' + path.name], cwd=out,
                            capture_output=True, timeout=90)
    log = path.read_text(errors='replace') if path.exists() else ''
    rows = re.findall(r'(?im)^\s*([0-9a-f]+) bytes \+ \w+ at \w+ by BackTrace([0-9a-f]+)', log)
    if result.returncode or not log or 'database is full' in log.lower():
        raise RuntimeError((label, result.stdout, result.stderr, log[-500:]))
    if not any(int(trace, 16) for _, trace in rows):
        raise ValueError('No usable backtraces in ' + str(path))
    return len(rows), sum(int(size, 16) for size, _ in rows), sum(int(t, 16) != 0 for _, t in rows)


def run(out, tool, count, rounds):
    out.mkdir(parents=True, exist_ok=False)
    with ExitStack() as stack:
        def table(name, header):
            writer = csv.writer(stack.enter_context((out / name).open('w', newline='')))
            writer.writerow(header.split())
            return writer

        if tool:
            heaps = table('heaps.csv', 'phase role pid blocks requested_bytes traced_blocks')
        resources = table('resources.csv', 'phase role pid handles threads private_bytes established listeners')
        batches = table('batches.csv', 'phase sender mode count bytes confirmed received peak capacity queued')
        binaries = BIN.parent / 'Umdh' if tool else BIN
        server, client = binaries / 'Replikator.exe', binaries / 'ClientLibTests.exe'
        if tool:
            os.environ['_NT_SYMBOL_PATH'] = str(binaries)
            os.environ['OANOCACHE'] = '1'
        left, right = start_pair(stack, out, server)
        a, b = [Console(stack, out, client, s.port) for s in (left, right)]
        for c in (a, b):
            c.until('Service 5 registered')
        nodes = dict(R1=left, R2=right, A=a, B=b)

        def measure(phase):
            time.sleep(1)
            for name, node in nodes.items():
                resources.writerow([phase, name, node.p.pid, *metrics(node)])
                if tool:
                    totals = snapshot(tool, out, f'{name}-{phase}', node.p.pid)
                    heaps.writerow([phase, name, node.p.pid, *totals])
            print('Measured', phase, flush=True)

        for n in range(rounds + 1):
            phase = 'warm' if n == 0 else f'round{n}'
            for mode, size in [('sync', 64), ('async', 4096)]:
                for name, src, dst in [('A', a, b), ('B', b, a)]:
                    row = batch(src, dst, mode, count if n else 100, size)
                    batches.writerow([phase, name, *row])
                    print(phase, name, *row, flush=True)
            measure(phase)
        for c in (a, b):
            c.stop('exit')
        for s in (left, right):
            s.stop('q')

    if tool:
        with (out / 'diffs.csv').open('w', newline='') as summary:
            writer = csv.writer(summary)
            writer.writerow(['role', 'phase', 'requested_delta', 'overhead_delta'])
            for name in nodes:
                for n in range(1, rounds + 1):
                    diff = subprocess.run([tool, '-d', f'{name}-warm.txt', f'{name}-round{n}.txt'],
                                          cwd=out, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                          check=True, timeout=90)
                    (out / f'{name}-diff{n}.txt').write_bytes(diff.stdout)
                    total = re.search(rb'Total (increase|decrease)\s*==\s*(\d+) requested\s*\+\s*(-?\d+) overhead',
                                      diff.stdout)
                    if not total:
                        raise ValueError('Check UMDH diff for ' + name)
                    sign = 1 if total[1] == b'increase' else -1
                    writer.writerow([name, n, sign * int(total[2]), sign * int(total[3])])
    print('PASS: both directions, queues drained, clean exit')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('output', type=Path)
    parser.add_argument('--umdh', type=Path)
    parser.add_argument('--count', type=int, default=1000)
    parser.add_argument('--rounds', type=int, default=3)
    args = parser.parse_args()
    run(args.output.resolve(), args.umdh.resolve() if args.umdh else None, args.count, args.rounds)

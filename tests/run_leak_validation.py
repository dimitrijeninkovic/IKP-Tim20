"""Repeatable Windows heap and process-resource investigation for IKP-Tim20.

Place beside run_client_validation.py in tests/. Run as administrator.
Uses the already-tested end-to-end harness, x64 Release executables and UMDH.
An execution success means evidence was collected, not proof of no leaks.
"""
import argparse
import csv
import ctypes
from datetime import datetime
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import traceback

from run_client_validation import ROOT, Validation, require

IMAGES = ("Replikator.exe", "ClientLibTests.exe")
UST = 0x1000
CLIENT_IMAGE = "ClientLibTests.exe"
TRACE_SIZE = "StackTraceDatabaseSizeInMB"
IFEO_ROOT = r"SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options"

# One coherent Process-category snapshot; use the numeric PID, not a name/#index.
COUNTER_QUERY = r"""
$ErrorActionPreference = "Stop"
$category = New-Object System.Diagnostics.PerformanceCounterCategory -ArgumentList "Process"
$data = $category.ReadCategory()
$rows = @(
    foreach ($instance in $data["ID Process"].Keys) {
        $processId = [long]$data["ID Process"][$instance].RawValue
        if ($processId -in $targetIds) {
            [PSCustomObject]@{
                pid = $processId
                handle_count = [long]$data["Handle Count"][$instance].RawValue
                thread_count = [long]$data["Thread Count"][$instance].RawValue
                private_bytes = [long]$data["Private Bytes"][$instance].RawValue
                working_set_bytes = [long]$data["Working Set"][$instance].RawValue
            }
        }
    }
)
ConvertTo-Json -InputObject $rows -Compress
"""


def decode(data):
    if data.startswith((b"\xff\xfe", b"\xfe\xff")):
        return data.decode("utf-16", errors="replace")
    if b"\x00" in data[:100]:
        return data.decode("utf-16-le", errors="replace")
    try:
        return data.decode("utf-8-sig")
    except UnicodeDecodeError:
        return data.decode("cp1252", errors="replace")


def run_logged(command, output, timeout=300, env=None):
    print("  " + Path(str(command[0])).name + " " + " ".join(map(str, command[1:])),
          flush=True)
    with output.open("wb") as f:
        result = subprocess.run([str(x) for x in command], stdout=f,
                                stderr=subprocess.STDOUT, timeout=timeout, env=env)
    require(result.returncode == 0,
            f"Command returned {result.returncode}; inspect {output.name}")
    return decode(output.read_bytes())


def ust_enabled(image):
    import winreg
    path = IFEO_ROOT + "\\" + image
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, path, 0,
                           winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as key:
            value, _ = winreg.QueryValueEx(key, "GlobalFlag")
    except FileNotFoundError:
        return False
    flags = int(value, 16) if isinstance(value, str) else int(value)
    return bool(flags & UST)

def read_trace_size():
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, IFEO_ROOT + "\\" + CLIENT_IMAGE,
                           0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as key:
            return winreg.QueryValueEx(key, TRACE_SIZE)
    except FileNotFoundError:
        return None


def restore_trace_size(previous):
    """Restore just the client image's trace size, not unrelated IFEO settings."""
    import winreg
    if read_trace_size() == previous:
        return
    path = IFEO_ROOT + "\\" + CLIENT_IMAGE
    with winreg.CreateKeyEx(winreg.HKEY_LOCAL_MACHINE, path, 0,
                            winreg.KEY_SET_VALUE | winreg.KEY_WOW64_64KEY) as key:
        if previous is None:
            try:
                winreg.DeleteValue(key, TRACE_SIZE)
            except FileNotFoundError:
                pass
        else:
            value, value_type = previous
            winreg.SetValueEx(key, TRACE_SIZE, 0, value_type, value)
    require(read_trace_size() == previous, "Client trace database size restoration failed")


def write_csv(path, rows):
    require(rows, f"No data for {path.name}")
    with path.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def heap_delta(text):
    # UMDH -d uses decimal numbers. Support both simple and detailed totals.
    # Never infer zero from an absent or unrecognized summary.
    number = r"[+-]?[ \t]*[0-9][0-9,]*"
    pattern = (
        r"^[ \t]*(?://[ \t]*)?Total[ \t]+(increase|decrease)[ \t]*==[ \t]*"
        + "(" + number + ")"
        + r"(?:[ \t]+requested[ \t]*\+[ \t]*(" + number + ")"
        + r"[ \t]+overhead[ \t]*=[ \t]*(" + number + "))?[ \t]*\r?$"
    )
    matches = re.findall(pattern, text, re.IGNORECASE | re.MULTILINE)
    if len(matches) != 1:
        return None
    direction, requested, overhead, total = matches[0]
    def as_int(value):
        return int(re.sub(r"[,\s]", "", value))
    if total:
        # Reject an internally inconsistent total rather than silently trusting it.
        if as_int(requested) + as_int(overhead) != as_int(total):
            return None
        n = as_int(total)
    else:
        n = as_int(requested)
    return -abs(n) if direction.lower() == "decrease" else n


def reanalyze(directory):
    """Reparse existing comparison reports without starting processes or UMDH."""
    directory = directory.resolve()
    def read_rows(filename):
        with (directory / filename).open(encoding="utf-8-sig", newline="") as f:
            return list(csv.DictReader(f))

    deltas = read_rows("heap_deltas.csv")
    summaries = read_rows("leak_summary.csv")
    captures = read_rows("umdh_capture_status.csv")
    require(deltas and summaries and captures, "Missing source data")
    available = {(r["process"], r["pid"], r["stage"]) for r in captures
                 if r["status"] == "OK"}
    for row in deltas:
        if row["status"] not in ("OK", "UNPARSED_TOTAL"):
            continue
        keys = {(row["process"], row["pid"], row["start"]),
                (row["process"], row["pid"], row["end"])}
        if not keys <= available:
            row.update(heap_delta_bytes="", parsed=0, status="MISSING_CAPTURE")
            continue
        name = row["comparison_file"]
        if not name or Path(name).name != name:
            row.update(heap_delta_bytes="", parsed=0, status="MISSING_COMPARISON")
            continue
        path = directory / name
        value = heap_delta(decode(path.read_bytes())) if path.is_file() else None
        row.update(heap_delta_bytes=value if value is not None else "",
                   parsed=int(value is not None),
                   status="OK" if value is not None else (
                       "UNPARSED_TOTAL" if path.is_file() else "MISSING_COMPARISON"))

    indexed = {(r["process"], r["pid"], r["start"], r["end"]): r for r in deltas}
    for row in summaries:
        values = []
        for column, first, second in (
            ("heap_delta_first", "baseline", "middle"),
            ("heap_delta_second", "middle", "final"),
            ("heap_delta_total", "baseline", "final"),
        ):
            result = indexed[(row["process"], row["pid"], first, second)]
            value = int(result["heap_delta_bytes"]) if result["status"] == "OK" else None
            row[column] = value if value is not None else ""
            values.append(value)
        complete = all(v is not None for v in values)
        row["umdh_coverage"] = "COMPLETE" if complete else "PARTIAL"
        row["review"] = ("UMDH_PARTIAL" if not complete else
                         "REVIEW_GROWTH" if any(v > 0 for v in values) else
                         "NO_NET_HEAP_GROWTH_DETECTED")
        total = values[-1]
        print(f"[RESULT] {row['process']}: heap "
              f"{'N/A' if total is None else str(total) + ' B'}, "
              f"handles {int(row['handle_count_delta']):+d}, "
              f"threads {int(row['thread_count_delta']):+d}; "
              f"{row['review']}, resources: {row['resource_review']}")
    write_csv(directory / "heap_deltas_reanalyzed.csv", deltas)
    write_csv(directory / "leak_summary_reanalyzed.csv", summaries)
    print(f"Reanalysis saved: {directory / 'leak_summary_reanalyzed.csv'}")
    print("Original measurements left unchanged.")
    return all(r["umdh_coverage"] == "COMPLETE" for r in summaries)


class LeakStudy:
    def __init__(self, args, directory, binary):
        self.args = args
        self.directory = directory
        self.binary = binary
        self.gflags = args.debuggers / "gflags.exe"
        self.umdh = args.debuggers / "umdh.exe"
        self.changed = []
        self.counter_rows = []
        self.delta_rows = []
        self.capture_rows = []
        self.trace_size_saved = False
        self.trace_size_previous = None
        self.batches = []
        self.suite = Validation(binary, directory, args.count, args.timeout)
        self.tools_env = os.environ.copy()
        cache = Path(os.environ.get("LOCALAPPDATA", str(directory))) / "IKP-UMDH-symbols"
        cache.mkdir(parents=True, exist_ok=True)
        self.tools_env["_NT_SYMBOL_PATH"] = f"{binary};srv*{cache}*https://msdl.microsoft.com/download/symbols"
        self.tools_env["OANOCACHE"] = "1"

    def enable_tracing(self):
        # Record the previous size before invoking GFlags (including absence).
        self.trace_size_previous = read_trace_size()
        self.trace_size_saved = True
        (self.directory / "client-trace-size-initial.json").write_text(
            json.dumps({"image": CLIENT_IMAGE, "value": self.trace_size_previous,
                        "requested_mb": self.args.trace_db_mb}), encoding="utf-8")
        status = []
        for image in IMAGES:
            already = ust_enabled(image)
            status.append({"image": image, "ust_preexisting": int(already)})
            write_csv(self.directory / "gflags_initial.csv", status)
            if not already:
                # Track before calling GFlags: also restore after partial failure.
                self.changed.append(image)
                run_logged([self.gflags, "/i", image, "+ust"],
                           self.directory / f"{image}-enable.log")
            require(ust_enabled(image), f"UST not active for {image}")
        print("UST enabled for both image names. Existing UST flags are preserved.", flush=True)
        if self.args.trace_db_mb:
            previous = self.trace_size_previous
            current = 64 if previous is None else int(previous[0])
            if current < self.args.trace_db_mb:
                run_logged([self.gflags, "/i", CLIENT_IMAGE, "/tracedb",
                            str(self.args.trace_db_mb)],
                           self.directory / "client-trace-size-set.log")
                selected = read_trace_size()
                require(selected is not None and int(selected[0]) == self.args.trace_db_mb,
                        "GFlags did not set the requested client trace database size")
                print(f"Client UST database limit: {self.args.trace_db_mb} MB (temporary)",
                      flush=True)

    def restore_tracing(self):
        clean = True
        for image in reversed(self.changed):
            try:
                if ust_enabled(image):
                    run_logged([self.gflags, "/i", image, "-ust"],
                               self.directory / f"{image}-restore.log")
                require(not ust_enabled(image), f"UST still enabled for {image}")
            except Exception as exc:
                clean = False
                print(f"RESTORE WARNING: {image}: {exc}", file=sys.stderr, flush=True)
        if self.trace_size_saved:
            try:
                restore_trace_size(self.trace_size_previous)
                print("Client trace database size restored.", flush=True)
            except Exception as exc:
                clean = False
                print(f"RESTORE WARNING: client trace database size: {exc}",
                      file=sys.stderr, flush=True)
        return clean

    def processes(self):
        s = self.suite
        return [s.left, s.right, s.sender, s.receiver]

    def workload(self, phase, cycles):
        s = self.suite
        for cycle in range(1, cycles + 1):
            print(f"[WORK] {phase} {cycle}/{cycles}", flush=True)
            for mode, size, src, dst in (
                ("sync", 64, s.sender, s.receiver),
                ("async", 65536, s.sender, s.receiver),
                ("sync", 65536, s.receiver, s.sender),
                ("async", 64, s.receiver, s.sender),
            ):
                detail = s.good_batch(mode, self.args.count, size, src, dst)
                print(f"  [PASS] {src.label} {mode} {size}: {detail}", flush=True)
                self.batches.append(dict(phase=phase, cycle=cycle, source=src.label,
                                         destination=dst.label, mode=mode, size=size,
                                         confirmed=self.args.count))
                write_csv(self.directory / "leak_workload.csv", self.batches)

    def counters(self, stage, measured_messages):
        procs = self.processes()
        ids = {p.p.pid: p.label for p in procs}
        script = "$targetIds = @(" + ",".join(map(str, ids)) + ")\n" + COUNTER_QUERY
        out = self.directory / f"{stage}-counter-query.json"
        result = subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive",
                                 "-Command", script], capture_output=True, timeout=45)
        out.write_bytes(result.stdout)
        (self.directory / f"{stage}-counter-errors.txt").write_bytes(result.stderr)
        require(result.returncode == 0, f"Performance counter query failed: {out.name}")
        rows = json.loads(decode(result.stdout))
        require(isinstance(rows, list) and len(rows) == len(ids)
                and {row["pid"] for row in rows} == set(ids),
                "Did not obtain one counter snapshot for each owned PID")
        for row in rows:
            self.counter_rows.append(dict(stage=stage, measured_messages=measured_messages,
                                          process=ids[row["pid"]], **row))
        write_csv(self.directory / "resource_snapshots.csv", self.counter_rows)

    def snapshot(self, stage, measured_messages):
        print(f"[SNAPSHOT] {stage}: {measured_messages} measured messages", flush=True)
        time.sleep(self.args.settle)
        require(all(p.p.poll() is None for p in self.processes()),
                "A target process exited before snapshot")
        self.counters(stage, measured_messages)
        for p in self.processes():
            output = self.directory / f"{p.label}-{stage}.txt"
            log = self.directory / f"{p.label}-{stage}-umdh.log"
            status, detail = "OK", ""
            try:
                diagnostic = run_logged([self.umdh, f"-p:{p.p.pid}", f"-f:{output}"],
                                        log, timeout=300, env=self.tools_env)
                require(output.is_file() and output.stat().st_size > 0,
                        f"Missing or empty UMDH dump: {output.name}")
                require(re.search(r"BackTrace", decode(output.read_bytes()), re.IGNORECASE),
                        f"No heap stack records in {output.name}; inspect UMDH log")
                require(not re.search(r"database is full|didn't find any allocations",
                                      diagnostic, re.IGNORECASE),
                        "UMDH reported incomplete stack data")
                print(f"  captured {p.label} (PID {p.p.pid})", flush=True)
            except Exception as exc:
                status = "UNAVAILABLE"
                text = decode(log.read_bytes()) if log.is_file() else ""
                detail = str(exc) + (" | " + " ".join(text.split())[:1500] if text else "")
                print(f"  [UMDH UNAVAILABLE] {p.label}: {detail}", flush=True)
            self.capture_rows.append(dict(stage=stage, process=p.label, pid=p.p.pid,
                                          status=status, detail=detail, dump=output.name,
                                          tool_log=log.name))
            write_csv(self.directory / "umdh_capture_status.csv", self.capture_rows)
            require(p.p.poll() is None, f"{p.label} exited during UMDH snapshot")

    def compare(self):
        available = {(r["pid"], r["stage"]) for r in self.capture_rows if r["status"] == "OK"}
        for p in self.processes():
            for first, second in (("baseline", "middle"), ("middle", "final"),
                                  ("baseline", "final")):
                a = self.directory / f"{p.label}-{first}.txt"
                b = self.directory / f"{p.label}-{second}.txt"
                output = self.directory / f"{p.label}-{first}-to-{second}.txt"
                delta, status, detail = None, "MISSING_CAPTURE", ""
                if {(p.p.pid, first), (p.p.pid, second)} <= available:
                    try:
                        result = run_logged([self.umdh, "-d", "-v", a, b], output,
                                            timeout=600, env=self.tools_env)
                        delta = heap_delta(result)
                        status = "OK" if delta is not None else "UNPARSED_TOTAL"
                    except Exception as exc:
                        status, detail = "COMPARE_ERROR", str(exc)
                        print(f"  [UMDH COMPARE UNAVAILABLE] {p.label}: {detail}", flush=True)
                self.delta_rows.append(dict(process=p.label, pid=p.p.pid, start=first,
                                            end=second, heap_delta_bytes=delta,
                                            parsed=int(delta is not None),
                                            status=status, detail=detail,
                                            comparison_file=output.name if output.is_file() else ""))
                write_csv(self.directory / "heap_deltas.csv", self.delta_rows)
        rows = []
        for p in self.processes():
            stage = {r["stage"]: r for r in self.counter_rows if r["pid"] == p.p.pid}
            heap = {(r["start"], r["end"]): r["heap_delta_bytes"]
                    for r in self.delta_rows if r["pid"] == p.p.pid}
            a, b, c = (stage[key] for key in ("baseline", "middle", "final"))
            row = dict(process=p.label, pid=p.p.pid,
                       heap_delta_first=heap[("baseline", "middle")],
                       heap_delta_second=heap[("middle", "final")],
                       heap_delta_total=heap[("baseline", "final")])
            for key in ("handle_count", "thread_count", "private_bytes", "working_set_bytes"):
                row.update({key + "_baseline": a[key], key + "_middle": b[key],
                            key + "_final": c[key], key + "_delta": c[key] - a[key]})
            # A positive delta is evidence to review, not a diagnosed leak.
            hs = [row["heap_delta_first"], row["heap_delta_second"], row["heap_delta_total"]]
            row["umdh_coverage"] = "PARTIAL" if any(x is None for x in hs) else "COMPLETE"
            row["resource_review"] = ("REVIEW_GROWTH" if (
                row["handle_count_delta"] > 0 or row["thread_count_delta"] > 0 or
                (row["private_bytes_middle"] > row["private_bytes_baseline"] and
                 row["private_bytes_final"] > row["private_bytes_middle"])) else
                "NO_PERSISTENT_GROWTH_DETECTED")
            row["review"] = ("UMDH_PARTIAL" if row["umdh_coverage"] == "PARTIAL" else
                             "REVIEW_GROWTH" if any(x > 0 for x in hs) else
                             "NO_NET_HEAP_GROWTH_DETECTED")
            rows.append(row)
            heap_display = "N/A" if row["heap_delta_total"] is None else f"{row['heap_delta_total']} B"
            print(f"[RESULT] {p.label}: heap {heap_display}, "
                  f"handles {row['handle_count_delta']:+d}, "
                  f"threads {row['thread_count_delta']:+d}; "
                  f"{row['review']}, resources: {row['resource_review']}", flush=True)
        write_csv(self.directory / "leak_summary.csv", rows)
        return all(r["umdh_coverage"] == "COMPLETE" for r in rows)

    def run(self):
        succeeded = False
        restored = False
        previous_oanocache = os.environ.get("OANOCACHE")
        try:
            self.enable_tracing()
            # Child executables inherit this setting; the parent is restored later.
            os.environ["OANOCACHE"] = "1"
            self.suite.setup()
            self.snapshot("startup", 0)  # diagnostic only; not the warmed baseline
            self.workload("warmup", 1)
            self.snapshot("baseline", 0)
            messages = 4 * self.args.count * self.args.cycles_per_phase
            self.workload("first", self.args.cycles_per_phase)
            self.snapshot("middle", messages)
            self.workload("second", self.args.cycles_per_phase)
            self.snapshot("final", 2 * messages)
            self.suite.shutdown()
            print("[PASS] graceful shutdown", flush=True)
            # Compare logs only after stopping the target processes.
            complete = self.compare()
            succeeded = True
        finally:
            for p in reversed(self.suite.owned):
                try:
                    p.kill()
                except Exception as exc:
                    print(f"Cleanup warning for {p.label}: {exc}", file=sys.stderr)
            if previous_oanocache is None:
                os.environ.pop("OANOCACHE", None)
            else:
                os.environ["OANOCACHE"] = previous_oanocache
            restored = self.restore_tracing()
        require(succeeded and restored, "Study incomplete or GFlags restoration failed")
        if complete:
            print("LEAK STUDY COMPLETED - review heap comparisons and resource deltas", flush=True)
        else:
            print("RESOURCE STUDY COMPLETED; UMDH PARTIAL - see umdh_capture_status.csv", flush=True)
        print(f"Summary: {self.directory / 'leak_summary.csv'}", flush=True)
        return complete


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    default_tools = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits" / "10" / "Debuggers" / "x64"
    parser.add_argument("--reanalyze", type=Path,
                        help="Reparse existing results without launching Windows tools")
    parser.add_argument("--debuggers", type=Path, default=default_tools)
    parser.add_argument("--count", type=int, default=10000)
    parser.add_argument("--cycles-per-phase", type=int, default=2)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--settle", type=int, default=3)
    parser.add_argument("--trace-db-mb", type=int, default=128,
                        help="Temporary minimum client UST limit in MB; 0 leaves it unchanged")
    args = parser.parse_args()
    if args.reanalyze is not None:
        return 0 if reanalyze(args.reanalyze) else 2
    require(1 <= args.count <= 10000 and args.cycles_per_phase >= 1
            and args.timeout >= 10 and args.settle >= 1
            and 0 <= args.trace_db_mb <= 256, "Invalid study parameters")
    require(os.name == "nt", "This script requires Windows.")
    require(ctypes.windll.shell32.IsUserAnAdmin(), "Run PowerShell as administrator.")
    binary = ROOT / "x64" / "Release"
    args.debuggers = args.debuggers.resolve()
    for exe in IMAGES:
        require((binary / exe).is_file(), f"Build Release x64: {exe} missing")
    for pdb in ("Replikator.pdb", "ClientLibTests.pdb", "ClientLib.pdb"):
        require((binary / pdb).is_file(), f"Missing symbols: {pdb}")
    for tool in ("gflags.exe", "umdh.exe"):
        require((args.debuggers / tool).is_file(), f"Missing tool: {args.debuggers / tool}")
    directory = ROOT / "measurements" / ("leak-study-" + datetime.now().strftime("%Y%m%d-%H%M%S-%f"))
    directory.mkdir(parents=True, exist_ok=False)
    print(f"Results: {directory}", flush=True)
    try:
        complete = LeakStudy(args, directory, binary).run()
    except BaseException:
        (directory / "failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        traceback.print_exc()
        print(f"LEAK STUDY INCOMPLETE: {directory}", file=sys.stderr, flush=True)
        return 1
    return 0 if complete else 2


if __name__ == "__main__":
    sys.exit(main())

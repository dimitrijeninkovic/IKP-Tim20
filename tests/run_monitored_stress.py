"""Run the two project stress tests with synchronized resource monitoring.

Windows only. Requires a current x64 Release build and the existing
run_client_validation.py and monitor_resources.ps1 in tests/.
No third-party Python dependencies. All files go into measurements/.
"""
import argparse
from collections import defaultdict
import csv
from datetime import datetime, timezone
import math
from pathlib import Path
import re
import shutil
import sys
import time
import traceback

from run_client_validation import ROOT, Validation, Process, csv_rows, require


def utc_now():
    return datetime.now(timezone.utc)


def timestamp(value):
    # PowerShell's round-trip format has seven fractional digits.
    # Older Python releases accept only three or six.
    value = re.sub(r"\.(\d+)(?=Z$|[+-]\d{2}:\d{2}$)",
                   lambda match: "." + match.group(1)[:6].ljust(6, "0"), value)
    if value.endswith("Z"):
        value = value[:-1] + "+00:00"
    dt = datetime.fromisoformat(value)
    require(dt.tzinfo is not None, f"Missing UTC offset: {value}")
    return dt.astimezone(timezone.utc)


def save_csv(path, rows):
    require(bool(rows), f"No data for {path.name}")
    with path.open("w", encoding="utf-8", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def counter_key(row):
    parts = [part for part in re.split(r"\\+", row["counter"].lower()) if part]
    return tuple(parts[-2:])


def valid_value(row):
    if row["status"] not in ("0", "1"):
        return None
    try:
        number = float(row["value"])
        return number if math.isfinite(number) and number >= 0 else None
    except (ValueError, TypeError):
        return None


def sample_coverage(rows, coverage, pids):
    values = {}
    for row in rows:
        value = valid_value(row)
        if value is not None:
            values[counter_key(row)] = value

    groups = {group: int(value) for (group, metric), value in values.items()
              if group.startswith("process(") and metric == "id process"}
    process_metrics = ("% processor time", "working set", "private bytes",
                       "thread count", "handle count")
    process_ok = (len(groups) == len(pids) and set(groups.values()) == pids and
                  all((group, metric) in values
                      for group in groups for metric in process_metrics))

    required = (("system", "context switches/sec"),
                ("processor(_total)", "% processor time"),
                ("memory", "available mbytes"),
                ("tcpv4", "segments/sec"),
                ("tcpv4", "segments sent/sec"),
                ("tcpv4", "segments received/sec"))
    network_ok = any(group.startswith("network interface(") and metric == "bytes total/sec"
                     for group, metric in values)
    system_ok = all(key in values for key in required) and network_ok

    coverage_pids = [int(row["process_id"]) for row in coverage]
    snapshots_ok = (len(coverage_pids) == len(pids) and set(coverage_pids) == pids
                    and all(row["snapshot_complete"] == "1" for row in coverage))
    rates_ok = snapshots_ok and all(row["rates_complete"] == "1" for row in coverage)
    if rates_ok:
        expected = {int(row["process_id"]): int(row["expected_threads"]) for row in coverage}
        seen = defaultdict(set)
        for row in rows:
            group, metric = counter_key(row)
            if group.startswith("thread(") and metric == "context switches/sec" and valid_value(row) is not None:
                instance = row["instance"].split("/")
                if len(instance) == 3:
                    seen[int(instance[1])].add(int(instance[2]))
        rates_ok = set(seen) == pids and all(len(seen[pid]) == expected[pid] for pid in pids)
    return process_ok, system_ok, snapshots_ok, rates_ok


def summarize_coverage(directory, phases, pids, seconds):
    monitor_dir = directory / "measurements"
    coverage = csv_rows(monitor_dir / "final-stress-thread-coverage.csv")
    counters = csv_rows(monitor_dir / "final-stress-counters.csv")
    require(coverage and counters, "Missing monitoring output")

    by_time = defaultdict(list)
    for row in counters:
        by_time[timestamp(row["timestamp"])].append(row)
    threads_by_time = defaultdict(list)
    for row in coverage:
        threads_by_time[timestamp(row["timestamp"])].append(row)

    times = sorted(by_time)
    require(len(times) == seconds, f"Expected {seconds} counter samples, found {len(times)}")
    require(set(times) == set(threads_by_time), "Counter/thread timestamps differ")
    checks = {ts: sample_coverage(by_time[ts], threads_by_time[ts], pids) for ts in times}

    results = []
    for phase in phases:
        start, end = timestamp(phase["start_utc"]), timestamp(phase["end_utc"])
        inside = [i for i, ts in enumerate(times) if start <= ts <= end]
        # A rate sample ending during a phase can partly describe the preceding
        # phase. Count fully contained consecutive intervals separately.
        full = [i for i in inside if i > 0 and times[i - 1] >= start]
        fully_covered = sum(all(checks[times[i]]) for i in full)
        covered = times[0] <= start and times[-1] >= end and fully_covered > 0
        results.append({
            "phase": phase["phase"],
            "duration_s": phase["duration_s"],
            "samples_inside": len(inside),
            "full_intervals": len(full),
            "complete_process_intervals": sum(checks[times[i]][0] for i in full),
            "complete_system_intervals": sum(checks[times[i]][1] for i in full),
            "complete_thread_snapshot_intervals": sum(checks[times[i]][2] for i in full),
            "complete_thread_rate_intervals": sum(checks[times[i]][3] for i in full),
            "fully_covered_intervals": fully_covered,
            "monitor_covers_phase": int(covered),
        })
    save_csv(directory / "phase_coverage.csv", results)
    for row in results:
        print(f"[COVERAGE] {row['phase']}: {row['fully_covered_intervals']}/"
              f"{row['full_intervals']} fully covered intervals", flush=True)
    require(all(row["monitor_covers_phase"] for row in results),
            "Incomplete phase monitoring: inspect phase_coverage.csv. "
            "If monitor ended too early, use a longer --seconds setting.")


def run(args, directory):
    binary = ROOT / "x64" / args.configuration
    for name in ("Replikator.exe", "ClientLibTests.exe"):
        require((binary / name).is_file(), f"Build x64 {args.configuration} first: {name}")
    powershell = shutil.which("powershell.exe")
    require(powershell, "Windows PowerShell was not found")
    monitor_script = ROOT / "tests" / "monitor_resources.ps1"
    require(monitor_script.is_file(), "Missing monitor_resources.ps1")

    suite = Validation(binary, directory, args.count, args.timeout)
    monitor = None
    phases = []

    def phase(name, function):
        require(monitor.p.poll() is None, "Monitor ended before workload finished; increase --seconds")
        before = len(csv_rows(suite.benchmark))
        start = utc_now()
        started = time.monotonic()
        status = "FAIL"
        try:
            suite.case(name, function)
            status = "PASS"
        finally:
            phases.append({
                "phase": name,
                "start_utc": start.isoformat(),
                "end_utc": utc_now().isoformat(),
                "duration_s": round(time.monotonic() - started, 3),
                "benchmark_first_row": before + 1,
                "benchmark_last_row": len(csv_rows(suite.benchmark)),
                "status": status,
            })
            save_csv(directory / "phase_intervals.csv", phases)

    def benchmark(mode, size):
        return "; ".join(suite.good_batch(mode, args.count, size)
                         for _ in range(args.repeats))

    try:
        suite.case("startup_and_registration", suite.setup)
        pids = {p.p.pid for p in (suite.left, suite.right, suite.sender, suite.receiver)}
        save_csv(directory / "process_roles.csv", [
            {"role": role, "pid": p.p.pid} for role, p in
            (("R1", suite.left), ("R2", suite.right),
             ("A", suite.sender), ("B", suite.receiver))
        ])

        # Scoped to this trusted local script, not a machine-wide policy change.
        monitor = Process(powershell, ["-NoProfile", "-ExecutionPolicy", "Bypass",
                          "-File", monitor_script, "-Seconds", args.seconds,
                          "-Label", "final-stress"], "monitor", directory)
        monitor.wait(r"Sample 2 / " + str(args.seconds) + r" - threads ", timeout=45)
        process_map = csv_rows(directory / "measurements" / "final-stress-process-map.csv")
        require(len(process_map) == 4 and
                {int(row["ProcessId"]) for row in process_map} == pids,
                "Monitoring must track exactly our four processes. "
                "Close other Replikator/ClientLibTests instances.")

        print("[MONITOR] Active. Starting both stress tests.", flush=True)
        for size in (64, 65536):
            for mode in ("sync", "async"):
                phase(f"benchmark_{mode}_{size}", lambda m=mode, s=size: benchmark(m, s))
        phase("dynamic_queue_stress", suite.queue_stress)

        print("[MONITOR] Workloads passed. Waiting for remaining monitoring samples; "
              "the four processes stay alive.", flush=True)
        monitor.p.wait(timeout=args.seconds * 3 + 30)
        monitor.reader.join(timeout=5)
        require(monitor.p.returncode == 0, "Monitoring process failed; see monitor.log")
        monitor.wait(r"^Monitoring completed\.$", timeout=5)
        suite.case("graceful_shutdown", suite.shutdown)
        summarize_coverage(directory, phases, pids, args.seconds)
        print("MONITORED STRESS TESTS PASSED", flush=True)
    finally:
        # Only stop processes created by this run, even on failure.
        for process in ([monitor] if monitor is not None else []) + list(reversed(suite.owned)):
            try:
                process.kill()
            except Exception as exc:
                print(f"Cleanup warning for {process.label}: {exc}", flush=True)


def reanalyze(directory):
    """Analyze previously captured data without launching processes."""
    require(directory.is_dir(), f"Results directory does not exist: {directory}")
    log = (directory / "monitor.log").read_text(encoding="utf-8-sig")
    match = re.search(r"^Collected samples:\s*(\d+)\s*/\s*(\d+)\s*$", log, re.M)
    require(match and int(match.group(1)) == int(match.group(2)) > 0
            and re.search(r"^Monitoring completed\.\s*$", log, re.M),
            "Monitoring completion could not be verified from monitor.log")
    phases = csv_rows(directory / "phase_intervals.csv")
    expected = {"benchmark_sync_64", "benchmark_async_64",
                "benchmark_sync_65536", "benchmark_async_65536",
                "dynamic_queue_stress"}
    require(len(phases) == len(expected) and
            {phase["phase"] for phase in phases} == expected and
            all(phase["status"] == "PASS" and
                timestamp(phase["end_utc"]) > timestamp(phase["start_utc"])
                for phase in phases), "Expected five successful workload phases")
    roles = csv_rows(directory / "process_roles.csv")
    pids = {int(row["pid"]) for row in roles}
    require(len(roles) == len(pids) == 4 and
            {row["role"] for row in roles} == {"R1", "R2", "A", "B"},
            "Expected four unique process roles")
    process_map = csv_rows(directory / "measurements" / "final-stress-process-map.csv")
    require(len(process_map) == 4 and {int(row["ProcessId"]) for row in process_map} == pids,
            "Captured process map does not match recorded roles")
    summarize_coverage(directory, phases, pids, int(match.group(2)))
    print("MONITORED STRESS REANALYSIS PASSED", flush=True)
    print("Original logs and measurements preserved; no processes launched.", flush=True)
    print("Note: this reanalysis does not verify graceful shutdown.", flush=True)
    print(f"Coverage summary: {directory / 'phase_coverage.csv'}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--configuration", choices=["Release", "Debug"], default="Release")
    parser.add_argument("--count", type=int, default=10000)
    parser.add_argument("--repeats", type=int, default=2,
                        help="Benchmark repetitions per phase")
    parser.add_argument("--seconds", type=int, default=75,
                        help="Number of 1-second monitoring samples")
    parser.add_argument("--timeout", type=int, default=150)
    parser.add_argument("--reanalyze", type=Path, metavar="RESULTS_DIR",
                        help="Analyze a completed monitoring capture without rerunning")
    args = parser.parse_args()
    if args.reanalyze is not None:
        try:
            reanalyze(args.reanalyze.resolve())
        except Exception:
            traceback.print_exc()
            print("MONITORED STRESS REANALYSIS INCOMPLETE", flush=True)
            return 1
        return 0
    if not 1 <= args.count <= 10000 or not 1 <= args.repeats <= 5:
        parser.error("count must be 1..10000 and repeats must be 1..5")
    if not 20 <= args.seconds <= 3600 or args.timeout < 10:
        parser.error("seconds must be 20..3600 and timeout >= 10")
    directory = ROOT / "measurements" / (
        "monitored-stress-" + datetime.now().strftime("%Y%m%d-%H%M%S-%f"))
    directory.mkdir(parents=True, exist_ok=False)
    print(f"Results: {directory}", flush=True)
    try:
        run(args, directory)
    except Exception:
        (directory / "failure.txt").write_text(traceback.format_exc(), encoding="utf-8")
        traceback.print_exc()
        print(f"MONITORED STRESS INCOMPLETE: {directory}", flush=True)
        return 1
    print(f"Coverage summary: {directory / 'phase_coverage.csv'}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

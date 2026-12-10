#!/usr/bin/env python3
"""Compare priority and FIFO using the same queued jobs on fresh server images."""

import argparse
import csv
import json
import re
import socket
import statistics
import subprocess
import tempfile
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "build" / "bin"
WORKERS = 4
TIMEOUT = 30


def command(*args):
    result = subprocess.run(args, capture_output=True, text=True, timeout=5)
    if result.returncode:
        raise RuntimeError(f"{args[0]} failed: {result.stderr.strip() or result.stdout.strip()}")
    return result.stdout


def await_value(read, description):
    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        value = read()
        if value is not None:
            return value
        time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for {description}")


def trial(directory, policy, number, normal, high, delay_ms):
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]

    def client(*args):
        return command(BIN / "client", "-H", "127.0.0.1", "-P", str(port),
                       "-u", "admin", "-w", "admin123", *args)

    prefix = directory / f"{policy}-{number}"
    with prefix.with_suffix(".log").open("w+") as log:
        server = subprocess.Popen([
            BIN / "server", "--image", prefix.with_suffix(".img"),
            "--tcp", str(port), "--http", "0", "--bind", "127.0.0.1",
            "--workers", str(WORKERS), "--tile", "64", "--delay", str(delay_ms),
            "--policy", policy, "--size", "32",
        ], stdout=log, stderr=subprocess.STDOUT)
        try:
            def ready():
                if server.poll() is not None:
                    raise RuntimeError("Server exited during startup")
                try:
                    state = json.loads(client("state"))
                except (RuntimeError, ValueError):
                    return None
                workers = state["workers"]
                if state["policy"] == policy and len(workers) == WORKERS and all(
                    worker["state"] == "idle" for worker in workers
                ):
                    return True
                return None

            def submit(image, priority):
                output = client("submit", str(image), "gray", priority)
                match = re.search(r"作业号\s+(\d+)", output)
                if not match:
                    raise RuntimeError(f"No job ID in submit response: {output}")
                return match[1]

            def finished(job_id):
                job = json.loads(client("job", job_id))["job"]
                if job["state"] == "failed":
                    raise RuntimeError(f"Job {job_id} failed: {job['fail_reason']}")
                return job if job["state"] == "completed" else None

            await_value(ready, "four idle workers")
            client("admin", "pause")
            normal_id = submit(normal, "normal")
            high_id = submit(high, "high")
            client("admin", "resume")
            normal_job = await_value(lambda: finished(normal_id), "normal-priority job")
            high_job = await_value(lambda: finished(high_id), "high-priority job")
            events = json.loads(client("events"))["events"]
            first = next((ev for ev in events if ev["type"] == "TILE_DISPATCH"), None)
            expected = high_id if policy == "priority" else normal_id
            if first is None or first["job_id"] != int(expected):
                raise RuntimeError(f"Unexpected first-dispatch order under {policy}")
            return {
                "trial": number, "policy": policy, "workers": WORKERS,
                "delay_ms": delay_ms, "normal_tiles": normal_job["total"],
                "high_tiles": high_job["total"],
                "high_wait_ms": high_job["first_dispatch_ms"] - high_job["submit_ms"],
                "normal_turnaround_ms": normal_job["done_ms"] - normal_job["submit_ms"],
            }
        except (RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            log.seek(0)
            raise RuntimeError(f"{policy} trial {number}: {error}\n{log.read()[-4000:]}") from error
        finally:
            if server.poll() is None:
                server.terminate()
                try:
                    server.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    server.kill()
                    server.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--delay-ms", type=int, default=0)
    parser.add_argument("--output", type=Path, default=ROOT / "build" / "schedule-benchmark.csv")
    args = parser.parse_args()
    if args.trials < 1:
        parser.error("--trials must be positive")
    if args.delay_ms < 0:
        parser.error("--delay-ms must be nonnegative")

    rows = []
    with tempfile.TemporaryDirectory(prefix="oslab-schedule-") as tmp:
        directory = Path(tmp)
        normal, high = directory / "normal.ppm", directory / "high.ppm"
        command(BIN / "imgtool", "gen", normal, "512", "512", "7")
        command(BIN / "imgtool", "gen", high, "128", "128", "11")
        for number in range(1, args.trials + 1):
            policies = ("priority", "fifo") if number % 2 else ("fifo", "priority")
            for policy in policies:
                rows.append(trial(directory, policy, number, normal, high, args.delay_ms))

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)

    print(f"{args.trials} trials per policy, {WORKERS} workers, {args.delay_ms} ms delay per tile")
    print(f"{'Policy':<10} {'High wait (ms)':>15} {'Normal turnaround (ms)':>23}")
    for policy in ("priority", "fifo"):
        group = [row for row in rows if row["policy"] == policy]
        wait = statistics.median(row["high_wait_ms"] for row in group)
        turnaround = statistics.median(row["normal_turnaround_ms"] for row in group)
        print(f"{policy:<10} {wait:15.1f} {turnaround:23.1f}")
    print(f"Per-trial data: {args.output}")


if __name__ == "__main__":
    main()

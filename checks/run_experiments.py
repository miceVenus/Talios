"""Measure Talios VM, scheduler and TLB behavior on fresh Bochs boots."""
import argparse
import csv
from datetime import datetime, timezone
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import tempfile
import time

from run_vm import ROOT, PAGE, boot

IMAGES = {"A": "exp_memory.bin", "B": "exp_sched.bin", "C": "exp_tlb.bin"}
CPUS = {"A": (1,), "B": (1, 2, 4, 8), "C": (2, 4, 8)}


def read_rows(console, experiment):
    prefix = f"EXP_{experiment} "
    rows = []
    for line in console.splitlines():
        if not line.startswith(prefix) or line == prefix + "PASS":
            continue
        row = {}
        for field in line[len(prefix):].split():
            key, value = field.split("=", 1)
            row[key] = int(value, 0) if re.fullmatch(r"-?(?:[0-9]+|0[xX][0-9a-fA-F]+)", value) else value
        rows.append(row)
    if not rows:
        raise ValueError(f"Experiment {experiment} returned no samples")
    return rows


def write_csv(path, rows):
    keys = dict.fromkeys(key for row in rows for key in row)
    with path.open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=keys, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def memory_rows(rows):
    observed = set()
    for row in rows:
        touched, modified = row["touched"], row["modified"]
        if (row["virtual_bytes"] != 16 << 30 or row["before"] != 0 or
                row["resident"] != touched or row["child_resident"] != touched or
                row["child_shared"] != touched - modified or row["cow_pages"] != modified):
            raise ValueError(f"Inconsistent page observation {row}")
        observed.add((touched, modified))
        row.update(resident_bytes=row["resident"] * PAGE, cow_bytes=row["cow_pages"] * PAGE)
    expected = {(n, m) for n in (100, 1000, 10000) for m in (0, n // 10, n // 2, n)}
    if observed != expected or len(rows) != len(expected):
        raise ValueError("Incomplete 16 GiB memory measurements")
    return {"memory": rows}


def scheduler_rows(rows, cpus):
    summaries = [r.copy() for r in rows if r.get("kind") == "summary"]
    if len(summaries) != 1:
        raise ValueError("Expected one scheduler summary")
    summary, = summaries
    tasks = [r.copy() for r in rows if r.get("kind") == "task"]
    cores = [r.copy() for r in rows if r.get("kind") == "cpu"]
    rounds = [r["rounds"] for r in tasks]
    mask = 0
    for r in tasks:
        mask |= r["mask"]
    if (summary["cpus"] != cpus or summary["workers"] != 16 or
            sorted(r["index"] for r in tasks) != list(range(summary["workers"])) or
            sorted(r["index"] for r in cores) != list(range(cpus)) or
            len({r["priority"] for r in tasks}) != 1 or len({r["pid"] for r in tasks}) != len(tasks) or
            any(r["mask"] <= 0 for r in tasks) or mask != (1 << cpus) - 1 or mask != summary["used_mask"] or
            not rounds or min(rounds) <= 0 or sum(rounds) != summary["total_rounds"] or
            min(rounds) != summary["min_rounds"] or max(rounds) != summary["max_rounds"] or
            summary["steps_per_round"] != 1024 or summary["period_fs"] <= 0 or
            summary["window_ticks"] != 4 * 10**15 // summary["period_fs"]):
        raise ValueError(f"Inconsistent scheduler sample {summary}")
    window = summary["window_ticks"]
    for core in cores:
        if not 0 < core["busy_ticks"] <= window:
            raise ValueError(f"Busy time outside measurement window {core}")
        core["busy_pct"] = 100 * core["busy_ticks"] / window
    summary.update(fairness=min(rounds) / max(rounds),
                   rounds_per_second=sum(rounds) * 1e15 / (window * summary["period_fs"]),
                   mean_busy_pct=statistics.mean(r["busy_pct"] for r in cores))
    return {"scheduler": summaries, "scheduler_tasks": tasks, "scheduler_cpus": cores}


def tlb_rows(rows, cpus):
    summary = []
    for op in ("protect", "unmap"):
        samples = [r for r in rows if r.get("op") == op]
        if sorted(r["iteration"] for r in samples) != list(range(1, 33)):
            raise ValueError(f"Expected 32 distinct {op} measurements")
        for r in samples:
            peers = cpus - 1
            if (r["ipis"] != peers or r["acks"] != peers or r["invlpg"] != peers or
                    r["mask"] >= (1 << cpus) or bin(r["mask"]).count("1") != peers or
                    r["faults"] != 1 or bin(r["fault_mask"]).count("1") != 1 or
                    (r["fault_mask"] & r["mask"]) != r["fault_mask"] or
                    r["checks"] != (1 if op == "protect" else peers) or
                    not 0 < r["shoot_ticks"] <= r["op_ticks"] or r["period_fs"] <= 0):
                raise ValueError(f"Incomplete shootdown {r}")
            r["op_us"] = r["op_ticks"] * r["period_fs"] / 1e9
            r["shoot_us"] = r["shoot_ticks"] * r["period_fs"] / 1e9
        result = dict(op=op, operations=len(samples), ipis=sum(r["ipis"] for r in samples),
                      acks=sum(r["acks"] for r in samples), invlpg=sum(r["invlpg"] for r in samples))
        for key in ("op_us", "shoot_us"):
            values = sorted(r[key] for r in samples)
            result[key + "_median"] = statistics.median(values)
            result[key + "_p95"] = values[math.ceil(0.95 * len(values)) - 1]
        summary.append(result)
    return {"tlb_operations": rows, "tlb": summary}


def measure(work, binaries, output, experiment, cpus, trial, bochs):
    name = f"{experiment}-{cpus}cpu-{trial}"
    started = time.monotonic()
    console = boot(work / name, binaries, IMAGES[experiment], f"EXP_{experiment} PASS\n".encode(),
                   cpus, bochs, ram_mib=256, cpu_fixture=True, timeout=600,
                   console_log=output / (name + ".log"))
    elapsed = time.monotonic() - started
    rows = read_rows(console, experiment)
    if experiment == "A":
        tables = memory_rows(rows)
    elif experiment == "B":
        tables = scheduler_rows(rows, cpus)
    else:
        tables = tlb_rows(rows, cpus)
    return {table: [dict(trial=trial, cpus=cpus) | row for row in data]
            for table, data in tables.items()}, elapsed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bochs", default="bochs")
    parser.add_argument("--only", nargs="+", choices=list(IMAGES), default=list(IMAGES))
    parser.add_argument("--repeats", type=int, default=3, help="independent boots for B and C")
    parser.add_argument("--output", type=Path, help="new directory for CSV and raw guest logs")
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be positive")
    bochs = shutil.which(args.bochs)
    if not bochs:
        parser.error(f"Bochs executable not found: {args.bochs}")
    bochs = os.path.abspath(bochs)
    now = datetime.now(timezone.utc)
    output = args.output or ROOT / "build" / ("experiments-" + now.strftime("%Y%m%dT%H%M%SZ"))
    output.mkdir(parents=True, exist_ok=False)
    print(f"Writing results to {output.resolve()}", flush=True)
    groups = {}
    timing = []
    with tempfile.TemporaryDirectory(prefix="talios-exp-") as temp:
        work = Path(temp)
        binaries = work / "bin"
        build = ["make", "-s", "-j4", f"OBJDIR={work / 'obj'}", f"BINDIR={binaries}",
                 "EXTRA_CFLAGS=-DTALIOS_DEBUG_E9 -DTALIOS_EXPERIMENT", "all",
                 *(str(binaries / IMAGES[e]) for e in args.only)]
        result = subprocess.run(build, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(result.stdout.decode(errors="replace"))
        hashed = ["kernel.bin", "boot.bin", "loader.bin", *(IMAGES[e] for e in args.only)]
        metadata = dict(started_utc=now.isoformat(), ram_mib=256, bochs=bochs,
                        config="bochsrc.floppy (nogui, port E9, clock sync=none)",
                        bochs_sha256=hashlib.sha256(Path(bochs).read_bytes()).hexdigest(),
                        images_sha256={n: hashlib.sha256((binaries / n).read_bytes()).hexdigest() for n in hashed})
        (output / "environment.json").write_text(json.dumps(metadata, indent=2) + "\n")
        for exp in dict.fromkeys(args.only):
            for trial in range(1, (1 if exp == "A" else args.repeats) + 1):
                for n in CPUS[exp]:
                    data, elapsed = measure(work, binaries, output, exp, n, trial, bochs)
                    for table, rows in data.items():
                        groups.setdefault(table, []).extend(rows)
                        write_csv(output / (table + ".csv"), groups[table])
                    timing.append(dict(experiment=exp, cpus=n, trial=trial, host_elapsed_s=elapsed))
                    write_csv(output / "boots.csv", timing)


if __name__ == "__main__":
    main()

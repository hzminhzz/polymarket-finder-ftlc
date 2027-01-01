#!/usr/bin/env python3
"""Deterministic FTLC 0.6.2 + Portable C++23 Parity & Performance Benchmark for GemClimb."""
import json
import os
import shutil
import sqlite3
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent
FTLC_PM = "/home/quant/.ftlc/bin/ftlc-pm"
FIXTURE_DB = "/tmp/tear_fixture.sqlite"
WALLET = "0x01ced860d8dca5d7987579d2a2635df8520d27a2"

def fail(reason: str):
    print(json.dumps({"cpu_ms": 999999.0, "gate1_pass": False, "error": reason}))
    sys.exit(0)

def prepare_db(dst: Path):
    shutil.copy(FIXTURE_DB, dst)
    con = sqlite3.connect(str(dst))
    con.execute("UPDATE wallet_cache_v11 SET ts = ?", (int(time.time()),))
    con.commit()
    con.close()

def run_daemon_bench(exe: Path, db_path: Path):
    proc = subprocess.Popen(
        [str(exe), "--daemon", "--db", str(db_path)],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, bufsize=1,
    )
    ready_line = proc.stdout.readline()
    if not ready_line:
        fail("daemon failed to emit ready")
    ready = json.loads(ready_line)
    if ready.get("type") != "ready":
        fail(f"unexpected ready: {ready}")

    def run_scan_cpu(cmd: str):
        proc.stdin.write(cmd + "\n")
        proc.stdin.flush()
        t_stage2 = None
        while True:
            line = proc.stdout.readline()
            if not line:
                fail(f"EOF during {cmd}")
            d = json.loads(line)
            if d.get("type") == "progress" and t_stage2 is None and d.get("pct", 0) >= 0.15:
                t_stage2 = time.perf_counter()
            if d.get("type") == "result":
                t_end = time.perf_counter()
                if t_stage2 is None:
                    fail(f"missing stage2 progress in {cmd}")
                return (t_end - t_stage2) * 1000.0, d

    def run_deep(cmd: str):
        t0 = time.perf_counter()
        proc.stdin.write(cmd + "\n")
        proc.stdin.flush()
        while True:
            line = proc.stdout.readline()
            if not line:
                fail("EOF during DEEP_ANALYZE")
            d = json.loads(line)
            if d.get("type") == "deep_result":
                return (time.perf_counter() - t0) * 1000.0, d

    # 1. Cold-RAM (warm SQLite) pass
    cold_180, r180 = run_scan_cpu("SCAN|WEATHER|MONTH|PNL|20|180|24|0")
    _, r_all = run_scan_cpu("SCAN|WEATHER|MONTH|PNL|10|0|24|0")
    _, r_deep = run_deep(f"DEEP_ANALYZE|{WALLET}|300|50|100")

    # 2. Verify strict invariants + exact DEEP_ANALYZE golden parity
    for tag, r in [("scan_180d", r180), ("scan_alltime", r_all)]:
        total_lb = int(r.get("total_lb", -1))
        funnel = int(r.get("drop_s1", 0)) + int(r.get("drop_t1", 0)) + int(r.get("drop_t2", 0)) + int(r.get("t3_audited", 0))
        if total_lb <= 0 or funnel != total_lb:
            fail(f"{tag} funnel violation: {r}")
        if int(r.get("pass4", 0)) + int(r.get("pass3", 0)) != len(r.get("candidates", [])):
            fail(f"{tag} pass count mismatch: {r}")
        if int(r.get("cache_hits", 0)) <= 0:
            fail(f"{tag} zero cache_hits: {r}")

    if (r_deep.get("events_total"), r_deep.get("buys"), r_deep.get("sells"), r_deep.get("redeems")) != (1500, 1038, 299, 160):
        fail(f"deep counts mismatch: {r_deep}")
    if r_deep.get("creme_tier") != "TRAP (GHOST LOSSES)" or r_deep.get("role") != "ORIGINATOR / LEADER":
        fail(f"deep labels mismatch: {r_deep.get('creme_tier')} / {r_deep.get('role')}")
    if abs(float(r_deep.get("copy_pnl", 0)) - 163642.0) > 2.0:
        fail(f"deep copy_pnl mismatch: {r_deep.get('copy_pnl')}")

    # 3. Warm-RAM passes (median of 3)
    w180, wall, wdeep = [], [], []
    for _ in range(3):
        m1, _ = run_scan_cpu("SCAN|WEATHER|MONTH|PNL|20|180|24|0")
        m2, _ = run_scan_cpu("SCAN|WEATHER|MONTH|PNL|10|0|24|0")
        m3, _ = run_deep(f"DEEP_ANALYZE|{WALLET}|300|50|100")
        w180.append(m1)
        wall.append(m2)
        wdeep.append(m3)

    proc.stdin.close()
    rc = proc.wait(timeout=5)
    if rc != 0:
        fail(f"non-zero exit code on EOF: {rc}")

    return {
        "cold_scan180_ms": round(cold_180, 2),
        "warm_scan180_ms": round(statistics.median(w180), 2),
        "warm_alltime_ms": round(statistics.median(wall), 2),
        "warm_deep_ms": round(statistics.median(wdeep), 2),
        "r180_sig": [r180.get("total_lb"), r180.get("drop_s1"), r180.get("drop_t1"), r180.get("drop_t2"), r180.get("t3_audited"), r180.get("pass4"), r180.get("pass3")],
    }

def main():
    with tempfile.TemporaryDirectory(prefix="gc_pm_") as td:
        td_path = Path(td)
        ftlc_exe = td_path / "pm_ftlc"
        db_path = td_path / "bench.sqlite"
        facts_path = td_path / "facts.json"

        # 1. Compile with FTLC 0.6.2 (ftlc-pm with all 8 plugins)
        t0 = time.perf_counter()
        c_ftlc = subprocess.run(
            [FTLC_PM, "-fdlopen", "-O3", f"-I{REPO}/src", f"-I{REPO}/include",
             f"--facts={facts_path}", "-o", str(ftlc_exe), str(REPO / "src/pm_wallet_ftlc.cpp")],
            capture_output=True, text=True, timeout=30,
        )
        ftlc_compile_ms = round((time.perf_counter() - t0) * 1000.0, 1)
        if c_ftlc.returncode != 0:
            fail(f"ftlc-pm compile failed: {c_ftlc.stderr[:400]}")

        # 2. Fast portable C++23 syntax + warning gate (guarantees Windows MSVC compatibility)
        c_gcc = subprocess.run(
            ["g++", "-std=c++23", "-fsyntax-only", "-DPM_PORTABLE_CXX=1", "-Wall", "-Wextra",
             "-Werror=return-type", f"-I{REPO}/src", f"-I{REPO}/include",
             str(REPO / "src/pm_wallet_ftlc.cpp")],
            capture_output=True, text=True, timeout=30,
        )
        if c_gcc.returncode != 0:
            fail(f"portable g++ syntax check failed: {c_gcc.stderr[:400]}")

        # 3. Benchmark FTLC binary
        prepare_db(db_path)
        m = run_daemon_bench(ftlc_exe, db_path)
        cpu_ms = round(m["cold_scan180_ms"] + m["warm_scan180_ms"] + m["warm_alltime_ms"] + m["warm_deep_ms"], 2)
        out = {
            "cpu_ms": cpu_ms,
            "gate1_pass": True,
            "ftlc_compile_ms": ftlc_compile_ms,
            **m,
        }
        print(json.dumps(out))

if __name__ == "__main__":
    main()

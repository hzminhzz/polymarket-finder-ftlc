import { test, host, choice, assert, expect, type Choice } from "@anomaly/tear/mbt";
import { spawn, type Subprocess } from "bun";
import { Database } from "bun:sqlite";
import { copyFileSync, existsSync, mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const HERE = fileURLToPath(new URL(".", import.meta.url));
const BIN_PATH = process.env.PM_BIN || resolve(HERE, "../../build/pm_wallet_ftlc");
const FIXTURE_DB = "/tmp/tear_fixture.sqlite";

type Act =
  | { op: "cache_stats" }
  | { op: "cache_clear" }
  | { op: "scan_180d" }
  | { op: "scan_alltime" }
  | { op: "scan_zero_top" }
  | { op: "scan_neg_bounds" }
  | { op: "malformed"; variant: number }
  | { op: "restart" };

interface State {
  expectedCached: number | null;
  wasCleared: boolean;
  lastWarmScanHttpCalls: number | null;
  lastWarmScanCacheHits: number | null;
  saw180d: boolean;
  sawAlltime: boolean;
  sawCleared: boolean;
  sawRestarted: boolean;
  sawMalformed: boolean;
}

const MALFORMED_PAYLOADS = [
  "GARBAGE|1|2|3",
  "SCAN|ONLY|TWO",
  "DEEP_ANALYZE|",
  '{"cmd":"not_a_real_command"}',
  "\r",
];

class DaemonDriver {
  private proc: Subprocess<"pipe", "pipe", "pipe"> | null = null;
  private reader: ReadableStreamDefaultReader<Uint8Array> | null = null;
  private decoder = new TextDecoder();
  private buf = "";
  private lineQueue: string[] = [];
  private closed = false;
  public alive = false;
  public lastCached = 0;
  public lastRam = 0;
  public lastExitCode: number | null = null;
  public dir: string;
  public dbPath: string;
  public bug: string | undefined;

  constructor(bug?: string) {
    this.bug = bug;
    this.dir = mkdtempSync(join(tmpdir(), "tear-pm-"));
    this.dbPath = join(this.dir, "cache.sqlite");
    if (existsSync(FIXTURE_DB)) {
      copyFileSync(FIXTURE_DB, this.dbPath);
      const db = new Database(this.dbPath);
      const nowSec = Math.floor(Date.now() / 1000);
      db.run("UPDATE wallet_cache_v11 SET ts = ?", [nowSec]);
      db.close();
    }
  }

  async start(): Promise<{ type: string; cached: number }> {
    this.buf = "";
    this.lineQueue = [];
    this.closed = false;
    this.proc = spawn([BIN_PATH, "--daemon", "--db", this.dbPath], {
      stdin: "pipe",
      stdout: "pipe",
      stderr: "pipe",
    });
    this.alive = true;
    this.reader = this.proc.stdout.getReader();
    const ready = await this.readJsonMatching((m) => m.type === "ready");
    this.lastCached = Number(ready.cached ?? 0);
    this.lastRam = 0;
    return ready as { type: string; cached: number };
  }

  private async nextLine(): Promise<string> {
    while (this.lineQueue.length === 0) {
      if (!this.reader || this.closed) {
        throw new Error("daemon stdout closed unexpectedly");
      }
      const { value, done } = await this.reader.read();
      if (done) {
        this.closed = true;
        this.alive = false;
        if (this.buf.trim().length > 0) {
          const tail = this.buf.trim();
          this.buf = "";
          return tail;
        }
        throw new Error("daemon EOF before expected reply");
      }
      this.buf += this.decoder.decode(value, { stream: true });
      let nl: number;
      while ((nl = this.buf.indexOf("\n")) >= 0) {
        const line = this.buf.slice(0, nl).trim();
        this.buf = this.buf.slice(nl + 1);
        if (line.length > 0) this.lineQueue.push(line);
      }
    }
    return this.lineQueue.shift()!;
  }

  private async readJsonMatching(
    pred: (obj: Record<string, unknown>) => boolean,
    progress?: Array<Record<string, unknown>>,
  ): Promise<Record<string, unknown>> {
    while (true) {
      const raw = await this.nextLine();
      let parsed: Record<string, unknown>;
      try {
        parsed = JSON.parse(raw);
      } catch {
        throw new Error(`invalid JSON from daemon: ${raw.slice(0, 120)}`);
      }
      if (parsed.type === "progress" && progress) {
        progress.push(parsed);
      }
      if (pred(parsed)) return parsed;
    }
  }

  private writeLine(line: string) {
    if (!this.proc || !this.proc.stdin) {
      throw new Error("daemon stdin unavailable");
    }
    this.proc.stdin.write(line + "\n");
    this.proc.stdin.flush();
  }

  async cacheStats() {
    this.writeLine('{"cmd":"cache_stats"}');
    const r = await this.readJsonMatching((m) => m.type === "cache_stats");
    this.lastCached = Number(r.cached);
    this.lastRam = Number(r.ram);
    return { type: r.type, cached: this.lastCached, ram: this.lastRam };
  }

  async cacheClear() {
    if (this.bug === "stale-clear") {
      // Planted bug: pretends clear succeeded without actually clearing daemon SQLite/RAM cache
      return { type: "cache_clear", ok: true, cached: 0 };
    }
    this.writeLine('{"cmd":"cache_clear"}');
    const r = await this.readJsonMatching((m) => m.type === "cache_clear");
    this.lastCached = Number(r.cached);
    this.lastRam = 0;
    return { type: r.type, ok: Boolean(r.ok), cached: this.lastCached };
  }

  async scan(cmd: string) {
    const progress: Array<Record<string, unknown>> = [];
    this.writeLine(cmd);
    const r = await this.readJsonMatching((m) => m.type === "result", progress);
    this.lastCached = Number(r.cached ?? this.lastCached);
    return {
      type: r.type,
      total_lb: Number(r.total_lb),
      drop_s1: Number(r.drop_s1),
      drop_t1: Number(r.drop_t1),
      drop_t2: Number(r.drop_t2),
      t3_audited: Number(r.t3_audited),
      pass4: Number(r.pass4),
      pass3: Number(r.pass3),
      candidates_len: Array.isArray(r.candidates) ? r.candidates.length : -1,
      rate_429: Number(r.rate_429),
      http_calls: Number(r.http_calls),
      cache_hits: Number(r.cache_hits),
      cached: Number(r.cached),
      progress_count: progress.length,
      progress_valid: progress.every((p) => {
        const pct = Number(p.pct);
        return Number.isFinite(pct) && pct >= 0 && pct <= 1.001;
      }),
    };
  }

  async malformed(variant: number) {
    const payload = MALFORMED_PAYLOADS[variant % MALFORMED_PAYLOADS.length];
    this.writeLine(payload);
    // Immediately probe with cache_stats to prove daemon is alive & framing intact
    return await this.cacheStats();
  }

  async stopClean(): Promise<number> {
    if (!this.proc) return 0;
    try {
      this.proc.stdin.end();
    } catch {
      // ignore if already closed
    }
    const exitCode = await Promise.race([
      this.proc.exited,
      new Promise<number>((_, reject) =>
        setTimeout(() => reject(new Error("daemon hung on EOF (zombie)")), 3000),
      ),
    ]);
    this.alive = false;
    this.lastExitCode = exitCode;
    this.proc = null;
    this.reader = null;
    return exitCode;
  }

  async restart() {
    const exitCode = await this.stopClean();
    const ready = await this.start();
    return { exitCode, cached: Number(ready.cached) };
  }

  async cleanup() {
    if (this.proc) {
      try {
        this.proc.stdin.end();
      } catch {}
      try {
        await Promise.race([
          this.proc.exited,
          new Promise((r) => setTimeout(r, 1000)),
        ]);
      } catch {}
      try {
        this.proc.kill();
      } catch {}
      this.proc = null;
    }
    try {
      rmSync(this.dir, { recursive: true, force: true });
    } catch {}
  }
}

const daemon = host<DaemonDriver, Act, Record<string, unknown>, { alive: boolean; cached: number; ram: number }>({
  async open(ctx) {
    const drv = new DaemonDriver(ctx.bug);
    await drv.start();
    return drv;
  },
  async act(drv, a) {
    switch (a.op) {
      case "cache_stats":
        return await drv.cacheStats();
      case "cache_clear":
        return await drv.cacheClear();
      case "scan_180d":
        return await drv.scan("SCAN|WEATHER|MONTH|PNL|20|180|24|0");
      case "scan_alltime":
        return await drv.scan("SCAN|WEATHER|MONTH|PNL|10|0|24|0");
      case "scan_zero_top":
        return await drv.scan("SCAN|WEATHER|MONTH|PNL|0|180|24|0");
      case "scan_neg_bounds":
        return await drv.scan("SCAN|WEATHER|MONTH|PNL|-5|-1|0|0");
      case "malformed":
        return await drv.malformed(a.variant);
      case "restart":
        return await drv.restart();
    }
  },
  observe(drv) {
    return { alive: drv.alive, cached: drv.lastCached, ram: drv.lastRam };
  },
  async close(drv) {
    await drv.cleanup();
  },
});

export default test<Act, State, { daemon: typeof daemon }>({
  id: "pm-wallet-daemon",
  bug: "stale-clear",
  maxSteps: 8,
  hosts: { daemon },
  state: () => ({
    expectedCached: null,
    wasCleared: false,
    lastWarmScanHttpCalls: null,
    lastWarmScanCacheHits: null,
    saw180d: false,
    sawAlltime: false,
    sawCleared: false,
    sawRestarted: false,
    sawMalformed: false,
  }),
  choices(w): Choice<Act>[] {
    const out: Choice<Act>[] = [
      choice<Act>({ op: "cache_stats" }, 2),
      choice<Act>({ op: "malformed", variant: w.step }, 2),
      choice<Act>({ op: "restart" }, 2),
      choice<Act>({ op: "cache_clear" }, 1),
      choice<Act>({ op: "scan_zero_top" }, 1),
      choice<Act>({ op: "scan_neg_bounds" }, 1),
    ];
    // Run full warm scans when cache is populated so trials remain fast & deterministic
    if (!w.state.wasCleared) {
      out.push(choice<Act>({ op: "scan_180d" }, 2));
      out.push(choice<Act>({ op: "scan_alltime" }, 2));
    }
    return out;
  },
  act(w, a) {
    w.hosts.daemon.send(a);
  },
  reply(w, sent, reply) {
    const op = sent.action.op;
    const r = reply as Record<string, unknown>;

    if (op === "cache_stats") {
      expect(r.type, "stats-type").toEqual("cache_stats");
      assert(Number(r.cached) >= 0, "stats-cached-nonneg");
      assert(Number(r.ram) >= 0, "stats-ram-nonneg");
      if (w.state.expectedCached !== null) {
        expect(Number(r.cached), "stats-matches-model").toEqual(w.state.expectedCached);
      } else {
        w.state.expectedCached = Number(r.cached);
      }
      if (w.state.wasCleared) {
        expect(Number(r.cached), "clear-persisted-db").toEqual(0);
        expect(Number(r.ram), "clear-persisted-ram").toEqual(0);
      }
    } else if (op === "cache_clear") {
      expect(r.type, "clear-type").toEqual("cache_clear");
      expect(r.ok, "clear-ok").toEqual(true);
      expect(Number(r.cached), "clear-zero").toEqual(0);
      w.state.expectedCached = 0;
      w.state.wasCleared = true;
      w.state.sawCleared = true;
    } else if (op === "malformed") {
      expect(r.type, "malformed-survived-stats").toEqual("cache_stats");
      if (w.state.expectedCached !== null) {
        expect(Number(r.cached), "malformed-preserves-cache").toEqual(w.state.expectedCached);
      }
      w.state.sawMalformed = true;
    } else if (op === "restart") {
      expect(Number(r.exitCode), "clean-eof-exit").toEqual(0);
      if (w.state.expectedCached !== null) {
        expect(Number(r.cached), "wal-persistence").toEqual(w.state.expectedCached);
      } else {
        w.state.expectedCached = Number(r.cached);
      }
      w.state.sawRestarted = true;
    } else if (
      op === "scan_180d" ||
      op === "scan_alltime" ||
      op === "scan_zero_top" ||
      op === "scan_neg_bounds"
    ) {
      expect(r.type, "scan-type").toEqual("result");
      expect(r.progress_valid, "progress-bounds").toEqual(true);
      const totalLb = Number(r.total_lb);
      const funnelSum =
        Number(r.drop_s1) + Number(r.drop_t1) + Number(r.drop_t2) + Number(r.t3_audited);
      expect(funnelSum, "scan-funnel-conservation").toEqual(totalLb);
      expect(Number(r.pass4) + Number(r.pass3), "scan-pass-count").toEqual(
        Number(r.candidates_len),
      );
      assert(Number(r.http_calls) >= 0, "scan-http-nonneg");
      assert(Number(r.cache_hits) >= 0, "scan-hits-nonneg");
      assert(Number(r.rate_429) >= 0, "scan-429-nonneg");

      if (op === "scan_180d") {
        assert(Number(r.cache_hits) > 0, "warm-180d-cache-hits");
        assert(Number(r.http_calls) <= 5, "warm-180d-low-http");
        if (w.state.lastWarmScanHttpCalls !== null) {
          // Verify per-scan counter reset (v12.3 fix): http_calls never grows monotonically
          assert(Number(r.http_calls) <= 5, "scan-counters-reset");
        }
        w.state.lastWarmScanHttpCalls = Number(r.http_calls);
        w.state.lastWarmScanCacheHits = Number(r.cache_hits);
        w.state.saw180d = true;
      } else if (op === "scan_alltime") {
        assert(Number(r.cache_hits) > 0, "warm-alltime-cache-hits");
        w.state.sawAlltime = true;
      }
      w.state.expectedCached = Number(r.cached);
      if (Number(r.cached) > 0) w.state.wasCleared = false;
    }
  },
  check(w) {
    expect(w.snapshots.daemon.alive, "daemon-alive").toEqual(true);
    if (w.state.saw180d) w.collect("warm-scan-180d");
    if (w.state.sawAlltime) w.collect("warm-scan-alltime");
    if (w.state.sawCleared) w.collect("cache-cleared");
    if (w.state.sawRestarted) w.collect("restarted-clean");
    if (w.state.sawMalformed) w.collect("malformed-survived");
  },
  cover: {
    "warm-scan-180d": 10,
    "warm-scan-alltime": 10,
    "cache-cleared": 10,
    "restarted-clean": 10,
    "malformed-survived": 10,
  },
});

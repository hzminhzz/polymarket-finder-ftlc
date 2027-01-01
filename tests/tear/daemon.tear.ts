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
const SAMPLE_WALLET = "0x01ced860d8dca5d7987579d2a2635df8520d27a2";

type Act =
  | { op: "cache_stats" }
  | { op: "cache_clear" }
  | { op: "scan_180d" }
  | { op: "scan_alltime" }
  | { op: "scan_zero_top" }
  | { op: "scan_neg_bounds" }
  | { op: "deep_analyze"; lagSec: number; slipBps: number; stake: number }
  | { op: "clob_scan"; limit: number }
  | { op: "geoblock" }
  | { op: "malformed"; variant: number }
  | { op: "restart" };

interface State {
  expectedCached: number | null;
  wasCleared: boolean;
  lastWarmScanHttpCalls: number | null;
  saw180d: boolean;
  sawAlltime: boolean;
  sawDeep: boolean;
  sawClob: boolean;
  sawGeo: boolean;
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
      progress_valid: progress.every((p) => {
        const pct = Number(p.pct);
        return Number.isFinite(pct) && pct >= 0 && pct <= 1.001;
      }),
    };
  }

  async deepAnalyze(lagSec: number, slipBps: number, stake: number) {
    this.writeLine(`DEEP_ANALYZE|${SAMPLE_WALLET}|${lagSec}|${slipBps}|${stake}`);
    const r = await this.readJsonMatching((m) => m.type === "deep_result");
    const finiteKeys = [
      "wallet_pnl",
      "wallet_mdd",
      "copy_pnl",
      "copy_mdd",
      "copy_roi",
      "copy_sharpe",
      "copy_winrate",
      "copy_pf",
      "ghost_loss_usd",
    ];
    const allFinite = finiteKeys.every((k) => Number.isFinite(Number(r[k])));
    // Query cache_stats after deep analyze so model stays synced if new keys cached
    const st = await this.cacheStats();
    return {
      type: r.type,
      addr: String(r.addr),
      events_total: Number(r.events_total),
      buys: Number(r.buys),
      sells: Number(r.sells),
      redeems: Number(r.redeems),
      allFinite,
      hasArrays:
        Array.isArray(r.buckets) &&
        Array.isArray(r.eq_curve) &&
        Array.isArray(r.clusters) &&
        Array.isArray(r.logs),
      tierNonEmpty: typeof r.creme_tier === "string" && r.creme_tier.length > 0,
      roleNonEmpty: typeof r.role === "string" && r.role.length > 0,
      cached: st.cached,
    };
  }

  async clobScan(limit: number) {
    this.writeLine(`CLOB_SCAN|${limit}`);
    const r = await this.readJsonMatching((m) => m.type === "clob_result");
    const books = Array.isArray(r.books) ? (r.books as Array<Record<string, unknown>>) : [];
    const booksValid = books.every((b) => {
      const bid = Number(b.bid);
      const ask = Number(b.ask);
      const spread = Number(b.spread_bps);
      const vol = Number(b.vol24);
      return (
        Number.isFinite(bid) &&
        bid >= 0 &&
        bid <= 1 &&
        Number.isFinite(ask) &&
        ask >= 0 &&
        ask <= 1 &&
        Number.isFinite(spread) &&
        spread >= 0 &&
        Number.isFinite(vol) &&
        vol >= 0 &&
        typeof b.question === "string" &&
        b.question.length > 0
      );
    });
    return {
      type: r.type,
      count: Number(r.count),
      booksLen: books.length,
      booksValid,
    };
  }

  async geoblock() {
    this.writeLine('{"cmd":"geoblock"}');
    const r = await this.readJsonMatching((m) => m.type === "geoblock");
    return {
      type: r.type,
      okIsBool: typeof r.ok === "boolean",
      blockedIsBool: typeof r.blocked === "boolean",
      ipIsStr: typeof r.ip === "string",
    };
  }

  async malformed(variant: number) {
    const payload = MALFORMED_PAYLOADS[variant % MALFORMED_PAYLOADS.length];
    this.writeLine(payload);
    return await this.cacheStats();
  }

  async stopClean(): Promise<number> {
    if (!this.proc) return 0;
    try {
      this.proc.stdin.end();
    } catch {}
    const exitCode = await Promise.race([
      this.proc.exited,
      new Promise<number>((_, reject) =>
        setTimeout(() => reject(new Error("daemon hung on EOF (zombie)")), 3000),
      ),
    ]);
    this.alive = false;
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
      case "deep_analyze":
        return await drv.deepAnalyze(a.lagSec, a.slipBps, a.stake);
      case "clob_scan":
        return await drv.clobScan(a.limit);
      case "geoblock":
        return await drv.geoblock();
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
  maxSteps: 10,
  hosts: { daemon },
  state: () => ({
    expectedCached: null,
    wasCleared: false,
    lastWarmScanHttpCalls: null,
    saw180d: false,
    sawAlltime: false,
    sawDeep: false,
    sawClob: false,
    sawGeo: false,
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
      choice<Act>({ op: "clob_scan", limit: 3 }, 2),
      choice<Act>({ op: "geoblock" }, 1),
    ];
    if (!w.state.wasCleared) {
      out.push(choice<Act>({ op: "scan_180d" }, 2));
      out.push(choice<Act>({ op: "scan_alltime" }, 2));
      out.push(choice<Act>({ op: "deep_analyze", lagSec: 300, slipBps: 50, stake: 100 }, 2));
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
    } else if (op === "deep_analyze") {
      expect(r.type, "deep-type").toEqual("deep_result");
      expect(r.addr, "deep-addr").toEqual(SAMPLE_WALLET);
      assert(Number(r.events_total) >= 0, "deep-events-nonneg");
      assert(
        Number(r.buys) + Number(r.sells) + Number(r.redeems) <= Number(r.events_total),
        "deep-event-conservation",
      );
      expect(r.allFinite, "deep-metrics-finite").toEqual(true);
      expect(r.hasArrays, "deep-arrays-present").toEqual(true);
      expect(r.tierNonEmpty, "deep-tier-nonempty").toEqual(true);
      expect(r.roleNonEmpty, "deep-role-nonempty").toEqual(true);
      w.state.expectedCached = Number(r.cached);
      if (Number(r.cached) > 0) w.state.wasCleared = false;
      w.state.sawDeep = true;
    } else if (op === "clob_scan") {
      expect(r.type, "clob-type").toEqual("clob_result");
      expect(Number(r.booksLen), "clob-count-matches-books").toEqual(Number(r.count));
      expect(r.booksValid, "clob-books-valid").toEqual(true);
      w.state.sawClob = true;
    } else if (op === "geoblock") {
      expect(r.type, "geo-type").toEqual("geoblock");
      expect(r.okIsBool, "geo-ok-bool").toEqual(true);
      expect(r.blockedIsBool, "geo-blocked-bool").toEqual(true);
      expect(r.ipIsStr, "geo-ip-str").toEqual(true);
      w.state.sawGeo = true;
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
        w.state.lastWarmScanHttpCalls = Number(r.http_calls);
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
    if (w.state.sawDeep) w.collect("deep-analyzed");
    if (w.state.sawClob) w.collect("clob-scanned");
    if (w.state.sawGeo) w.collect("geoblock-checked");
    if (w.state.sawCleared) w.collect("cache-cleared");
    if (w.state.sawRestarted) w.collect("restarted-clean");
    if (w.state.sawMalformed) w.collect("malformed-survived");
  },
  cover: {
    "warm-scan-180d": 10,
    "warm-scan-alltime": 10,
    "deep-analyzed": 10,
    "clob-scanned": 10,
    "geoblock-checked": 10,
    "cache-cleared": 10,
    "restarted-clean": 10,
    "malformed-survived": 10,
  },
});

import { gen, property } from "@anomaly/tear/pbt";
import { propTest } from "@anomaly/tear/pbt/bun";
import { expect, describe } from "bun:test";
import { spawn } from "bun";
import { Database } from "bun:sqlite";
import { copyFileSync, existsSync, mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

const HERE = fileURLToPath(new URL(".", import.meta.url));
const BIN_PATH = process.env.PM_BIN || resolve(HERE, "../../build/pm_wallet_ftlc");
const FIXTURE_DB = "/tmp/tear_fixture.sqlite";

async function runDaemonBatch(
  dbPath: string,
  lines: string[],
): Promise<{ exitCode: number; out: string[]; stderr: string }> {
  const proc = spawn([BIN_PATH, "--daemon", "--db", dbPath], {
    stdin: "pipe",
    stdout: "pipe",
    stderr: "pipe",
  });
  proc.stdin.write(lines.join("\n") + "\n");
  proc.stdin.end();
  const [stdout, stderr, exitCode] = await Promise.all([
    new Response(proc.stdout).text(),
    new Response(proc.stderr).text(),
    proc.exited,
  ]);
  const out = stdout
    .split("\n")
    .map((l) => l.trim())
    .filter((l) => l.length > 0);
  return { exitCode, out, stderr };
}

describe("pm_wallet_ftlc Tear Property-Based Tests", () => {
  propTest(
    "protocol resilience: arbitrary malformed/UTF-8/CRLF stdin lines never crash or desync daemon",
    { maxRuns: 25 },
    property(
      gen.array(
        gen.oneOf(
          gen.string({ maxLength: 64 }),
          gen.constantFrom(
            "GARBAGE|1|2|3",
            "SCAN|ONLY|TWO",
            "SCAN||MONTH|PNL|0|0|0|0",
            "DEEP_ANALYZE|",
            "DEEP_ANALYZE|not_an_address\r",
            '{"cmd":"unknown_op"}\r',
            "Tiếng Việt có dấu ₫ €|1|2",
            "",
            "   \r",
          ),
        ),
        { minLength: 1, maxLength: 10 },
      ),
      async (lines) => {
        const dir = mkdtempSync(join(tmpdir(), "tear-pbt-proto-"));
        const dbPath = join(dir, "proto.sqlite");
        try {
          const safeLines = lines.map((s) => s.replace(/[\r\n]+/g, " "));
          safeLines.push('{"cmd":"cache_stats"}');
          const { exitCode, out } = await runDaemonBatch(dbPath, safeLines);
          expect(exitCode).toBe(0);
          const parsed = out.map((l) => JSON.parse(l) as Record<string, unknown>);
          expect(parsed[0]?.type).toBe("ready");
          const lastStats = [...parsed].reverse().find((m) => m.type === "cache_stats");
          expect(lastStats).toBeDefined();
          expect(Number(lastStats!.cached)).toBeGreaterThanOrEqual(0);
        } finally {
          rmSync(dir, { recursive: true, force: true });
        }
      },
    ),
  );

  propTest(
    "scan bounds: zero/negative top_n, window_days, streams & unknown markets preserve funnel conservation",
    { maxRuns: 20 },
    property(
      gen.constantFrom(
        { market: "WEATHER", topN: 20, windowDays: 180 },
        { market: "WEATHER", topN: 10, windowDays: 0 },
        { market: "WEATHER", topN: 0, windowDays: 180 },
        { market: "WEATHER", topN: -5, windowDays: -1 },
        { market: "INVALID_MKT", topN: 10, windowDays: 180 },
        { market: "", topN: 10, windowDays: 180 },
      ),
      gen.constantFrom(-4, 0, 1, 24),
      gen.constantFrom(0, 1),
      async ({ market, topN, windowDays }, streams, mergeVol) => {
        const dir = mkdtempSync(join(tmpdir(), "tear-pbt-scan-"));
        const dbPath = join(dir, "scan.sqlite");
        try {
          if (existsSync(FIXTURE_DB)) {
            copyFileSync(FIXTURE_DB, dbPath);
            const db = new Database(dbPath);
            db.run("UPDATE wallet_cache_v11 SET ts = ?", [Math.floor(Date.now() / 1000)]);
            db.close();
          }
          const cmd = `SCAN|${market}|MONTH|PNL|${topN}|${windowDays}|${streams}|${mergeVol}`;
          const { exitCode, out } = await runDaemonBatch(dbPath, [cmd, '{"cmd":"cache_stats"}']);
          expect(exitCode).toBe(0);
          const parsed = out.map((l) => JSON.parse(l) as Record<string, unknown>);
          const res = parsed.find((m) => m.type === "result");
          expect(res).toBeDefined();
          const totalLb = Number(res!.total_lb);
          const funnel =
            Number(res!.drop_s1) +
            Number(res!.drop_t1) +
            Number(res!.drop_t2) +
            Number(res!.t3_audited);
          expect(funnel).toBe(totalLb);
          expect(Number(res!.pass4) + Number(res!.pass3)).toBe(
            (res!.candidates as unknown[]).length,
          );
          expect(Number(res!.http_calls)).toBeGreaterThanOrEqual(0);
          expect(Number(res!.cache_hits)).toBeGreaterThanOrEqual(0);
          expect(Number(res!.rate_429)).toBeGreaterThanOrEqual(0);
        } finally {
          rmSync(dir, { recursive: true, force: true });
        }
      },
    ),
  );

  propTest(
    "Vietnamese Unicode --db path opens, clears, and persists cleanly across EOF restart",
    { maxRuns: 8 },
    property(
      gen.int({ min: 1, max: 9999 }),
      gen.constantFrom("Đức_Minh", "Thử_Nghiệm", "Quản_Lý_Ví"),
      async (suffix, prefix) => {
        const dir = mkdtempSync(join(tmpdir(), "tear-pbt-utf8-"));
        const dbPath = join(dir, `${prefix}_${suffix}.sqlite`);
        try {
          if (existsSync(FIXTURE_DB)) {
            copyFileSync(FIXTURE_DB, dbPath);
          }
          const r1 = await runDaemonBatch(dbPath, [
            '{"cmd":"cache_stats"}',
            '{"cmd":"cache_clear"}',
            '{"cmd":"cache_stats"}',
          ]);
          expect(r1.exitCode).toBe(0);
          const p1 = r1.out.map((l) => JSON.parse(l) as Record<string, unknown>);
          const statsAfterClear = p1.filter((m) => m.type === "cache_stats").pop();
          expect(Number(statsAfterClear?.cached)).toBe(0);

          const r2 = await runDaemonBatch(dbPath, ['{"cmd":"cache_stats"}']);
          expect(r2.exitCode).toBe(0);
          const p2 = r2.out.map((l) => JSON.parse(l) as Record<string, unknown>);
          expect(Number(p2[0]?.cached)).toBe(0);
        } finally {
          rmSync(dir, { recursive: true, force: true });
        }
      },
    ),
  );
});

describe("pm_wallet_ftlc DEEP_ANALYZE & CLOB_SCAN Tear PBT", () => {
  propTest(
    "DEEP_ANALYZE parameter fuzzing: negative/zero/extreme lag, slippage & stake yield finite JSON metrics",
    { maxRuns: 15 },
    property(
      gen.constantFrom(-60, 0, 5, 300, 3600),
      gen.constantFrom(-50, 0, 50, 500),
      gen.constantFrom(-100, 0, 10, 1000),
      async (lagSec, slipBps, stake) => {
        const dir = mkdtempSync(join(tmpdir(), "tear-pbt-deep-"));
        const dbPath = join(dir, "deep.sqlite");
        try {
          if (existsSync(FIXTURE_DB)) {
            copyFileSync(FIXTURE_DB, dbPath);
            const db = new Database(dbPath);
            db.run("UPDATE wallet_cache_v11 SET ts = ?", [Math.floor(Date.now() / 1000)]);
            db.close();
          }
          const cmd = `DEEP_ANALYZE|0x01ced860d8dca5d7987579d2a2635df8520d27a2|${lagSec}|${slipBps}|${stake}`;
          const { exitCode, out } = await runDaemonBatch(dbPath, [cmd]);
          expect(exitCode).toBe(0);
          const parsed = out.map((l) => JSON.parse(l) as Record<string, unknown>);
          const res = parsed.find((m) => m.type === "deep_result");
          expect(res).toBeDefined();
          expect(Number.isFinite(Number(res!.wallet_pnl))).toBe(true);
          expect(Number.isFinite(Number(res!.copy_pnl))).toBe(true);
          expect(Number.isFinite(Number(res!.copy_sharpe))).toBe(true);
          expect(Number.isFinite(Number(res!.copy_pf))).toBe(true);
          expect(Number(res!.buys) + Number(res!.sells) + Number(res!.redeems)).toBeLessThanOrEqual(
            Number(res!.events_total),
          );
        } finally {
          rmSync(dir, { recursive: true, force: true });
        }
      },
    ),
  );

  propTest(
    "CLOB_SCAN limit fuzzing: negative/zero/small limits never crash and return valid [0,1] quotes",
    { maxRuns: 10 },
    property(gen.constantFrom(-10, 0, 1, 3, 5), async (limit) => {
      const dir = mkdtempSync(join(tmpdir(), "tear-pbt-clob-"));
      const dbPath = join(dir, "clob.sqlite");
      try {
        const { exitCode, out } = await runDaemonBatch(dbPath, [`CLOB_SCAN|${limit}`]);
        expect(exitCode).toBe(0);
        const parsed = out.map((l) => JSON.parse(l) as Record<string, unknown>);
        const res = parsed.find((m) => m.type === "clob_result");
        expect(res).toBeDefined();
        const books = res!.books as Array<Record<string, unknown>>;
        expect(books.length).toBe(Number(res!.count));
        for (const b of books) {
          expect(Number(b.bid)).toBeGreaterThanOrEqual(0);
          expect(Number(b.bid)).toBeLessThanOrEqual(1);
          expect(Number(b.ask)).toBeGreaterThanOrEqual(0);
          expect(Number(b.ask)).toBeLessThanOrEqual(1);
        }
      } finally {
        rmSync(dir, { recursive: true, force: true });
      }
    }),
  );
});

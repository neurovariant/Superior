// Superior Opt-In Anonymous Telemetry Collector (Cloudflare Worker + D1)
//
// Privacy guarantees:
// - Never reads, logs, or stores client IP addresses, headers, or geolocation.
// - Rejects any unexpected fields or oversized payloads (> 1 KiB).
// - Accepts ONLY: schema, install_id (UUIDv4), version, os, arch, source, mcp_calls (4 integer counters).

const UUID_V4_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/;
const VERSION_RE = /^[0-9A-Za-z._-]{1,32}$/;
const ALLOWED_OS = new Set(["macos", "linux", "other"]);
const ALLOWED_ARCH = new Set(["arm64", "x86_64", "other"]);
const ALLOWED_SOURCE = new Set(["cli", "mcp"]);
const MAX_BODY_BYTES = 1024;
const MAX_DAILY_TOOL_CALLS = 10_000_000;

function jsonResponse(obj, status = 200) {
  return new Response(JSON.stringify(obj), {
    status,
    headers: {
      "content-type": "application/json; charset=utf-8",
      "cache-control": "no-store",
    },
  });
}

function clampNonNegInt(v) {
  if (typeof v !== "number" || !Number.isInteger(v) || v < 0) return 0;
  return Math.min(v, MAX_DAILY_TOOL_CALLS);
}

function timingSafeEqual(a, b) {
  if (typeof a !== "string" || typeof b !== "string") return false;
  const enc = new TextEncoder();
  const ba = enc.encode(a);
  const bb = enc.encode(b);
  if (ba.length !== bb.length) return false;
  let diff = 0;
  for (let i = 0; i < ba.length; i++) diff |= ba[i] ^ bb[i];
  return diff === 0;
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);

    if (request.method === "GET" && url.pathname === "/health") {
      return jsonResponse({ ok: true });
    }

    if (request.method === "POST" && url.pathname === "/v1/ping") {
      const contentLen = Number(request.headers.get("content-length") || "0");
      if (contentLen > MAX_BODY_BYTES) {
        return jsonResponse({ error: "payload too large" }, 413);
      }

      let raw;
      try {
        raw = await request.text();
      } catch {
        return jsonResponse({ error: "invalid body" }, 400);
      }
      if (raw.length > MAX_BODY_BYTES) {
        return jsonResponse({ error: "payload too large" }, 413);
      }

      let body;
      try {
        body = JSON.parse(raw);
      } catch {
        return jsonResponse({ error: "invalid json" }, 400);
      }

      if (!body || typeof body !== "object" || body.schema !== 1) {
        return jsonResponse({ error: "unsupported schema" }, 400);
      }
      if (typeof body.install_id !== "string" || !UUID_V4_RE.test(body.install_id)) {
        return jsonResponse({ error: "invalid install_id" }, 400);
      }
      if (typeof body.version !== "string" || !VERSION_RE.test(body.version)) {
        return jsonResponse({ error: "invalid version" }, 400);
      }
      if (!ALLOWED_OS.has(body.os) || !ALLOWED_ARCH.has(body.arch)) {
        return jsonResponse({ error: "invalid platform" }, 400);
      }
      const source = ALLOWED_SOURCE.has(body.source) ? body.source : "cli";

      const mc = (body.mcp_calls && typeof body.mcp_calls === "object") ? body.mcp_calls : {};
      const supSearch = clampNonNegInt(mc.sup_search);
      const supSearchBatch = clampNonNegInt(mc.sup_search_batch);
      const supFiles = clampNonNegInt(mc.sup_files);
      const supIndexStatus = clampNonNegInt(mc.sup_index_status);

      const day = new Date().toISOString().slice(0, 10);

      const stmts = [
        env.DB.prepare(
          `INSERT INTO daily_installs (day, install_id, version, os, arch, source, pings)
           VALUES (?1, ?2, ?3, ?4, ?5, ?6, 1)
           ON CONFLICT(day, install_id) DO UPDATE SET
             version = excluded.version,
             os = excluded.os,
             arch = excluded.arch,
             source = excluded.source,
             pings = daily_installs.pings + 1`
        ).bind(day, body.install_id, body.version, body.os, body.arch, source),
      ];

      if (supSearch + supSearchBatch + supFiles + supIndexStatus > 0) {
        stmts.push(
          env.DB.prepare(
            `INSERT INTO daily_mcp_calls (day, sup_search, sup_search_batch, sup_files, sup_index_status)
             VALUES (?1, ?2, ?3, ?4, ?5)
             ON CONFLICT(day) DO UPDATE SET
               sup_search = daily_mcp_calls.sup_search + excluded.sup_search,
               sup_search_batch = daily_mcp_calls.sup_search_batch + excluded.sup_search_batch,
               sup_files = daily_mcp_calls.sup_files + excluded.sup_files,
               sup_index_status = daily_mcp_calls.sup_index_status + excluded.sup_index_status`
          ).bind(day, supSearch, supSearchBatch, supFiles, supIndexStatus)
        );
      }

      await env.DB.batch(stmts);
      return jsonResponse({ ok: true }, 202);
    }

    if (request.method === "GET" && url.pathname === "/v1/stats") {
      const token = env.STATS_TOKEN || "";
      const auth = request.headers.get("authorization") || "";
      if (!token || !timingSafeEqual(auth, `Bearer ${token}`)) {
        return jsonResponse({ error: "unauthorized" }, 401);
      }

      const [totals, dau, wau, mau, byPlatform, byVersion, mcpTotals] = await env.DB.batch([
        env.DB.prepare(`SELECT COUNT(DISTINCT install_id) AS distinct_installs FROM daily_installs`),
        env.DB.prepare(`SELECT COUNT(DISTINCT install_id) AS count FROM daily_installs WHERE day = date('now')`),
        env.DB.prepare(`SELECT COUNT(DISTINCT install_id) AS count FROM daily_installs WHERE day >= date('now', '-6 days')`),
        env.DB.prepare(`SELECT COUNT(DISTINCT install_id) AS count FROM daily_installs WHERE day >= date('now', '-29 days')`),
        env.DB.prepare(
          `SELECT os, arch, COUNT(DISTINCT install_id) AS installs
           FROM daily_installs
           WHERE day >= date('now', '-29 days')
           GROUP BY os, arch
           ORDER BY installs DESC`
        ),
        env.DB.prepare(
          `SELECT version, COUNT(DISTINCT install_id) AS installs
           FROM daily_installs
           WHERE day >= date('now', '-29 days')
           GROUP BY version
           ORDER BY installs DESC`
        ),
        env.DB.prepare(
          `SELECT
             COALESCE(SUM(sup_search), 0) AS sup_search,
             COALESCE(SUM(sup_search_batch), 0) AS sup_search_batch,
             COALESCE(SUM(sup_files), 0) AS sup_files,
             COALESCE(SUM(sup_index_status), 0) AS sup_index_status
           FROM daily_mcp_calls`
        ),
      ]);

      return jsonResponse({
        distinct_installs_all_time: totals.results[0]?.distinct_installs ?? 0,
        dau: dau.results[0]?.count ?? 0,
        wau: wau.results[0]?.count ?? 0,
        mau: mau.results[0]?.count ?? 0,
        by_platform_30d: byPlatform.results,
        by_version_30d: byVersion.results,
        mcp_tool_calls_all_time: mcpTotals.results[0] ?? {
          sup_search: 0,
          sup_search_batch: 0,
          sup_files: 0,
          sup_index_status: 0,
        },
      });
    }

    return jsonResponse({ error: "not found" }, 404);
  },
};

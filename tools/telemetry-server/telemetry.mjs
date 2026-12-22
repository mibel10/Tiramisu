// Tiramisu anonymous crash/launch telemetry receiver (ingest + view + export).
//
// VERSIONED COPY (2026-12-22, telemetry Slice 1): this is the deployed ingest
// server, previously unversioned. Source of truth copied from the running
// deployment at /opt/zynema/telemetry.mjs on poop (inside the zynema server
// process, imported by its server.mjs; data in /opt/zynema/telemetry-data),
// as rescued 2026-12-22 (file dated 2026-12-12, 12125 bytes). The stale
// 2026-12-02 copy in the workspace telemetry-build dir is NOT deployed.
//
// SECRETS: the deployed file carries its three route tokens as literals.
// They are deliberately NOT in this repo copy: tokens come from the
// environment (TELEMETRY_POST_TOKEN / TELEMETRY_VIEW_TOKEN /
// TELEMETRY_READ_CODEX_TOKEN). Deploy must either set those env vars on the
// zynema service to the existing values, or substitute the existing token
// lines into this file at deploy time. With any token unset this handler
// fails closed (returns false, matches nothing) rather than matching "/".
//
// FIELD CONTRACT: cleanRecord() below is the ingest allowlist. The guest
// serializer (src/host/telemetry.cpp serialize_record_raw) must only emit
// keys listed here; unknown keys are silently dropped. Keep the two in
// sync in the same change. Privacy rail: counts/timestamps/labels and the
// already-consented diagnostic fields only -- never input contents, save
// filenames/contents, window titles, screenshots, or audio content.
import { appendFile, mkdir, readFile, readdir } from "node:fs/promises";
import { join } from "node:path";

const POST_TOKEN = process.env.TELEMETRY_POST_TOKEN || "";
const VIEW_TOKEN = process.env.TELEMETRY_VIEW_TOKEN || "";
const READ_CODEX_TOKEN = process.env.TELEMETRY_READ_CODEX_TOKEN || ""; // read-only raw feed for Codex Cloud (added 2026-12-05)
const DATA_DIR = process.env.TELEMETRY_DATA_DIR || "/opt/zynema/telemetry-data";
const MAX_BODY = 32 * 1024;

// Allowlist (see FIELD CONTRACT above). String fields are capped at 160
// chars unless handled specially in cleanRecord (settings 512, fault_regs
// 512 -- matching the guest-side sanitize caps in telemetry.cpp).
const STR_FIELDS = ["kind", "anon_id", "app_version", "console", "game", "exe",
  "fault_code", "fault_module", "fault_offset", "phase", "outcome", "engine",
  "settings", "fault_addr", "fault_thread", "last_api", "guard_hit", "exit_caller",
  "launch_id",
  // 2026-12-22 instrumentation (guest 6d40ccc): "r|w|x:0xADDR[@mod+0xoff]".
  "fault_access",
  // RESERVED for funnel/label slices (not yet emitted by the guest):
  // label = BOOTED/RENDERING/PLAYABLE-SIGNALS/CRASHED/HUNG/EXITED-EARLY/
  // CLEAN-EXIT; funnel_stage = furthest stage label reached.
  "label", "funnel_stage"];
const NUM_FIELDS = ["v", "os_build", "code", "session_launches", "ts",
  "session_secs", "app_mem_mb", "peak_mem_mb", "presents", "thread_id",
  // Funnel keys (guest emits since Slice 3, 2026-12-22; counts/
  // timestamps/labels only, per the privacy rail): stage_*_ms = ms since
  // session begin when the stage was first reached (absent = measured,
  // not reached; counters always emitted once a session began).
  // presents_* split "presents" by guest backend plus generated frames
  // (Slice 4 guest emit; presents_d3d11 presence marks the schema where
  // presents = real total = sum of the breakdown, generated apart.
  // Older records: presents is D3D11/FNA-only including generated, and
  // no breakdown keys exist). presents_gdi stays reserved/unemitted:
  // GDI window-DC pixels have no path to screen (no compositor), so
  // absent = not measured. res_w/res_h = last present resolution.
  "stage_window_ms", "stage_input_ms", "stage_audio_ms", "stage_save_ms",
  "stage_sustained_ms", "input_count", "audio_started", "save_count",
  // RESERVED heartbeat keys (Slice 5 guest emit; reserved here BEFORE the
  // guest emits so they are never silently dropped): hung 0/1,
  // no_progress_secs / heartbeat_stale_secs 0..86400, always emitted once
  // the heartbeat schema ships (0 = measured, no hang).
  "hung", "no_progress_secs", "heartbeat_stale_secs",
  "presents_d3d11", "presents_d3d9", "presents_vk", "presents_gdi",
  "presents_d3d12", "presents_d3d8", "presents_ddraw", "presents_gl",
  "presents_generated", "res_w", "res_h"];

// transient per-IP rate limit (memory only, IPs are never written to disk)
const hits = new Map();
function rateLimited(ip) {
  const now = Date.now();
  const arr = (hits.get(ip) || []).filter((t) => now - t < 3600_000);
  arr.push(now);
  hits.set(ip, arr);
  if (hits.size > 5000) hits.clear();
  return arr.length > 60;
}

const MAX_FEEDBACK_BODY = 8192;
const FEEDBACK_UUID_RE = /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/i;
const FEEDBACK_CONSOLES = new Set(["one", "one_s", "one_x", "series_s", "series_x", "unknown"]);
const FEEDBACK_COMMON_KEYS = new Set(["v", "category", "id", "message", "app_version", "console"]);
const FEEDBACK_BUG_KEYS = new Set(["game", "launch_result", "launch_id"]);

function cleanFeedback(obj) {
  if (!obj || typeof obj !== "object" || Array.isArray(obj)) return null;
  if (obj.v !== 1) return null;
  if (obj.category !== "feature" && obj.category !== "bug") return null;
  if (typeof obj.id !== "string" || !FEEDBACK_UUID_RE.test(obj.id)) return null;
  if (typeof obj.message !== "string") return null;
  const message = obj.message.trim();
  if (!message || [...message].length > 600 || /[\u0000-\u0008\u000b-\u001f\u007f]/.test(message)) return null;
  if (typeof obj.app_version !== "string") return null;
  const app_version = obj.app_version.trim();
  if (!app_version || app_version.length > 48 || !/^[\x20-\x7e]{1,48}$/.test(app_version)) return null;
  if (typeof obj.console !== "string" || !FEEDBACK_CONSOLES.has(obj.console)) return null;
  for (const k of Object.keys(obj)) {
    if (FEEDBACK_COMMON_KEYS.has(k)) continue;
    if (obj.category !== "bug" || !FEEDBACK_BUG_KEYS.has(k)) return null;
  }
  const out = {
    v: 1,
    category: obj.category,
    id: obj.id.toLowerCase(),
    message,
    app_version,
    console: obj.console,
  };
  if (obj.category === "bug") {
    if (Object.hasOwn(obj, "game")) {
      if (typeof obj.game !== "string") return null;
      const game = obj.game.trim();
      if (!game || game.length > 160 || /[\u0000-\u001f\u007f]/.test(game)) return null;
      out.game = game;
    }
    if (Object.hasOwn(obj, "launch_result")) {
      if (typeof obj.launch_result !== "string") return null;
      const lr = obj.launch_result.trim();
      if (!lr || lr.length > 64 || /[\u0000-\u001f\u007f]/.test(lr)) return null;
      out.launch_result = lr;
    }
    if (Object.hasOwn(obj, "launch_id")) {
      if (typeof obj.launch_id !== "string" || !FEEDBACK_UUID_RE.test(obj.launch_id)) return null;
      out.launch_id = obj.launch_id.toLowerCase();
    }
  }
  out.recv_ts = new Date().toISOString();
  return out;
}

function cleanRecord(obj) {
  if (!obj || typeof obj !== "object" || Array.isArray(obj)) return null;
  if (obj.kind !== "crash" && obj.kind !== "launch") return null;
  const out = {};
  for (const k of STR_FIELDS) {
    if (typeof obj[k] === "string") out[k] = obj[k].slice(0, 160);
  }
  for (const k of NUM_FIELDS) {
    if (typeof obj[k] === "number" && Number.isFinite(obj[k])) out[k] = obj[k];
  }
  // Funnel/heartbeat validation (Slice 3): enum whitelist + caps.
  // Out-of-contract values are dropped (counters clamp to their
  // saturating cap, matching guest semantics); a dropped key reads as
  // not-measured downstream, never as a fabricated stage.
  const FUNNEL_STAGES = new Set(["process_start", "loader_done", "window",
    "first_present", "sustained", "input", "audio", "save", "clean_exit"]);
  if ("funnel_stage" in out && !FUNNEL_STAGES.has(out.funnel_stage)) {
    delete out.funnel_stage;
  }
  if (typeof out.label === "string") out.label = out.label.slice(0, 32);
  for (const k of ["stage_window_ms", "stage_sustained_ms", "stage_input_ms",
                   "stage_audio_ms", "stage_save_ms"]) {
    if (k in out && (!Number.isInteger(out[k]) || out[k] < 0 ||
                     out[k] > 86400000)) delete out[k];
  }
  for (const [k, cap] of [["input_count", 10000], ["save_count", 1000]]) {
    if (k in out) {
      if (!Number.isInteger(out[k]) || out[k] < 0) delete out[k];
      else if (out[k] > cap) out[k] = cap;
    }
  }
  for (const k of ["audio_started", "hung"]) {
    if (k in out && out[k] !== 0 && out[k] !== 1) delete out[k];
  }
  for (const k of ["no_progress_secs", "heartbeat_stale_secs"]) {
    if (k in out && (!Number.isInteger(out[k]) || out[k] < 0 ||
                     out[k] > 86400)) delete out[k];
  }
  // Render counters (Slice 4): non-negative integers only; resolution
  // bounded to a plausible swapchain size.
  for (const k of ["presents", "presents_d3d11", "presents_d3d12",
                   "presents_d3d9", "presents_d3d8", "presents_ddraw",
                   "presents_vk", "presents_gl", "presents_gdi",
                   "presents_generated"]) {
    if (k in out && (!Number.isInteger(out[k]) || out[k] < 0)) delete out[k];
  }
  for (const k of ["res_w", "res_h"]) {
    if (k in out && (!Number.isInteger(out[k]) || out[k] <= 0 ||
                     out[k] > 16384)) delete out[k];
  }
  // fault_regs (2026-12-22 instrumentation): guest caps at 512 chars, so it
  // cannot ride the generic 160-char STR_FIELDS cap without truncation.
  if (typeof obj.fault_regs === "string") out.fault_regs = obj.fault_regs.slice(0, 512);
  if (Array.isArray(obj.missing_apis)) {
    out.missing_apis = obj.missing_apis
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 64))
      .slice(0, 64);
  }
  if (Array.isArray(obj.missing_imports)) {
    out.missing_imports = obj.missing_imports
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 96))
      .slice(0, 48);
  }
  if (Array.isArray(obj.failed_loads)) {
    out.failed_loads = obj.failed_loads
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 96))
      .slice(0, 16);
  }
  if (Array.isArray(obj.gfx_errors)) {
    out.gfx_errors = obj.gfx_errors
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 96))
      .slice(0, 24);
  }
  if (Array.isArray(obj.loaded_modules)) {
    out.loaded_modules = obj.loaded_modules
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 64))
      .slice(0, 48);
  }
  if (Array.isArray(obj.progress)) {
    // Entry cap 72 (was 32): perf-instrumentation summary lines
    // (perf:ph/ft/fh/sh/io, guest-capped at 72) ride progress/last_events;
    // at 32 they were silently truncated mid-line.
    out.progress = obj.progress
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 72))
      .slice(0, 16);
  }
  if (Array.isArray(obj.last_events)) {
    out.last_events = obj.last_events
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 72))
      .slice(0, 10);
  }
  if (Array.isArray(obj.exc_seen)) {
    out.exc_seen = obj.exc_seen
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 24))
      .slice(0, 12);
  }
  if (Array.isArray(obj.backtrace)) {
    out.backtrace = obj.backtrace
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 96))
      .slice(0, 16);
  }
  if (Array.isArray(obj.exit_gpa)) {
    // Cap 32 (was 8): the guest resolution ring holds 32 entries since
    // 6d40ccc; at 8 the oldest 24 were silently dropped at ingest. Entry
    // prefixes (mod!sym, load:, delay:, import:, stub:, synth-load:,
    // exit:via=) are guest-side metadata; ingest keeps strings verbatim
    // under the 96-char slice, so new prefixes need no allowlist change.
    out.exit_gpa = obj.exit_gpa
      .filter((s) => typeof s === "string")
      .map((s) => s.slice(0, 96))
      .slice(0, 32);
  }
  if (typeof out.settings === "string") out.settings = out.settings.slice(0, 512);
  out.recv_ts = new Date().toISOString();
  return out;
}

async function readRecent(limit) {
  const files = (await readdir(DATA_DIR).catch(() => []))
    .filter((f) => f.startsWith("reports-") && f.endsWith(".jsonl"))
    .sort()
    .reverse();
  const lines = [];
  for (const f of files) {
    const text = await readFile(join(DATA_DIR, f), "utf8").catch(() => "");
    const ls = text.split("\n").filter(Boolean);
    for (let i = ls.length - 1; i >= 0 && lines.length < limit; i--) lines.push(ls[i]);
    if (lines.length >= limit) break;
  }
  return lines;
}

function esc(s) {
  return String(s ?? "").replace(/[&<>"']/g, (c) => ({
    "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;",
  }[c]));
}

async function renderView(res) {
  const lines = await readRecent(300);
  const recs = lines.map((l) => { try { return JSON.parse(l); } catch { return null; } }).filter(Boolean);
  const counts = {};
  for (const r of recs) {
    const key = (r.game || "?") + " | " + (r.kind === "crash"
      ? (r.fault_module || "?") + "+" + (r.fault_offset || "?") + " " + (r.fault_code || "")
      : (r.phase || "?") + " -> " + (r.outcome || "?"));
    counts[key] = (counts[key] || 0) + 1;
  }
  const top = Object.entries(counts).sort((a, b) => b[1] - a[1]).slice(0, 25);
  const rows = recs.map((r) => "<tr>" +
    `<td>${esc(r.recv_ts)}</td><td>${esc(r.kind)}</td><td>${esc(r.app_version)}</td>` +
    `<td>${esc(r.console)}</td><td>${esc(r.game)}</td><td>${esc(r.exe)}</td>` +
    `<td>${esc(r.kind === "crash" ? (r.fault_code + " " + (r.fault_module || "") + "+" + (r.fault_offset || "")) : ((r.phase || "") + " -> " + (r.outcome || "") + " " + (r.code ?? "")))}</td>` +
    `<td>${esc([].concat(
      (r.missing_apis || []).map((s) => "api: " + s),
      (r.missing_imports || []).map((s) => "import: " + s),
      (r.failed_loads || []).map((s) => "loadfail: " + s),
      (r.gfx_errors || []).map((s) => "gfx: " + s),
      (r.backtrace || []).map((s) => "bt: " + s),
      r.engine ? ["engine: " + r.engine] : [],
      r.session_secs != null ? ["ran: " + r.session_secs + "s"] : [],
      r.app_mem_mb != null ? ["mem: " + r.app_mem_mb + "MB"] : [],
      r.settings ? ["cfg: " + r.settings] : []).join(", "))}</td></tr>`).join("");
  const sum = top.map(([k, n]) => `<tr><td>${esc(k)}</td><td>${n}</td></tr>`).join("");
  res.writeHead(200, { "Content-Type": "text/html; charset=utf-8", "X-Robots-Tag": "noindex, nofollow", "Cache-Control": "no-store" });
  res.end(`<!doctype html><meta charset=utf-8><title>telemetry</title>` +
    `<style>body{background:#111;color:#ddd;font:13px monospace;margin:20px}table{border-collapse:collapse}td{border:1px solid #333;padding:3px 7px;vertical-align:top}h2{font-size:15px}</style>` +
    `<h2>Latest ${recs.length} reports</h2><table>${rows}</table>` +
    `<h2>Top repeats</h2><table>${sum}</table>`);
}

// Returns true when the request belonged to telemetry (handled either way).
export async function handleTelemetry(req, res, reqUrl) {
  if (!POST_TOKEN || !VIEW_TOKEN || !READ_CODEX_TOKEN) return false;
  try {
    const path = reqUrl.pathname;
    if (path === "/x/" + POST_TOKEN) {
      if (req.method !== "POST") { res.writeHead(405); res.end(); return true; }
      if (rateLimited(req.socket.remoteAddress || "")) { res.writeHead(429); res.end(); return true; }
      const chunks = [];
      let size = 0;
      for await (const c of req) {
        size += c.length;
        if (size > MAX_BODY) { res.writeHead(413); res.end(); return true; }
        chunks.push(c);
      }
      let obj = null;
      try { obj = JSON.parse(Buffer.concat(chunks).toString("utf8")); } catch { /* handled below */ }
      const rec = cleanRecord(obj);
      if (!rec) { res.writeHead(400); res.end(); return true; }
      await mkdir(DATA_DIR, { recursive: true });
      const day = rec.recv_ts.slice(0, 10);
      await appendFile(join(DATA_DIR, `reports-${day}.jsonl`), JSON.stringify(rec) + "\n");
      res.writeHead(204);
      res.end();
      return true;
    }
    if (path === "/x/" + POST_TOKEN + "/feedback") {
      if (req.method !== "POST") { res.writeHead(405); res.end(); return true; }
      if (rateLimited(req.socket.remoteAddress || "")) { res.writeHead(429); res.end(); return true; }
      const chunks = [];
      let size = 0;
      for await (const c of req) {
        size += c.length;
        if (size > MAX_FEEDBACK_BODY) { res.writeHead(413); res.end(); return true; }
        chunks.push(c);
      }
      let obj = null;
      try {
        const text = new TextDecoder("utf-8", { fatal: true }).decode(Buffer.concat(chunks, size));
        obj = JSON.parse(text);
      } catch { /* handled below */ }
      const rec = cleanFeedback(obj);
      if (!rec) { res.writeHead(400); res.end(); return true; }
      await mkdir(DATA_DIR, { recursive: true });
      const day = rec.recv_ts.slice(0, 10);
      await appendFile(join(DATA_DIR, `feedback-${day}.jsonl`), JSON.stringify(rec) + "\n");
      res.writeHead(201, { "Content-Type": "application/json; charset=utf-8", "Cache-Control": "no-store" });
      res.end(JSON.stringify({ accepted: true }));
      return true;
    }
    if (path === "/x/" + VIEW_TOKEN) {
      if (req.method !== "GET") { res.writeHead(405); res.end(); return true; }
      await renderView(res);
      return true;
    }
    if (path === "/x/" + VIEW_TOKEN + "/raw") {
      if (req.method !== "GET") { res.writeHead(405); res.end(); return true; }
      const lines = await readRecent(5000);
      res.writeHead(200, { "Content-Type": "application/x-ndjson", "Cache-Control": "no-store" });
      res.end(lines.reverse().join("\n") + "\n");
      return true;
    }
    if (path === "/x/" + READ_CODEX_TOKEN + "/raw") {
      if (req.method !== "GET") { res.writeHead(405); res.end(); return true; }
      const lines = await readRecent(5000);
      res.writeHead(200, { "Content-Type": "application/x-ndjson", "Cache-Control": "no-store" });
      res.end(lines.reverse().join("\n") + "\n");
      return true;
    }
    return false;
  } catch {
    try { res.writeHead(500); res.end(); } catch { /* socket already gone */ }
    return true;
  }
}

// Exported for the field-contract test (telemetry.test.mjs).
export { cleanRecord };

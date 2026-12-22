import assert from 'node:assert/strict';
import test from 'node:test';
import { cleanRecord } from './telemetry.mjs';

// Field-contract test: a maximal guest record (every key
// src/host/telemetry.cpp serialize_record_raw can emit, plus the reserved
// funnel/render keys) must survive ingest with no key silently dropped or
// truncated below the guest-side cap. Run: node --test telemetry.test.mjs

const maximal = {
  v: 3, kind: 'launch', launch_id: '11111111-2222-4333-8444-555555555555',
  anon_id: 'anon', app_version: '0.2.54.0', console: 'series_x',
  os_build: 26100, game: 'Example', exe: 'example.exe', engine: 'unity',
  session_secs: 120, app_mem_mb: 900, peak_mem_mb: 1100, presents: 7200,
  settings: 'cfg=1', fault_code: '0xc0000005', fault_module: 'UnityPlayer.dll',
  fault_offset: '0x1234', fault_addr: '0x7ff000000000',
  fault_access: 'w:0xdeadbeef@UnityPlayer.dll+0x99',
  fault_regs: 'rax=0x1 '.repeat(60).trim(), // 479 chars, under guest 512 cap
  fault_thread: 'main', last_api: 'GetProcAddress', guard_hit: 'none',
  exit_caller: 'UnityPlayer.dll+0x1591ba1', phase: 'native_entry',
  outcome: 'guest_fault', code: 3221225477, thread_id: 7,
  missing_apis: ['api1'], missing_imports: ['dll!fn'], failed_loads: ['x.dll'],
  gfx_errors: ['err'], progress: ['steam', 'first_frame',
    'perf:io=r=1234,rbk=56789,w=234,wbk=12345,ms=6789,mx=123'],
  last_events: ['fault:acc=w:0xdeadbeef'], exc_seen: ['0xc0000005'],
  loaded_modules: ['UnityPlayer.dll'], backtrace: ['mod+0x1'],
  exit_gpa: Array.from({ length: 32 }, (_, i) => `gpa${i}`),
  session_launches: 3, ts: 1766000000,
  // Reserved funnel/render keys (not yet emitted by the guest).
  label: 'CRASHED', funnel_stage: 'sustained', stage_window_ms: 100,
  stage_input_ms: 200, stage_audio_ms: 300, stage_save_ms: 400,
  stage_sustained_ms: 10000, input_count: 42, audio_started: 1,
  save_count: 2, hung: 0, no_progress_secs: 10, heartbeat_stale_secs: 0,
  presents_d3d11: 7200, presents_d3d9: 0, presents_vk: 0, presents_gdi: 0,
  presents_d3d12: 0, presents_d3d8: 0, presents_ddraw: 0, presents_gl: 0,
  presents_generated: 3600, res_w: 1920, res_h: 1080,
};

test('maximal guest record survives ingest intact', () => {
  const out = cleanRecord(structuredClone(maximal));
  assert.ok(out);
  for (const k of Object.keys(maximal)) {
    assert.deepEqual(out[k], maximal[k], `key dropped or truncated: ${k}`);
  }
  assert.equal(out.exit_gpa.length, 32);
  assert.ok(out.recv_ts);
});

test("exit_gpa success-evidence prefixes survive ingest", () => {
  const entries = [
    "synth-load:bink2w64.dll",
    "stub:bink2w64.dll!BinkGetError",
    "import:no_such_import_xyz.dll!MissingStaticSym",
    "exit:via=crt_exit",
  ];
  const out = cleanRecord({ kind: "launch", game: "Example", exit_gpa: entries });
  assert.deepEqual(out.exit_gpa, entries);
});

test('old-schema record (pre-presents/launch_id) still accepted', () => {
  const out = cleanRecord({ v: 1, kind: 'crash', game: 'Old', code: 1 });
  assert.ok(out);
  assert.equal(out.game, 'Old');
});

test('unknown and privacy-rail keys are dropped', () => {
  const out = cleanRecord({
    kind: 'launch', game: 'Example',
    input_contents: 'secret keys', save_filename: 'slot1.sav',
    window_title: 'Example - level 1', screenshot: 'base64',
    username: 'someone', totally_unknown: 1,
  });
  assert.ok(out);
  for (const k of ['input_contents', 'save_filename', 'window_title',
    'screenshot', 'username', 'totally_unknown']) {
    assert.equal(k in out, false, `key must be dropped: ${k}`);
  }
});

test('funnel + heartbeat keys at cap values survive intact', () => {
  const out = cleanRecord({
    kind: 'launch', funnel_stage: 'clean_exit',
    stage_window_ms: 86400000, stage_sustained_ms: 10000,
    stage_input_ms: 0, stage_audio_ms: 1, stage_save_ms: 2,
    input_count: 10000, audio_started: 1, save_count: 1000,
    hung: 1, no_progress_secs: 86400, heartbeat_stale_secs: 86400,
  });
  assert.ok(out);
  assert.equal(out.funnel_stage, 'clean_exit');
  assert.equal(out.stage_window_ms, 86400000);
  assert.equal(out.input_count, 10000);
  assert.equal(out.save_count, 1000);
  assert.equal(out.hung, 1);
  assert.equal(out.no_progress_secs, 86400);
  assert.equal(out.heartbeat_stale_secs, 86400);
});

test('funnel/heartbeat validation drops out-of-contract values', () => {
  const out = cleanRecord({
    kind: 'launch', funnel_stage: 'teleported', label: 'x'.repeat(40),
    stage_window_ms: -1, stage_input_ms: 86400001, stage_audio_ms: 1.5,
    stage_save_ms: 'soon', input_count: 999999, save_count: -3,
    audio_started: 2, hung: 2, no_progress_secs: 86401,
    heartbeat_stale_secs: -1,
  });
  assert.ok(out);
  for (const k of ['funnel_stage', 'stage_window_ms', 'stage_input_ms',
    'stage_audio_ms', 'stage_save_ms', 'save_count', 'audio_started',
    'hung', 'no_progress_secs', 'heartbeat_stale_secs']) {
    assert.equal(k in out, false, `key must be dropped: ${k}`);
  }
  // Counters clamp to the saturating cap (guest semantics), label to 32.
  assert.equal(out.input_count, 10000);
  assert.equal(out.label.length, 32);
});

test('measured-zero funnel/heartbeat counters are kept (not dropped)', () => {
  const out = cleanRecord({
    kind: 'launch', funnel_stage: 'process_start', input_count: 0,
    audio_started: 0, save_count: 0, hung: 0, no_progress_secs: 0,
    heartbeat_stale_secs: 0,
  });
  assert.ok(out);
  assert.equal(out.funnel_stage, 'process_start');
  assert.equal(out.input_count, 0);
  assert.equal(out.audio_started, 0);
  assert.equal(out.save_count, 0);
  assert.equal(out.hung, 0);
});

test('render breakdown validation drops out-of-contract values', () => {
  const out = cleanRecord({
    kind: 'launch', presents: 300, presents_d3d11: 100, presents_d3d9: 50,
    presents_d3d8: 25, presents_ddraw: 25, presents_vk: 50,
    presents_gl: 50, presents_d3d12: -1, presents_generated: 1.5,
    res_w: 0, res_h: 99999,
  });
  assert.ok(out);
  assert.equal(out.presents_d3d11, 100);
  assert.equal(out.presents_d3d9, 50);
  assert.equal(out.presents_d3d8, 25);
  assert.equal(out.presents_ddraw, 25);
  assert.equal(out.presents_vk, 50);
  assert.equal(out.presents_gl, 50);
  for (const k of ['presents_d3d12', 'presents_generated', 'res_w', 'res_h']) {
    assert.equal(k in out, false, `key must be dropped: ${k}`);
  }
  // Measured-zero breakdown counters are kept (schema marker).
  const zero = cleanRecord({ kind: 'launch', presents: 0,
    presents_d3d11: 0, presents_generated: 0 });
  assert.equal(zero.presents_d3d11, 0);
  assert.equal(zero.presents_generated, 0);
});

test('non-launch/crash kinds rejected', () => {
  assert.equal(cleanRecord({ kind: 'feedback' }), null);
  assert.equal(cleanRecord(null), null);
});

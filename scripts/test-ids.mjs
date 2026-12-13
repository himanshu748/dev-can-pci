#!/usr/bin/env node
// Tests for web/ids.js (IronBus Sentinel). Builds a synthetic vehicle bus of periodic ECUs with
// jitter and counters, then replays four classic CAN attacks and checks detection and false alarms.
// Prints a JSON scorecard; `--json path` also writes it to disk.

import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { writeFile } from 'node:fs/promises';

const require = createRequire(import.meta.url);
const { Sentinel } = require('../web/ids.js');

// Deterministic PRNG so results are reproducible.
function rng(seed) {
  let s = seed >>> 0;
  return () => ((s = (s * 1664525 + 1013904223) >>> 0) / 2 ** 32);
}

const ECUS = [
  { id: 0x0c9, periodMs: 10, dlc: 8, make: (i) => [0x10, i & 0xff, 0x20, 0x00, 0x00, 0x7f, 0x00, (i * 3) & 0xff] }, // engine rpm-ish
  { id: 0x1a0, periodMs: 20, dlc: 8, make: (i, r) => [0x00, 40 + Math.floor(r() * 20), 0x00, 0x00, 0x01, 0x00, 0x00, i & 0x0f] }, // wheel speed
  { id: 0x217, periodMs: 50, dlc: 4, make: () => [0x00, 0xca, 0xfe, 0x51] }, // body status
  { id: 0x3e9, periodMs: 100, dlc: 6, make: (i, r) => [0x02, Math.floor(r() * 4), 0x00, 0x00, i & 0xff, 0x00] }, // door / gear
];

function hex(bytes) {
  return bytes.map((b) => b.toString(16).padStart(2, '0').toUpperCase()).join('');
}

function normalTraffic(durationMs, seed = 1) {
  const r = rng(seed);
  const frames = [];
  for (const e of ECUS) {
    let t = r() * e.periodMs;
    let i = 0;
    while (t < durationMs) {
      const jitter = (r() - 0.5) * e.periodMs * 0.1; // ±5 % jitter
      frames.push({ ch: 0, dir: 'rx', id: `0x${e.id.toString(16)}`, id_num: e.id, eff: false, rtr: false, dlc: e.dlc, data: hex(e.make(i, r)), timestamp_ns: Math.round((t + jitter) * 1e6), attack: null });
      t += e.periodMs;
      i += 1;
    }
  }
  return frames;
}

function inject(base, attackFrames) {
  return [...base, ...attackFrames].sort((a, b) => a.timestamp_ns - b.timestamp_ns).map((f, i) => ({ ...f, gw_seq: i + 1 }));
}

const ATTACKS = {
  // Unknown arbitration ID injected by a compromised node.
  injection: (t0) => Array.from({ length: 20 }, (_, k) => ({ ch: 0, dir: 'rx', id: '0x666', id_num: 0x666, eff: false, rtr: false, dlc: 8, data: 'DEADBEEF00000000', timestamp_ns: Math.round((t0 + k * 7) * 1e6), attack: 'injection' })),
  // DoS-style flood of a legitimate ID.
  flood: (t0) => Array.from({ length: 40 }, (_, k) => ({ ch: 0, dir: 'rx', id: '0xc9', id_num: 0x0c9, eff: false, rtr: false, dlc: 8, data: '1000200000007F00', timestamp_ns: Math.round((t0 + k * 0.2) * 1e6), attack: 'flood' })),
  // Spoofed body-status frame that changes a byte which is constant in normal traffic.
  spoof: (t0) => Array.from({ length: 10 }, (_, k) => ({ ch: 0, dir: 'rx', id: '0x217', id_num: 0x217, eff: false, rtr: false, dlc: 4, data: '00CAFE00', timestamp_ns: Math.round((t0 + 13 + k * 50) * 1e6), attack: 'spoof' })),
  // Fuzzing: legitimate ID, random DLC and payload.
  fuzz: (t0, r) => Array.from({ length: 15 }, (_, k) => {
    const dlc = 1 + Math.floor(r() * 3);
    return { ch: 0, dir: 'rx', id: '0x3e9', id_num: 0x3e9, eff: false, rtr: false, dlc, data: hex(Array.from({ length: dlc }, () => Math.floor(r() * 256))), timestamp_ns: Math.round((t0 + 31 + k * 100) * 1e6), attack: 'fuzz' };
  }),
};

function run(frames, opts) {
  const s = new Sentinel(opts);
  const res = { tp: 0, fn: 0, fp: 0, collateral: 0, tn: 0, byAttack: {} };
  const lastAttack = new Map(); // id -> timestamp of the latest attack frame with that id
  for (const f of frames) {
    if (f.attack) lastAttack.set(f.id_num, f.timestamp_ns);
    const out = s.observe(f);
    if (out === null) continue;
    const hit = out.score > 0;
    if (f.attack) {
      res.byAttack[f.attack] ??= { frames: 0, detected: 0 };
      res.byAttack[f.attack].frames += 1;
      if (hit) { res.tp += 1; res.byAttack[f.attack].detected += 1; } else res.fn += 1;
    } else if (hit) {
      // A genuine frame right after an attack frame on the same ID is collateral of that attack
      // (its gap or counter is disturbed by the attacker), not a false alarm on clean traffic.
      const la = lastAttack.get(f.id_num);
      if (la !== undefined && f.timestamp_ns - la < 200e6) res.collateral += 1;
      else res.fp += 1;
    }
    else res.tn += 1;
  }
  return { ...res, summary: s.summary() };
}

const LEARN_MS = 3000;
const scorecard = {};

// 1. Clean traffic after learning must produce no alerts.
{
  const frames = inject(normalTraffic(10000, 7), []);
  const r = run(frames, { learnFrames: frames.filter((f) => f.timestamp_ns < LEARN_MS * 1e6).length });
  assert.equal(r.fp, 0, `false positives on clean traffic: ${JSON.stringify(r.summary.alerts.slice(0, 3))}`);
  scorecard.clean = { scored_frames: r.tn + r.fp, false_positives: r.fp };
}

// 2. Each attack, injected after the learning window, must be caught.
const r2 = rng(99);
for (const [name, make] of Object.entries(ATTACKS)) {
  const base = normalTraffic(10000, 11);
  const learnFrames = base.filter((f) => f.timestamp_ns < LEARN_MS * 1e6).length;
  const frames = inject(base, make(6000, r2));
  const r = run(frames, { learnFrames });
  const a = r.byAttack[name];
  assert.ok(a && a.frames > 0, `${name}: no attack frames scored`);
  const rate = a.detected / a.frames;
  assert.ok(rate >= 0.9, `${name}: detection rate ${rate}`);
  assert.equal(r.fp, 0, `${name}: false positives ${r.fp}`);
  scorecard[name] = { attack_frames: a.frames, detected: a.detected, detection_rate: Number(rate.toFixed(3)), false_positives: r.fp, collateral_alerts: r.collateral, first_alert: r.summary.alerts[0]?.reasons[0]?.text };
}

// 3. A slow ECU whose first frame comes after learnFrames is reached is still learned, because
//    learning also has to cover learnMinMs of bus time. Without that minimum it would be flagged forever.
{
  const slow = [];
  for (let t = 1200; t < 10000; t += 1500) {
    slow.push({ ch: 0, dir: 'rx', id: '0x5f0', id_num: 0x5f0, eff: false, rtr: false, dlc: 2, data: '0A00', timestamp_ns: Math.round(t * 1e6), attack: null });
  }
  const frames = inject(normalTraffic(10000, 5), slow);
  const firstSlow = frames.findIndex((f) => f.id_num === 0x5f0);
  assert.ok(firstSlow > 200, 'slow ECU must first appear after 200 frames for this test to mean anything');
  const withMin = run(frames, { learnFrames: 200 });
  assert.equal(withMin.fp, 0, `late slow ECU flagged: ${JSON.stringify(withMin.summary.alerts.slice(0, 2))}`);
  const withoutMin = run(frames, { learnFrames: 200, learnMinMs: 0 });
  assert.ok(withoutMin.fp > 0, 'expected the frame-count-only window to miss the slow ECU');
  scorecard.late_slow_ecu = { first_frame_index: firstSlow, false_positives: withMin.fp, false_positives_without_time_window: withoutMin.fp };
}

// 4. A byte that climbs in steps and falls back to a base value that is not a power-of-two wrap
//    (here 40, 47, 54, 41, ...) is not a rolling counter and must not raise counter alarms.
{
  const frames = [];
  for (let i = 0; i < 400; i++) {
    frames.push({ ch: 0, dir: 'rx', id: '0x1b0', id_num: 0x1b0, eff: false, rtr: false, dlc: 2, data: hex([0x00, 40 + ((i * 7) % 20)]), timestamp_ns: i * 20e6, attack: null });
  }
  const r = run(inject(frames, []), { learnFrames: 100, learnMinMs: 0 });
  assert.equal(r.fp, 0, `drifting byte treated as a counter: ${JSON.stringify(r.summary.alerts.slice(0, 2))}`);
  scorecard.non_counter_drift = { scored_frames: r.tn + r.fp, false_positives: r.fp };
}

// 5. Frames dropped while learning (including at a wrap, 255 -> 1) must not stop a +1 counter from
//    being learned, so a later out-of-sequence value is still caught as a counter jump.
{
  const frames = [];
  let c = 200;
  for (let i = 0; i < 300; i++) {
    c = (c + 1) % 256;
    if (i % 37 === 0 || c === 0) continue; // dropped frames, one of them right at the wrap
    frames.push({ ch: 0, dir: 'rx', id: '0x2c0', id_num: 0x2c0, eff: false, rtr: false, dlc: 2, data: hex([0x11, c]), timestamp_ns: i * 10e6, attack: null });
  }
  const learnFrames = frames.length;
  const t = frames[frames.length - 1].timestamp_ns;
  const last = c;
  frames.push({ ch: 0, dir: 'rx', id: '0x2c0', id_num: 0x2c0, eff: false, rtr: false, dlc: 2, data: hex([0x11, (last + 1) % 256]), timestamp_ns: t + 10e6, attack: null });
  frames.push({ ch: 0, dir: 'rx', id: '0x2c0', id_num: 0x2c0, eff: false, rtr: false, dlc: 2, data: hex([0x11, (last + 40) % 256]), timestamp_ns: t + 20e6, attack: 'counter' });
  const r = run(inject(frames, []), { learnFrames, learnMinMs: 0 });
  assert.equal(r.fp, 0, `counter with dropped frames raised false alarms: ${JSON.stringify(r.summary.alerts.slice(0, 2))}`);
  assert.equal(r.byAttack.counter?.detected, 1, 'counter jump after lossy learning was missed');
  assert.equal(r.summary.alerts[0].reasons[0].kind, 'counter');
  scorecard.counter_with_dropped_frames = { false_positives: r.fp, jump_detected: r.byAttack.counter.detected === 1 };
}

// 6. TX frames are never judged, learning returns null, reset clears state.
{
  const s = new Sentinel({ learnFrames: 1, learnMinMs: 0 });
  assert.equal(s.observe({ ch: 0, dir: 'tx', id: '0x1', id_num: 1, dlc: 0, data: '', timestamp_ns: 1 }), null);
  assert.equal(s.observe({ ch: 0, dir: 'rx', id: '0x1', id_num: 1, dlc: 0, data: '', timestamp_ns: 1 }), null);
  assert.equal(s.learning, false);
  s.reset();
  assert.equal(s.learning, true);
}

console.log(JSON.stringify(scorecard, null, 2));
const i = process.argv.indexOf('--json');
if (i > 0) await writeFile(process.argv[i + 1], JSON.stringify(scorecard, null, 2) + '\n');
console.log('ids tests passed');

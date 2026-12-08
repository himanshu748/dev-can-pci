#!/usr/bin/env node
// Automated verification for web/server.mjs, web/index.html, web/evidence.html, and scripts/embed-evidence.mjs.
// Spins up a mock can_gateway matching docs/driver-api.md, starts web/server.mjs, and verifies static + proxy paths.

import assert from 'node:assert/strict';
import http from 'node:http';
import { execFile } from 'node:child_process';
import { copyFile, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

import { createAnalyzerServer } from '../web/server.mjs';

const execFileAsync = promisify(execFile);
const ROOT = resolve(fileURLToPath(new URL('..', import.meta.url)));

function createMockGateway({ verify = false, omitRxId, staleRxId, zeroBurst = false, expectedBurstCount } = {}) {
  let seq = 1;
  const frames = [
    {
      gw_seq: 1,
      ch: 0,
      dir: 'tx',
      id: '0x123',
      id_num: 0x123,
      eff: false,
      rtr: false,
      dlc: 4,
      data: 'DEADBEEF',
      drv_seq: 1,
      timestamp_ns: 1000000,
    },
  ];

  const filterState = {
    enabled: false,
    extended: false,
    single_mode: true,
    rtr_match: 0,
    code: '0x0',
    mask: '0x0',
    acr: ['00', '00', '00', '00'],
    amr: ['FF', 'FF', 'FF', 'FF'],
  };

  function sendJson(res, status, obj) {
    res.writeHead(status, {
      'content-type': 'application/json',
      'access-control-allow-origin': '*',
      'cache-control': 'no-store',
    });
    res.end(JSON.stringify(obj));
  }

  return http.createServer((req, res) => {
    const url = new URL(req.url || '/', 'http://127.0.0.1');
    const p = url.pathname;
    const q = url.searchParams;

    if (req.method === 'OPTIONS') {
      res.writeHead(204);
      res.end();
      return;
    }

    if (req.method === 'GET' && p === '/api/status') {
      return sendJson(res, 200, {
        ok: true,
        uptime_ms: 4200,
        os: { sysname: verify ? 'QNX' : 'MockTestOS', release: verify ? '8.0.0' : '0.0', version: 'test', machine: 'x86_64', cpus: 4 },
        channel_count: 2,
        channels: [0, 1].map((idx) => ({
          index: idx,
          path: `/dev/can${idx}`,
          card: 'mioe3680_pci',
          pci: {
            vid: '0x13FE',
            did: '0xC302',
            bdf: '00:04.0',
            bus: 0,
            dev: 4,
            func: 0,
            channel: idx,
            bar_index: idx,
            bar_type: 'IO',
            bar_addr: idx === 0 ? '0xC000' : '0xC400',
            bar_size: 1024,
            reg_stride: 4,
            irq: 11,
            has_s5920: false,
            s5920_intcsr: '0x00000000',
          },
          config: {
            bitrate: 500000,
            btr0: '0x00',
            btr1: '0x1C',
            mode: 'normal',
            filter: filterState,
          },
          stats: {
            state: 'error_active',
            tx_frames: idx === 0 ? seq : 0,
            rx_frames: idx === 1 ? seq : 0,
            tx_errors: 0,
            rx_errors: 0,
            rx_overruns: 0,
            rx_ring_drops: 0,
            invalid_rejected: 0,
            listen_only_rejected: 0,
            bus_off_rejected: 0,
            irq_count: seq,
            rx_irqs: idx === 1 ? seq : 0,
            tx_irqs: idx === 0 ? seq : 0,
            bus_off_events: 0,
            bus_off_recoveries: 0,
            rx_queue_depth: 0,
            hw_sr: '0x3C',
            hw_txerr: 0,
            hw_rxerr: 0,
            hw_ecc: '0x00',
            isr_latency: {
              samples: 10,
              min_us: 11,
              p50_us: 24,
              p95_us: 48,
              p99_us: 62,
              max_us: 65,
              last_us: 20,
              buckets: [0, 5, 4, 1, 0, 0, 0, 0],
            },
          },
        })),
      });
    }

    if (req.method === 'GET' && p === '/api/frames') {
      const since = Number(q.get('since') || 0);
      const out = frames.filter((f) => f.gw_seq > since);
      if (verify && q.get('limit') === '1') return sendJson(res, 200, { ok: true, latest_seq: seq, frames: out.slice(-1) });
      return sendJson(res, 200, { ok: true, latest_seq: seq, frames: out });
    }

    if (req.method === 'GET' && p === '/api/regs') {
      const ch = Number(q.get('ch') || 0);
      const regs = new Array(32).fill(0);
      regs[0] = 0x08; // MOD: AFM=1
      regs[2] = 0x3c; // SR
      regs[3] = 0x00; // IR skipped
      regs[4] = 0xef; // IER
      regs[31] = 0x88; // CDR
      return sendJson(res, 200, {
        ok: true,
        ch,
        regs,
        named: {
          MOD: '0x08',
          SR: '0x3C',
          IER: '0xEF',
          BTR0: '0x00',
          BTR1: '0x1C',
          OCR: '0x1A',
          CDR: '0x88',
          RXERR: 0,
          TXERR: 0,
          ECC: '0x00',
        },
        acr: filterState.acr,
        amr: filterState.amr,
      });
    }

    if (req.method === 'POST' && p === '/api/tx') {
      const dlc = Number(q.get('dlc') ?? (q.get('data') || '').length / 2);
      if (dlc > 8) {
        return sendJson(res, 400, {
          ok: false,
          errno: 22,
          error: 'Invalid argument',
          detail: 'driver write() rejected frame',
        });
      }
      seq += 1;
      const idNum = parseInt(q.get('id') || '0', 16);
      frames.push({
        gw_seq: seq,
        ch: Number(q.get('ch') || 0),
        dir: 'tx',
        id: `0x${idNum.toString(16).toUpperCase()}`,
        id_num: idNum,
        eff: q.get('eff') === '1',
        rtr: q.get('rtr') === '1',
        dlc,
        data: q.get('data') || '',
        drv_seq: seq,
        timestamp_ns: seq * 1000000,
      });
      if (verify && idNum !== omitRxId) {
        const gwSeq = idNum === staleRxId ? 1 : ++seq;
        frames.push({ ...frames.at(-1), gw_seq: gwSeq, ch: 1, dir: 'rx' });
      }
      return sendJson(res, 200, {
        ok: true,
        ch: Number(q.get('ch') || 0),
        id: `0x${idNum.toString(16).toUpperCase()}`,
        dlc,
        eff: q.get('eff') === '1',
        rtr: q.get('rtr') === '1',
      });
    }

    if (req.method === 'POST' && p === '/api/config/filter') {
      filterState.enabled = q.get('enabled') === '1';
      filterState.code = `0x${(q.get('code') || '0').toUpperCase()}`;
      filterState.mask = `0x${(q.get('mask') || '0').toUpperCase()}`;
      filterState.acr = filterState.enabled ? ['24', '00', '00', '00'] : ['00', '00', '00', '00'];
      filterState.amr = filterState.enabled ? ['01', 'FF', 'FF', 'FF'] : ['FF', 'FF', 'FF', 'FF'];
      return sendJson(res, 200, {
        ok: true,
        ch: Number(q.get('ch') || 1),
        enabled: filterState.enabled,
        code: filterState.code,
        mask: filterState.mask,
        acr: filterState.acr,
        amr: filterState.amr,
      });
    }

    if (req.method === 'POST' && p === '/api/test/burst') {
      if (expectedBurstCount !== undefined && q.get('count') !== expectedBurstCount) {
        return sendJson(res, 400, { ok: false, error: 'unexpected burst count' });
      }
      const count = Number(q.get('count') || 50);
      return sendJson(res, 200, {
        ok: true,
        sent: zeroBurst ? 0 : count,
        received: zeroBurst ? 0 : count,
        lost: 0,
        elapsed_us: 3200,
        rx_irq_count: count,
        rx_isr_latency: {
          samples: count,
          min_us: 10,
          p50_us: 22,
          p95_us: 45,
          p99_us: 58,
          max_us: 64,
          last_us: 19,
          buckets: [0, 28, 18, 4, 0, 0, 0, 0],
        },
      });
    }

    if (req.method === 'POST' && p === '/api/test/filter') {
      return sendJson(res, 200, {
        ok: true,
        filter_code: '0x120',
        filter_mask: '0x7F0',
        acr: ['24', '00', '00', '00'],
        amr: ['01', 'FF', 'FF', 'FF'],
        sent_ids: ['0x123', '0x456', '0x12A', '0x700'],
        received_count: 2,
        hw_filtered_dropped: 2,
        received_ids: ['0x123', '0x12A'],
      });
    }

    if (req.method === 'POST' && p === '/api/test/invalid') {
      return sendJson(res, 200, {
        ok: true,
        cases: [
          { name: 'dlc_gt_8', errno: 22, rejected: true },
          { name: 'sff_id_gt_7ff', errno: 22, rejected: true },
          { name: 'eff_id_gt_1fffffff', errno: 22, rejected: true },
          { name: 'invalid_bitrate_33333', errno: 22, rejected: true },
        ],
        invalid_rejected_delta: 4,
      });
    }

    if (req.method === 'POST' && p === '/api/test/busoff') {
      return sendJson(res, 200, {
        ok: true,
        tx_during_busoff_errno: 250,
        tx_during_busoff_refused: true,
        recovery_us: 18,
        post_recovery_tx_ok: true,
        post_recovery_rx_count: 1,
        state: 'error_active',
        bus_off_events: 1,
        bus_off_recoveries: 1,
      });
    }

    if (req.method === 'POST' && p === '/api/busoff') {
      const action = q.get('action');
      return sendJson(res, 200, {
        ok: true,
        ch: Number(q.get('ch') || 0),
        action,
        state: action === 'inject' ? 'bus_off' : 'error_active',
        recovery_us: action === 'recover' ? 14 : 0,
      });
    }

    if (req.method === 'POST' && p === '/api/reset-stats') {
      return sendJson(res, 200, { ok: true });
    }

    sendJson(res, 404, { ok: false, error: 'not found' });
  });
}

async function listen(server) {
  await new Promise((resolveListen) => server.listen(0, '127.0.0.1', resolveListen));
  return server.address().port;
}

async function close(server) {
  await new Promise((resolveClose) => server.close(resolveClose));
}

async function testLiveVerifier() {
  const dir = await mkdtemp(join(tmpdir(), 'ironbus-verify-'));
  try {
    async function verify(name, options, failedCheck, burstCount = '4') {
      const gw = createMockGateway({ verify: true, ...options });
      const port = await listen(gw);
      const out = join(dir, `${name}.json`);
      const run = () => execFileAsync('bash', [join(ROOT, 'scripts/verify-qnx.sh'), out], {
        env: { ...process.env, GATEWAY: `http://127.0.0.1:${port}`, BURST_COUNT: burstCount },
      });
      try {
        if (failedCheck) {
          await assert.rejects(run, (err) => err.code === 1 && err.stdout.includes(`[FAIL] ${failedCheck}`));
        } else {
          await run();
        }
        const saved = await readFile(out, 'utf8');
        assert.equal(JSON.parse(saved).all_passed, !failedCheck);
        await assert.rejects(run, (err) => err.code === 1 && err.stderr.includes('Evidence output already exists'));
        assert.equal(await readFile(out, 'utf8'), saved);
      } finally {
        await close(gw);
      }
    }

    await verify('valid', {});
    await verify('zero-padded', { expectedBurstCount: '50' }, undefined, '050');
    await verify('zero-burst', { zeroBurst: true }, 'burst_irq_roundtrip');
    await verify('missing-rx', { omitRxId: 0x3A5 }, 'sff_eff_rtr_tx');
    await verify('stale-rx', { staleRxId: 0x18DAF110 }, 'sff_eff_rtr_tx');
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
}

async function testEvidenceInlineSyntaxAndEmbed() {
  const htmlPath = join(ROOT, 'web/evidence.html');
  const html = await readFile(htmlPath, 'utf8');

  // Verify embedded JSON parses cleanly and is truthful (pending_qnx_guest_capture or valid schema)
  const jsonMatch = html.match(/<script\s+id="embedded-evidence"\s+type="application\/json">([\s\S]*?)<\/script>/);
  assert.ok(jsonMatch, 'web/evidence.html must contain embedded-evidence JSON script tag');
  const embedded = JSON.parse(jsonMatch[1]);
  assert.ok(
    embedded.status === 'pending_qnx_guest_capture' || embedded.schema_version === 1,
    'embedded-evidence must be either pending_qnx_guest_capture or schema_version 1',
  );

  // Verify inline JS compiles cleanly
  const scriptMatches = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)];
  assert.ok(scriptMatches.length >= 1, 'web/evidence.html must contain inline viewer script');
  for (const m of scriptMatches) {
    // eslint-disable-next-line no-new-func
    new Function(m[1]);
  }

  // Test scripts/embed-evidence.mjs on an isolated temp copy
  const dir = await mkdtemp(join(tmpdir(), 'ironbus-embed-'));
  try {
    const tmpHtml = join(dir, 'evidence.html');
    const tmpRun = join(dir, 'run.json');
    await copyFile(htmlPath, tmpHtml);
    const sampleRun = {
      schema_version: 1,
      captured_utc: '2026-11-30T00:00:00Z',
      all_passed: true,
      checks: { qnx_8_0_os: true, dual_pci_channels: true },
      os: { sysname: 'QNX', release: '8.0.0', machine: 'x86_64', cpus: 4 },
      note: 'escape test </script> safe',
    };
    await writeFile(tmpRun, JSON.stringify(sampleRun, null, 2), 'utf8');

    await execFileAsync('node', [join(ROOT, 'scripts/embed-evidence.mjs'), tmpRun, tmpHtml]);
    const updatedHtml = await readFile(tmpHtml, 'utf8');
    const updatedMatch = updatedHtml.match(/<script\s+id="embedded-evidence"\s+type="application\/json">([\s\S]*?)<\/script>/);
    assert.ok(updatedMatch, 'embedded-evidence tag preserved after embed-evidence.mjs');
    const reparsed = JSON.parse(updatedMatch[1]);
    assert.equal(reparsed.schema_version, 1);
    assert.equal(reparsed.os.sysname, 'QNX');
    assert.equal(reparsed.note, 'escape test </script> safe');
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
}

async function testArchivedEvidenceMatchesEmbedded() {
  const html = await readFile(resolve(ROOT, 'web/evidence.html'), 'utf8');
  const m = html.match(/<script\s+id="embedded-evidence"\s+type="application\/json">([\s\S]*?)<\/script>/);
  assert.ok(m, 'embedded evidence block present');
  const embedded = JSON.parse(m[1]);
  const archived = JSON.parse(await readFile(resolve(ROOT, 'evidence/run-2026-12-05.json'), 'utf8'));
  assert.deepEqual(archived, embedded, 'evidence/run-2026-12-05.json must equal the capture embedded in web/evidence.html');
  assert.equal(archived.all_passed, true);
  assert.equal(archived.os.sysname, 'QNX');
}

async function run() {
  console.log('IronBus (dev-can-pci) web server, proxy, and evidence verification suite');

  const gw = createMockGateway();
  const gwPort = await listen(gw);
  const app = createAnalyzerServer({
    targetUrl: `http://127.0.0.1:${gwPort}`,
    rootDir: join(ROOT, 'web'),
  });
  const appPort = await listen(app);
  const base = `http://127.0.0.1:${appPort}`;

  try {
    // 1. Static files
    const idx = await fetch(`${base}/`);
    assert.equal(idx.status, 200);
    assert.match(idx.headers.get('content-type') || '', /text\/html/);
    const idxText = await idx.text();
    assert.match(idxText, /IronBus Hardware Analyzer/);
    assert.match(idxText, /IR \(0x03\)/);
    console.log('  [PASS] GET / serves web/index.html');

    const css = await fetch(`${base}/styles.css`);
    assert.equal(css.status, 200);
    assert.match(css.headers.get('content-type') || '', /text\/css/);

    const js = await fetch(`${base}/app.js`);
    assert.equal(js.status, 200);
    assert.match(js.headers.get('content-type') || '', /text\/javascript/);

    const ev = await fetch(`${base}/evidence.html`);
    assert.equal(ev.status, 200);
    const evText = await ev.text();
    assert.match(evText, /embedded-evidence/);
    console.log('  [PASS] GET /styles.css, /app.js, /evidence.html serve cleanly');

    // 2. Security blocks
    const blockMjs = await fetch(`${base}/server.mjs`);
    assert.equal(blockMjs.status, 404);
    const blockTrav = await fetch(`${base}/../qnx/can_abi.h`);
    assert.equal(blockTrav.status, 404);
    console.log('  [PASS] Static server blocks .mjs and path traversal');

    // 3. API GET proxying
    const stRes = await fetch(`${base}/api/status`);
    assert.equal(stRes.status, 200);
    const stJson = await stRes.json();
    assert.equal(stJson.ok, true);
    assert.equal(stJson.channel_count, 2);
    assert.equal(stJson.channels[0].pci.vid, '0x13FE');

    const frRes = await fetch(`${base}/api/frames?since=0&limit=10`);
    assert.equal(frRes.status, 200);
    const frJson = await frRes.json();
    assert.equal(frJson.ok, true);
    assert.equal(frJson.frames.length, 1);

    const regRes = await fetch(`${base}/api/regs?ch=0`);
    assert.equal(regRes.status, 200);
    const regJson = await regRes.json();
    assert.equal(regJson.regs.length, 32);
    assert.equal(regJson.regs[3], 0);
    console.log('  [PASS] GET /api/status, /api/frames, /api/regs proxied accurately');

    // 4. API POST proxying & error passthrough
    const txOk = await fetch(`${base}/api/tx?ch=0&id=123&dlc=4&data=DEADBEEF`, { method: 'POST' });
    assert.equal(txOk.status, 200);
    assert.equal((await txOk.json()).ok, true);

    const txBad = await fetch(`${base}/api/tx?ch=0&id=100&dlc=9`, { method: 'POST' });
    assert.equal(txBad.status, 400);
    const txBadJson = await txBad.json();
    assert.equal(txBadJson.ok, false);
    assert.equal(txBadJson.errno, 22);

    const fltRes = await fetch(`${base}/api/config/filter?ch=1&enabled=1&code=120&mask=7F0`, { method: 'POST' });
    assert.equal(fltRes.status, 200);
    assert.deepEqual((await fltRes.json()).acr, ['24', '00', '00', '00']);

    for (const ep of [
      '/api/test/burst?count=50&id=200',
      '/api/test/filter',
      '/api/test/invalid',
      '/api/test/busoff',
      '/api/busoff?ch=0&action=inject',
      '/api/reset-stats?ch=all',
    ]) {
      const r = await fetch(`${base}${ep}`, { method: 'POST' });
      assert.equal(r.status, 200, `expected 200 for ${ep}`);
      const j = await r.json();
      assert.equal(j.ok, true, `expected ok:true for ${ep}`);
    }
    console.log('  [PASS] POST /api/tx (valid + EINVAL 400), /api/config/filter, and all /api/test/* endpoints proxied');

    // 5. Offline error handling (close mock gateway)
    await close(gw);
    const offRes = await fetch(`${base}/api/status`);
    assert.equal(offRes.status, 502);
    const offJson = await offRes.json();
    assert.equal(offJson.ok, false);
    assert.equal(offJson.offline, true);
    console.log('  [PASS] Unreachable can_gateway returns structured HTTP 502 offline JSON');

    // 6. Evidence HTML inline script + embed-evidence.mjs
    await testEvidenceInlineSyntaxAndEmbed();
    console.log('  [PASS] web/evidence.html inline JS and scripts/embed-evidence.mjs verified');

    await testArchivedEvidenceMatchesEmbedded();
    console.log('  [PASS] evidence/run-2026-12-05.json matches the capture embedded in web/evidence.html');

    await testLiveVerifier();
    console.log('  [PASS] QNX verifier requires fresh RX, nonzero complete bursts, and a new output path (mock gateway)');

    console.log('ALL WEB VERIFICATION CHECKS PASSED');
  } finally {
    await close(app);
    try {
      await close(gw);
    } catch {
      // already closed in offline test
    }
  }
}

run().catch((err) => {
  console.error('WEB TEST FAILED:', err);
  process.exit(1);
});

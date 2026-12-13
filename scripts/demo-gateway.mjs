#!/usr/bin/env node
// Demo gateway for trying the analyzer and IronBus Sentinel without a QNX guest.
// It serves the can_gateway API (docs/driver-api.md) with SYNTHETIC traffic: four periodic ECUs
// received on can1, and frames you transmit on can0 echoed back as RX on can1 like the emulated bus.
// It reports sysname "DEMO", so the analyzer labels it as non-QNX. Nothing here talks to a driver.
//
//   node scripts/demo-gateway.mjs            # gateway on 127.0.0.1:8080
//   QNX_URL=http://127.0.0.1:8080 node web/server.mjs   # analyzer on http://127.0.0.1:3000

import http from 'node:http';

const PORT = Number(process.env.DEMO_PORT || 8080);
const start = process.hrtime.bigint();
const nowNs = () => Number(process.hrtime.bigint() - start);
let seq = 0;
let frames = [];
const counts = { tx: 0, rx: 0 };

const ECUS = [
  { id: 0x0c9, periodMs: 10, make: (i) => [0x10, i & 0xff, 0x20, 0x00, 0x00, 0x7f, 0x00, (i * 3) & 0xff] },
  { id: 0x1a0, periodMs: 20, make: (i) => [0x00, 40 + ((i * 7) % 20), 0x00, 0x00, 0x01, 0x00, 0x00, i & 0x0f] },
  { id: 0x217, periodMs: 50, make: () => [0x00, 0xca, 0xfe, 0x51] },
  { id: 0x3e9, periodMs: 100, make: (i) => [0x02, i % 4, 0x00, 0x00, i & 0xff, 0x00] },
];

const hex = (b) => b.map((x) => x.toString(16).padStart(2, '0').toUpperCase()).join('');

function push(ch, dir, idNum, bytes) {
  seq += 1;
  counts[dir] += 1;
  frames.push({ gw_seq: seq, ch, dir, id: `0x${idNum.toString(16).toUpperCase()}`, id_num: idNum, eff: false, rtr: false, dlc: bytes.length, data: hex(bytes), drv_seq: seq, timestamp_ns: nowNs() });
  if (frames.length > 20000) frames = frames.slice(-10000);
}

for (const e of ECUS) {
  let i = 0;
  setInterval(() => push(1, 'rx', e.id, e.make(i++)), e.periodMs);
}

const channel = (idx) => ({
  index: idx, path: `/dev/can${idx}`, card: 'demo (synthetic)',
  pci: { vid: '0x13FE', did: '0xC302', bdf: '00:04.0', bus: 0, dev: 4, func: 0, channel: idx, bar_index: idx, bar_type: 'IO', bar_addr: idx ? '0xC400' : '0xC000', bar_size: 1024, reg_stride: 4, irq: 11, has_s5920: false, s5920_intcsr: '0x00000000' },
  config: { bitrate: 500000, btr0: '0x00', btr1: '0x1C', mode: 'normal', filter: { enabled: false, extended: false, single_mode: true, rtr_match: 0, code: '0x0', mask: '0x0', acr: ['00', '00', '00', '00'], amr: ['FF', 'FF', 'FF', 'FF'] } },
  stats: { state: 'error_active', tx_frames: idx ? 0 : counts.tx, rx_frames: idx ? counts.rx : 0, tx_errors: 0, rx_errors: 0, rx_overruns: 0, rx_ring_drops: 0, invalid_rejected: 0, listen_only_rejected: 0, bus_off_rejected: 0, irq_count: seq, rx_irqs: idx ? counts.rx : 0, tx_irqs: idx ? 0 : counts.tx, bus_off_events: 0, bus_off_recoveries: 0, rx_queue_depth: 0, hw_sr: '0x3C', hw_txerr: 0, hw_rxerr: 0, hw_ecc: '0x00', isr_latency: { samples: 0, min_us: 0, p50_us: 0, p95_us: 0, p99_us: 0, max_us: 0, last_us: 0, buckets: [0, 0, 0, 0, 0, 0, 0, 0] } },
});

const send = (res, status, obj) => {
  res.writeHead(status, { 'content-type': 'application/json', 'cache-control': 'no-store' });
  res.end(JSON.stringify(obj));
};

http.createServer((req, res) => {
  const url = new URL(req.url || '/', 'http://127.0.0.1');
  const q = url.searchParams;
  const p = url.pathname;
  if (req.method === 'GET' && p === '/api/status') {
    return send(res, 200, { ok: true, uptime_ms: Math.round(nowNs() / 1e6), os: { sysname: 'DEMO', release: 'synthetic', version: 'demo', machine: 'x86_64', cpus: 1 }, channel_count: 2, channels: [channel(0), channel(1)] });
  }
  if (req.method === 'GET' && p === '/api/frames') {
    const limit = Number(q.get('limit') || 128);
    // A new client (since=0) or one that fell behind the buffer starts at the newest frames, so it
    // never sees a gap in the middle of the stream.
    let since = Number(q.get('since') || 0);
    if (since === 0 || (frames.length && since < frames[0].gw_seq - 1)) since = Math.max(0, seq - 64);
    const out = frames.filter((f) => f.gw_seq > since).slice(0, limit);
    return send(res, 200, { ok: true, latest_seq: out.length ? out[out.length - 1].gw_seq : seq, frames: out });
  }
  if (req.method === 'GET' && p === '/api/regs') {
    return send(res, 200, { ok: true, ch: Number(q.get('ch') || 0), regs: new Array(32).fill(0), named: { MOD: '0x00', SR: '0x3C', IER: '0xEF', BTR0: '0x00', BTR1: '0x1C', OCR: '0x1A', CDR: '0x88', RXERR: 0, TXERR: 0, ECC: '0x00' }, acr: ['00', '00', '00', '00'], amr: ['FF', 'FF', 'FF', 'FF'] });
  }
  if (req.method === 'POST' && p === '/api/tx') {
    const data = q.get('data') || '';
    const idNum = parseInt(q.get('id') || '0', 16);
    const bytes = data.match(/../g)?.map((h) => parseInt(h, 16)) || [];
    if (bytes.length > 8) return send(res, 400, { ok: false, errno: 22, error: 'Invalid argument' });
    push(Number(q.get('ch') || 0), 'tx', idNum, bytes);
    push(1, 'rx', idNum, bytes); // the demo bus loops can0 back to can1
    return send(res, 200, { ok: true, gw_seq: seq });
  }
  if (req.method === 'POST') return send(res, 200, { ok: true, demo: true });
  send(res, 404, { ok: false, error: 'not found' });
}).listen(PORT, '127.0.0.1', () => console.log(`demo gateway (synthetic traffic, not QNX) on http://127.0.0.1:${PORT}`));

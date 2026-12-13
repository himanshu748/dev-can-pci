// IronBus Sentinel: an unsupervised CAN intrusion detector for frames received by dev-can-pci.
//
// It learns a per-identifier baseline from live traffic (no labels, no cloud, no API key):
//   - inter-arrival period: Welford mean and variance of the gap between frames of one ID
//   - DLC set: which data lengths that ID has used
//   - payload envelope: per-byte min/max and which bytes stayed constant
// Learning lasts for learnFrames frames and at least learnMinMs of bus time. An ID that first
// appears after that is reported as unknown_id, so the window should cover the slowest ECU's period.
// After the learning window it scores every frame and raises explainable alerts:
//   unknown_id   an ID never seen while learning (injection / spoofed ECU)
//   flood        frames of one ID arriving far faster than learned (DoS / injection)
//   dlc_change   a DLC that ID never used
//   payload      a byte outside its learned envelope, or a constant byte that changed
//   counter      a rolling-counter byte (learned step, e.g. +1 mod 16) jumped out of sequence
// Works in the browser (window.IronBusSentinel) and in Node (module.exports) so it is unit tested.
(function (root, factory) {
  if (typeof module === 'object' && module.exports) module.exports = factory();
  else root.IronBusSentinel = factory();
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  const DEFAULTS = {
    learnFrames: 200,     // frames observed before scoring starts
    learnMinMs: 2000,     // and at least this much bus time, so slower ECUs get seen while learning
    minPeriodSamples: 5,  // gaps per ID needed before period scoring
    floodRatio: 0.25,     // gap below this fraction of the learned mean is a flood
    floodMinZ: 4,         // and also this many standard deviations below the mean
    maxAlerts: 200,
  };

  function key(f) {
    return `${f.ch}:${f.eff ? 'e' : 's'}:${(f.id_num ?? parseInt(f.id, 16)) >>> 0}`;
  }

  function bytesOf(hex) {
    const out = [];
    const s = String(hex || '');
    for (let i = 0; i + 1 < s.length; i += 2) out.push(parseInt(s.slice(i, i + 2), 16));
    return out;
  }

  // Smallest power of two above the largest value a byte has taken (counter wrap width).
  function modulus(max) {
    let m = 2;
    while (m <= max && m < 256) m *= 2;
    return m;
  }

  // A counter's change is its step, or 2-3 steps when frames were dropped (the scorer allows the same).
  function stepFits(step, d, m) {
    if (step === undefined || step === null) return true;
    return [1, 2, 3].some((k) => (step * k) % m === d % m);
  }

  class Sentinel {
    constructor(opts = {}) {
      this.opts = { ...DEFAULTS, ...opts };
      this.reset();
    }

    reset() {
      this.ids = new Map();
      this.seen = 0;
      this.firstTs = null;
      this.lastTs = null;
      this.alerts = [];
      this.scored = 0;
      this.flagged = 0;
    }

    // Bus time covered so far, in milliseconds (from frame timestamps, not the wall clock).
    get learnedMs() {
      return this.firstTs === null ? 0 : (this.lastTs - this.firstTs) / 1e6;
    }

    get learning() {
      return this.seen < this.opts.learnFrames || this.learnedMs < this.opts.learnMinMs;
    }

    _profile(k) {
      let p = this.ids.get(k);
      if (!p) {
        p = { n: 0, lastTs: null, gapN: 0, gapMean: 0, gapM2: 0, dlcs: new Set(), min: [], max: [], konst: [], last: [], step: [], wrapped: [], learned: this.learning };
        this.ids.set(k, p);
      }
      return p;
    }

    _learn(p, f, gap, data) {
      if (gap !== null && gap > 0) {
        p.gapN += 1;
        const d = gap - p.gapMean;
        p.gapMean += d / p.gapN;
        p.gapM2 += d * (gap - p.gapMean);
      }
      p.dlcs.add(f.dlc);
      data.forEach((b, i) => {
        if (p.min[i] === undefined) {
          p.min[i] = b; p.max[i] = b; p.konst[i] = b;
        } else {
          if (b < p.last[i]) {
            // A counter wrap tells us its width, but only if it lands where a power-of-two counter
            // with the learned step would. Anything else (a value that drifts and falls back) is
            // not a counter, so it gets the payload envelope instead of sequence checks.
            p.wrapped[i] = true;
            const m = modulus(Math.max(p.max[i], p.last[i]));
            if (!stepFits(p.step[i], (b - p.last[i] + m) % m, m)) p.step[i] = null;
          } else if (p.step[i] === undefined) p.step[i] = b - p.last[i];
          else if (!stepFits(p.step[i], b - p.last[i], 256)) p.step[i] = null;
          if (b > p.max[i]) p.max[i] = b;
          if (b < p.min[i]) p.min[i] = b;
          if (p.konst[i] !== b) p.konst[i] = null;
        }
        p.last[i] = b;
      });
    }

    _isCounter(p, i) {
      const st = p.step[i];
      return st !== undefined && st !== null && st > 0 && p.konst[i] === null;
    }

    _score(p, f, gap, data) {
      const reasons = [];
      if (!p.learned) {
        reasons.push({ kind: 'unknown_id', severity: 3, text: `ID ${f.id} on can${f.ch} never appeared while learning normal traffic` });
        return reasons;
      }
      if (gap !== null && p.gapN >= this.opts.minPeriodSamples) {
        const sd = Math.sqrt(p.gapN > 1 ? p.gapM2 / (p.gapN - 1) : 0);
        const z = sd > 0 ? (p.gapMean - gap) / sd : (gap < p.gapMean ? Infinity : 0);
        if (gap < p.gapMean * this.opts.floodRatio && z >= this.opts.floodMinZ) {
          reasons.push({ kind: 'flood', severity: 3, text: `ID ${f.id} arrived ${(gap / 1e6).toFixed(3)} ms after the previous frame; learned period is ${(p.gapMean / 1e6).toFixed(3)} ms` });
        }
      }
      if (!p.dlcs.has(f.dlc)) {
        reasons.push({ kind: 'dlc_change', severity: 2, text: `ID ${f.id} used DLC ${f.dlc}; learned DLCs: ${[...p.dlcs].join(', ')}` });
      }
      data.forEach((b, i) => {
        if (p.min[i] === undefined) return;
        if (this._isCounter(p, i)) {
          const m = p.wrapped[i] ? modulus(p.max[i]) : 256;
          const step = p.step[i];
          const d = (b - p.last[i] + 256 * m) % m;
          const ok = b < m && [1, 2, 3].some((k) => (step * k) % m === d);
          if (ok) p.last[i] = b;
          else reasons.push({ kind: 'counter', severity: 2, text: `byte ${i} of ID ${f.id} is a rolling counter (+${step} mod ${m}) but jumped from ${p.last[i]} to ${b}` });
          return;
        }
        if (p.konst[i] !== null && p.konst[i] !== undefined && b !== p.konst[i]) {
          reasons.push({ kind: 'payload', severity: 2, text: `byte ${i} of ID ${f.id} was always 0x${p.konst[i].toString(16).padStart(2, '0').toUpperCase()}, now 0x${b.toString(16).padStart(2, '0').toUpperCase()}` });
        } else if (b < p.min[i] || b > p.max[i]) {
          reasons.push({ kind: 'payload', severity: 1, text: `byte ${i} of ID ${f.id} = ${b} is outside learned range ${p.min[i]}..${p.max[i]}` });
        }
      });
      return reasons;
    }

    // Feed one frame (gateway JSON shape). Returns null while learning, else { score, reasons }.
    observe(f) {
      if (!f || f.dir === 'tx') return null; // only judge traffic the bus delivered to us
      const k = key(f);
      const ts = Number(f.timestamp_ns);
      if (this.firstTs === null) this.firstTs = ts;
      if (this.lastTs === null || ts > this.lastTs) this.lastTs = ts;
      const wasLearning = this.learning;
      const p = this._profile(k);
      const gap = p.lastTs === null ? null : Number(f.timestamp_ns) - p.lastTs;
      const data = f.rtr ? [] : bytesOf(f.data);
      p.n += 1;
      p.lastTs = Number(f.timestamp_ns);
      this.seen += 1;

      if (wasLearning) {
        this._learn(p, f, gap, data);
        return null;
      }
      const reasons = this._score(p, f, gap, data);
      this.scored += 1;
      const score = reasons.reduce((a, r) => a + r.severity, 0);
      if (score > 0) {
        this.flagged += 1;
        this.alerts.push({ gw_seq: f.gw_seq, ch: f.ch, id: f.id, timestamp_ns: f.timestamp_ns, score, reasons });
        if (this.alerts.length > this.opts.maxAlerts) this.alerts.shift();
      }
      return { score, reasons };
    }

    summary() {
      return {
        learning: this.learning,
        learned_frames: Math.min(this.seen, this.opts.learnFrames),
        learn_target: this.opts.learnFrames,
        learned_ms: Math.min(Math.round(this.learnedMs), this.opts.learnMinMs),
        learn_ms_target: this.opts.learnMinMs,
        ids_tracked: this.ids.size,
        scored: this.scored,
        flagged: this.flagged,
        alerts: this.alerts.slice(),
      };
    }
  }

  return { Sentinel, DEFAULTS, _internal: { key, bytesOf } };
});

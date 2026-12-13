(() => {
  'use strict';

  const LAT_LABELS = [
    '<10 us',
    '10-24 us',
    '25-49 us',
    '50-99 us',
    '100-249 us',
    '250-499 us',
    '500-999 us',
    '>=1000 us',
  ];

  const SJA_REG_NAMES = [
    'MOD', 'CMR', 'SR', 'IR', 'IER', 'RES5', 'BTR0', 'BTR1',
    'OCR', 'TEST', 'RESA', 'ALC', 'ECC', 'EWLR', 'RXERR', 'TXERR',
    'FRM', 'ID0', 'ID1', 'ID2/D0', 'ID3/D1', 'D2/D0', 'D3/D1', 'D4/D2',
    'D5/D3', 'D6/D4', 'D7/D5', 'D6', 'D7', 'RMC', 'RBSA', 'CDR',
  ];

  const MOD_BITS = [
    { mask: 0x10, name: 'SM' },
    { mask: 0x08, name: 'AFM' },
    { mask: 0x04, name: 'STM' },
    { mask: 0x02, name: 'LOM' },
    { mask: 0x01, name: 'RM', danger: true },
  ];

  const SR_BITS = [
    { mask: 0x80, name: 'BS', danger: true },
    { mask: 0x40, name: 'ES', danger: true },
    { mask: 0x20, name: 'TS' },
    { mask: 0x10, name: 'RS' },
    { mask: 0x08, name: 'TCS' },
    { mask: 0x04, name: 'TBS' },
    { mask: 0x02, name: 'DOS', danger: true },
    { mask: 0x01, name: 'RBS' },
  ];

  const IER_BITS = [
    { mask: 0x80, name: 'BEI' },
    { mask: 0x40, name: 'ALI' },
    { mask: 0x20, name: 'EPI' },
    { mask: 0x10, name: 'WUI' },
    { mask: 0x08, name: 'DOI' },
    { mask: 0x04, name: 'EI' },
    { mask: 0x02, name: 'TI' },
    { mask: 0x01, name: 'RI' },
  ];

  const state = {
    connected: false,
    status: null,
    regs: null,
    frames: [],
    lastSeq: 0,
    streamPaused: false,
    heldFrames: [],
    pollMs: 500,
    pollTimer: null,
    inFlight: false,
    receipts: [],
    syncedFilterCh: null,
  };

  const $ = (id) => document.getElementById(id);

  function esc(str) {
    return String(str ?? '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;');
  }

  function hex2(n) {
    return (Number(n) & 0xff).toString(16).toUpperCase().padStart(2, '0');
  }

  function formatSpacedHex(hexStr) {
    if (!hexStr) return '';
    return hexStr.replace(/(..)(?=.)/g, '$1 ');
  }

  function formatUptime(ms) {
    const s = Math.floor((ms || 0) / 1000);
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const rem = s % 60;
    if (h > 0) return `${h}h ${m}m ${rem}s`;
    if (m > 0) return `${m}m ${rem}s`;
    return `${rem}s`;
  }

  function formatDelta(currNs, prevNs) {
    if (!prevNs || !currNs || currNs < prevNs) return '--';
    const diffUs = (currNs - prevNs) / 1000;
    if (diffUs < 1000) return `+${Math.round(diffUs)} us`;
    if (diffUs < 1_000_000) return `+${(diffUs / 1000).toFixed(2)} ms`;
    return `+${(diffUs / 1_000_000).toFixed(2)} s`;
  }

  async function apiFetch(path, options = {}) {
    const res = await fetch(path, { cache: 'no-store', ...options });
    let data = null;
    try {
      data = await res.json();
    } catch {
      data = { ok: false, error: `HTTP ${res.status}` };
    }
    return { status: res.status, ok: res.ok, data };
  }

  function updateConnectionUI(mode, title, detail, pillText) {
    const pill = $('conn-pill');
    const banner = $('truth-banner');
    pill.className = `pill ${mode}`;
    $('conn-pill-text').textContent = pillText;
    banner.className = `truth-banner ${mode}`;
    $('truth-title').textContent = title;
    $('truth-detail').textContent = detail;
  }

  function setControlsEnabled(enabled) {
    const ids = [
      'btn-reset-stats',
      'btn-tx-send',
      'btn-flt-apply',
      'btn-test-burst',
      'btn-test-filter',
      'btn-test-invalid',
      'btn-test-busoff',
      'btn-busoff-inject',
      'btn-busoff-recover',
      'btn-regs-refresh',
      'btn-ids-drill',
    ];
    for (const id of ids) {
      const el = $(id);
      if (el) el.disabled = !enabled;
    }
  }

  function syncChannelSelectors(channels) {
    const count = channels.length;
    const selectorIds = ['tx-ch', 'flt-ch', 'lat-ch-select', 'regs-ch-select'];
    for (const sid of selectorIds) {
      const sel = $(sid);
      if (!sel) continue;
      const prev = sel.value;
      if (sel.options.length !== count) {
        sel.innerHTML = '';
        for (const ch of channels) {
          const opt = document.createElement('option');
          opt.value = String(ch.index);
          opt.textContent = ch.path || `/dev/can${ch.index}`;
          sel.appendChild(opt);
        }
        if (channels.some((c) => String(c.index) === prev)) {
          sel.value = prev;
        } else if ((sid === 'flt-ch' || sid === 'lat-ch-select') && count >= 2) {
          sel.value = '1';
        } else {
          sel.value = '0';
        }
      }
    }
  }

  function renderHardwareCards(channels) {
    const grid = $('hw-grid');
    if (grid.contains(document.activeElement) && document.activeElement?.tagName === 'SELECT') {
      return;
    }
    if (!channels || channels.length === 0) {
      grid.innerHTML = `
        <article class="panel">
          <div class="panel-head">
            <h2 class="panel-title">No PCI CAN Channels Connected</h2>
            <span class="badge badge-fail">Offline</span>
          </div>
          <div class="panel-body">
            <p style="margin:0;color:var(--text-dim);">No live <code>/dev/can*</code> devices reported. Start QNX 8.0 with <code>./scripts/run.sh</code> or inspect recorded evidence in <a href="evidence.html">evidence.html</a>.</p>
          </div>
        </article>`;
      return;
    }

    grid.innerHTML = channels
      .map((ch) => {
        const pci = ch.pci || {};
        const cfg = ch.config || {};
        const st = ch.stats || {};
        const stateCls =
          st.state === 'error_active'
            ? 'badge-ok'
            : st.state === 'bus_off'
              ? 'badge-fail'
              : 'badge-warn';

        const bitrates = [125000, 250000, 500000, 1000000];
        const modes = ['normal', 'listen_only', 'self_test'];

        return `
          <article class="panel hw-card" data-ch="${ch.index}">
            <div class="panel-head">
              <div>
                <span class="hw-dev-name">${esc(ch.path)}</span>
                <span class="hw-card-name">${esc(ch.card)} (ch${esc(pci.channel)})</span>
              </div>
              <span class="badge ${stateCls}">${esc(st.state || 'unknown')}</span>
            </div>
            <div class="panel-body hw-card">
              <div class="kv-grid">
                <div class="kv">
                  <span class="kv-label">PCI VID:DID</span>
                  <span class="kv-val">${esc(pci.vid)}:${esc(pci.did)}</span>
                </div>
                <div class="kv">
                  <span class="kv-label">PCI BDF</span>
                  <span class="kv-val">${esc(pci.bdf)}</span>
                </div>
                <div class="kv">
                  <span class="kv-label">BAR Mapping</span>
                  <span class="kv-val">BAR${esc(pci.bar_index)} ${esc(pci.bar_type)} ${esc(pci.bar_addr)}</span>
                </div>
                <div class="kv">
                  <span class="kv-label">BAR Size / Stride</span>
                  <span class="kv-val">${esc(pci.bar_size)}B &middot; ${esc(pci.reg_stride)}B</span>
                </div>
                <div class="kv">
                  <span class="kv-label">IRQ Vector</span>
                  <span class="kv-val">IRQ ${esc(pci.irq)}</span>
                </div>
                <div class="kv">
                  <span class="kv-label">HW SR / ERR</span>
                  <span class="kv-val">${esc(st.hw_sr)} &middot; T:${esc(st.hw_txerr)} R:${esc(st.hw_rxerr)}</span>
                </div>
                <div class="kv">
                  <span class="kv-label">Bit Timing</span>
                  <span class="kv-val">${esc(cfg.btr0)} / ${esc(cfg.btr1)}</span>
                </div>
                ${
                  pci.has_s5920
                    ? `<div class="kv"><span class="kv-label">S5920 INTCSR</span><span class="kv-val">${esc(pci.s5920_intcsr)}</span></div>`
                    : `<div class="kv"><span class="kv-label">TX / RX / IRQs</span><span class="kv-val">${esc(st.tx_frames)} / ${esc(st.rx_frames)} / ${esc(st.irq_count)}</span></div>`
                }
              </div>
              <div class="hw-controls">
                <label class="mono" style="font-size:11px;color:var(--text-dim);">Bitrate
                  <select class="select select-sm js-ch-bitrate" data-ch="${ch.index}">
                    ${bitrates
                      .map(
                        (b) =>
                          `<option value="${b}" ${Number(cfg.bitrate) === b ? 'selected' : ''}>${b / 1000} kbps</option>`,
                      )
                      .join('')}
                  </select>
                </label>
                <label class="mono" style="font-size:11px;color:var(--text-dim);">Mode
                  <select class="select select-sm js-ch-mode" data-ch="${ch.index}">
                    ${modes
                      .map(
                        (m) =>
                          `<option value="${m}" ${cfg.mode === m ? 'selected' : ''}>${m}</option>`,
                      )
                      .join('')}
                  </select>
                </label>
                <span class="mono" style="margin-left:auto;font-size:11px;color:var(--text-muted);">
                  Filter: ${cfg.filter?.enabled ? `ACTIVE (${esc(cfg.filter.code)}/${esc(cfg.filter.mask)})` : 'OPEN'}
                </span>
              </div>
            </div>
          </article>`;
      })
      .join('');

    grid.querySelectorAll('.js-ch-bitrate').forEach((sel) => {
      sel.addEventListener('change', async (e) => {
        const ch = e.target.dataset.ch;
        const br = e.target.value;
        const r = await apiFetch(`/api/config/bitrate?ch=${ch}&bitrate=${br}`, { method: 'POST' });
        addReceipt(`POST /api/config/bitrate (can${ch})`, r.data?.ok, r.data);
        await pollOnce();
      });
    });

    grid.querySelectorAll('.js-ch-mode').forEach((sel) => {
      sel.addEventListener('change', async (e) => {
        const ch = e.target.dataset.ch;
        const mode = e.target.value;
        const r = await apiFetch(`/api/config/mode?ch=${ch}&mode=${encodeURIComponent(mode)}`, { method: 'POST' });
        addReceipt(`POST /api/config/mode (can${ch})`, r.data?.ok, r.data);
        await pollOnce();
      });
    });
  }

  function renderFilterBytes(channelObj) {
    const flt = channelObj?.config?.filter;
    const acr = flt?.acr || ['--', '--', '--', '--'];
    const amr = flt?.amr || ['--', '--', '--', '--'];

    $('acr-cells').innerHTML = acr
      .map((b, i) => `<div class="byte-cell"><small>ACR${i}</small><strong>0x${esc(b)}</strong></div>`)
      .join('');
    $('amr-cells').innerHTML = amr
      .map((b, i) => `<div class="byte-cell"><small>AMR${i}</small><strong>0x${esc(b)}</strong></div>`)
      .join('');

    if (flt && state.syncedFilterCh !== channelObj.index) {
      $('flt-enabled').checked = Boolean(flt.enabled);
      $('flt-eff').checked = Boolean(flt.extended);
      $('flt-single').checked = Boolean(flt.single_mode);
      $('flt-rtr').value = String(flt.rtr_match ?? 0);
      if (flt.enabled) {
        $('flt-code').value = String(flt.code || '0x0').replace(/^0x/i, '');
        $('flt-mask').value = String(flt.mask || '0x0').replace(/^0x/i, '');
      }
      state.syncedFilterCh = channelObj.index;
    }
  }

  function renderLatencyAndCounters(channelObj) {
    const st = channelObj?.stats;
    const lat = st?.isr_latency;

    if (!st || !lat) {
      ['lat-samples', 'lat-min', 'lat-p50', 'lat-p95', 'lat-p99', 'lat-max'].forEach((id) => {
        $(id).textContent = '--';
      });
      $('lat-hist').innerHTML = LAT_LABELS.map(
        (label) => `
        <div class="hist-row">
          <span class="hist-label">${label}</span>
          <div class="hist-track"><div class="hist-bar" style="width:0%"></div></div>
          <span class="hist-count">0</span>
        </div>`,
      ).join('');
      $('counters-strip').innerHTML = '';
      return;
    }

    const hasSamples = Number(lat.samples) > 0;
    $('lat-samples').textContent = String(lat.samples);
    $('lat-min').textContent = hasSamples ? `${lat.min_us} us` : '--';
    $('lat-p50').textContent = hasSamples ? `${lat.p50_us} us` : '--';
    $('lat-p95').textContent = hasSamples ? `${lat.p95_us} us` : '--';
    $('lat-p99').textContent = hasSamples ? `${lat.p99_us} us` : '--';
    $('lat-max').textContent = hasSamples ? `${lat.max_us} us` : '--';

    const buckets = Array.isArray(lat.buckets) ? lat.buckets : [0, 0, 0, 0, 0, 0, 0, 0];
    const maxBucket = Math.max(1, ...buckets.map(Number));

    $('lat-hist').innerHTML = LAT_LABELS.map((label, i) => {
      const count = Number(buckets[i] || 0);
      const pct = count > 0 ? Math.max(2, Math.round((count / maxBucket) * 100)) : 0;
      return `
        <div class="hist-row">
          <span class="hist-label">${label}</span>
          <div class="hist-track" title="${label}: ${count} samples">
            <div class="hist-bar" style="width:${pct}%"></div>
          </div>
          <span class="hist-count">${count}</span>
        </div>`;
    }).join('');

    const counters = [
      ['TX Frames', st.tx_frames],
      ['RX Frames', st.rx_frames],
      ['Total IRQs', st.irq_count],
      ['RX / TX IRQs', `${st.rx_irqs}/${st.tx_irqs}`],
      ['Invalid EINVAL', st.invalid_rejected],
      ['Listen EPERM', st.listen_only_rejected],
      ['BusOff ENETDOWN', st.bus_off_rejected],
      ['Overruns/Drops', `${st.rx_overruns}/${st.rx_ring_drops}`],
      ['BusOff Ev/Rec', `${st.bus_off_events}/${st.bus_off_recoveries}`],
      ['RX Ring Depth', st.rx_queue_depth],
    ];

    $('counters-strip').innerHTML = counters
      .map(
        ([label, val]) => `
        <div class="kv">
          <span class="kv-label">${esc(label)}</span>
          <span class="kv-val">${esc(val)}</span>
        </div>`,
      )
      .join('');
  }

  // IronBus Sentinel (web/ids.js): learned intrusion detection over received frames.
  const sentinel = typeof IronBusSentinel !== 'undefined' ? new IronBusSentinel.Sentinel() : null;

  const IDS_LABELS = { unknown_id: 'Unknown ID', flood: 'Flood', dlc_change: 'Length change', payload: 'Payload drift', counter: 'Counter jump' };

  function renderSentinel() {
    if (!sentinel) return;
    const sum = sentinel.summary();
    $('ids-state').textContent = sum.learning
      ? `learning ${sum.learned_frames}/${sum.learn_target} frames, ${(sum.learned_ms / 1000).toFixed(1)}/${(sum.learn_ms_target / 1000).toFixed(1)} s`
      : 'guarding';
    $('ids-state').className = `badge ${sum.learning ? 'badge-sff' : 'badge-rx'}`;
    $('ids-tracked').textContent = String(sum.ids_tracked);
    $('ids-scored').textContent = String(sum.scored);
    $('ids-flagged').textContent = String(sum.flagged);
    const list = $('ids-alerts');
    if (sum.alerts.length === 0) {
      list.innerHTML = sum.learning
        ? '<li class="empty-row">Learning normal traffic. Keep frames flowing (burst test or composer).</li>'
        : '<li class="empty-row">No alerts. Traffic matches the learned baseline.</li>';
      return;
    }
    list.innerHTML = sum.alerts
      .slice(-40)
      .reverse()
      .map((a) => `<li class="${a.score >= 3 ? 'sev-high' : ''}"><span class="ids-meta">#${esc(a.gw_seq)} · can${esc(a.ch)} · ${esc(a.id)} · score ${esc(a.score)}</span>${a.reasons.map((r) => `<span class="ids-reason"><b class="ids-kind ids-${esc(r.kind)}">${esc(IDS_LABELS[r.kind] || r.kind)}</b>${esc(r.text)}</span>`).join('')}</li>`)
      .join('');
  }

  // Attack drill: transmit on can0 so the frames cross the emulated bus and come back as RX on can1
  // through the real QNX interrupt path. Learns from a short normal pattern first if needed.
  async function runAttackDrill() {
    if (!sentinel) return;
    const send = (id, data) =>
      apiFetch(`/api/tx?${new URLSearchParams({ ch: '0', id, eff: '0', rtr: '0', dlc: String(data.length / 2), data })}`, { method: 'POST' });
    if (sentinel.learning) {
      sentinel.opts.learnFrames = Math.min(sentinel.opts.learnFrames, sentinel.seen + 30);
      sentinel.opts.learnMinMs = 0; // the drill teaches one known ID, so skip the bus-time minimum
      for (let i = 0; i < 30; i++) await send('217', '00CAFE51');
      await pollOnce();
    }
    for (let i = 0; i < 5; i++) await send('666', 'DEADBEEF00000000'); // unknown ID injection
    await send('217', '00CA'); // DLC change on a known ID
    await send('217', '00CAFE00'); // spoofed constant byte
    await pollOnce();
  }

  function flushHeldFrames() {
    if (state.heldFrames.length === 0) return;
    state.frames.push(...state.heldFrames);
    state.heldFrames = [];
    if (state.frames.length > 500) {
      state.frames = state.frames.slice(-500);
    }
    renderFrameStream();
  }

  function renderFrameStream() {
    const tbody = $('stream-tbody');
    const chFilter = $('stream-ch-filter').value;
    const dirFilter = $('stream-dir-filter').value;

    const filtered = state.frames.filter((f) => {
      if (chFilter !== 'all' && String(f.ch) !== chFilter) return false;
      if (dirFilter !== 'all' && f.dir !== dirFilter) return false;
      return true;
    });

    $('stream-count').textContent = `${filtered.length} frame${filtered.length === 1 ? '' : 's'}`;

    if (filtered.length === 0) {
      tbody.innerHTML =
        '<tr><td colspan="8" class="empty-row">No frames matching current filter. Transmit a frame or trigger a burst test.</td></tr>';
      return;
    }

    const view = filtered.slice(-150).reverse();
    tbody.innerHTML = view
      .map((f, idx) => {
        const older = view[idx + 1];
        const delta = formatDelta(f.timestamp_ns, older?.timestamp_ns);
        const dirBadge =
          f.dir === 'tx'
            ? '<span class="badge badge-tx">TX</span>'
            : '<span class="badge badge-rx">RX</span>';
        const fmtBadge = f.eff
          ? '<span class="badge badge-eff">EFF</span>'
          : '<span class="badge badge-sff">SFF</span>';
        const rtrBadge = f.rtr ? ' <span class="badge badge-rtr">RTR</span>' : '';
        const payload = f.rtr
          ? '<span style="color:var(--amber);">&lt;RTR request&gt;</span>'
          : esc(formatSpacedHex(f.data || ''));

        return `
          <tr>
            <td>${esc(f.gw_seq)}</td>
            <td>can${esc(f.ch)}</td>
            <td>${dirBadge}</td>
            <td>${fmtBadge}${rtrBadge}</td>
            <td style="color:var(--cyan);font-weight:700;">${esc(f.id)}</td>
            <td>${esc(f.dlc)}</td>
            <td>${payload}</td>
            <td style="color:var(--text-muted);">${esc(delta)}</td>
          </tr>`;
      })
      .join('');
  }

  function renderBitCard(title, rawHex, value, bits) {
    return `
      <div class="bf-card">
        <div class="bf-head">
          <strong>${esc(title)}</strong>
          <span style="color:var(--cyan);">${esc(rawHex)}</span>
        </div>
        <div class="bf-bits">
          ${bits
            .map((b) => {
              const on = (value & b.mask) !== 0;
              const cls = on ? (b.danger ? 'bit-chip danger' : 'bit-chip on') : 'bit-chip';
              return `<span class="${cls}">${b.name}=${on ? 1 : 0}</span>`;
            })
            .join('')}
        </div>
      </div>`;
  }

  function renderRegisters(regData) {
    const bfGrid = $('bitfield-grid');
    const matrix = $('reg-matrix');

    if (!regData || !regData.ok || !Array.isArray(regData.regs)) {
      bfGrid.innerHTML = '';
      matrix.innerHTML =
        '<div style="grid-column:1/-1;color:var(--text-muted);padding:12px 0;">Connect to QNX 8.0 gateway to inspect live SJA1000 registers.</div>';
      return;
    }

    const r = regData.regs;
    const named = regData.named || {};

    bfGrid.innerHTML = [
      renderBitCard('MOD (0x00)', named.MOD || `0x${hex2(r[0])}`, r[0], MOD_BITS),
      renderBitCard('SR (0x02)', named.SR || `0x${hex2(r[2])}`, r[2], SR_BITS),
      renderBitCard('IER (0x04)', named.IER || `0x${hex2(r[4])}`, r[4], IER_BITS),
      `<div class="bf-card">
         <div class="bf-head"><strong>Timing &amp; Errors</strong><span style="color:var(--cyan);">ch${esc(regData.ch)}</span></div>
         <div class="bf-bits">
           <span class="bit-chip">BTR0=${esc(named.BTR0)}</span>
           <span class="bit-chip">BTR1=${esc(named.BTR1)}</span>
           <span class="bit-chip">OCR=${esc(named.OCR)}</span>
           <span class="bit-chip">CDR=${esc(named.CDR)}</span>
           <span class="bit-chip ${Number(named.RXERR) > 0 ? 'danger' : ''}">RXERR=${esc(named.RXERR)}</span>
           <span class="bit-chip ${Number(named.TXERR) > 0 ? 'danger' : ''}">TXERR=${esc(named.TXERR)}</span>
           <span class="bit-chip">ECC=${esc(named.ECC)}</span>
         </div>
       </div>`,
    ].join('');

    matrix.innerHTML = r
      .map((val, idx) => {
        const isIr = idx === 3;
        return `
          <div class="reg-cell ${isIr ? 'skip' : ''}" title="0x${hex2(idx)} ${SJA_REG_NAMES[idx]}${isIr ? ' (intentionally skipped to preserve hardware IRQs)' : ''}">
            <div class="reg-addr">
              <span>0x${hex2(idx)}</span>
              <span>${SJA_REG_NAMES[idx]}</span>
            </div>
            <div class="reg-val">${isIr ? 'SKIP' : `0x${hex2(val)}`}</div>
          </div>`;
      })
      .join('');
  }

  function addReceipt(title, ok, payload) {
    const ts = new Date().toLocaleTimeString([], { hour12: false });
    state.receipts.unshift({
      ts,
      title,
      ok: Boolean(ok),
      body: typeof payload === 'string' ? payload : JSON.stringify(payload, null, 2),
    });
    if (state.receipts.length > 12) state.receipts.length = 12;

    $('receipt-list').innerHTML = state.receipts
      .map(
        (rec) => `
        <div class="receipt ${rec.ok ? 'pass' : 'fail'}">
          <div class="receipt-head">
            <strong>${esc(rec.title)}</strong>
            <div>
              <span class="mono" style="font-size:11px;color:var(--text-muted);margin-right:6px;">${esc(rec.ts)}</span>
              <span class="badge ${rec.ok ? 'badge-ok' : 'badge-fail'}">${rec.ok ? 'PASS' : 'FAIL'}</span>
            </div>
          </div>
          <div class="receipt-body">${esc(rec.body)}</div>
        </div>`,
      )
      .join('');
  }

  async function fetchRegisters() {
    const ch = $('regs-ch-select').value || '0';
    const r = await apiFetch(`/api/regs?ch=${ch}`);
    if (r.ok && r.data?.ok) {
      state.regs = r.data;
      renderRegisters(r.data);
    }
  }

  async function pollOnce() {
    if (state.inFlight) return;
    state.inFlight = true;
    try {
      const stRes = await apiFetch('/api/status');
      if (!stRes.ok || !stRes.data?.ok) {
        state.connected = false;
        setControlsEnabled(false);
        const detail = stRes.data?.detail || stRes.data?.error || `HTTP ${stRes.status}`;
        updateConnectionUI(
          'offline',
          'QNX 8.0 can_gateway unreachable (offline)',
          `${detail}. No fake or fallback QNX telemetry is displayed. Start QNX with ./scripts/run.sh or view recorded runs in evidence.html.`,
          'GATEWAY OFFLINE',
        );
        renderHardwareCards([]);
        renderLatencyAndCounters(null);
        renderRegisters(null);
        return;
      }

      const data = stRes.data;
      state.connected = true;
      state.status = data;
      setControlsEnabled(true);

      const os = data.os || {};
      const isRealQnx = os.sysname === 'QNX';
      if (isRealQnx) {
        updateConnectionUI(
          'live',
          `Live QNX target: ${os.sysname} ${os.release} (${os.machine}, ${os.cpus} vCPUs)`,
          `Uptime ${formatUptime(data.uptime_ms)} · ${data.channel_count} PCI CAN channel(s) attached via /dev/can* · Talking strictly through can_gateway`,
          `LIVE QNX ${os.release}`,
        );
      } else {
        updateConnectionUI(
          'warn',
          `Connected to non-QNX gateway (${os.sysname || 'unknown'} ${os.release || ''})`,
          `This endpoint is not reporting sysname="QNX". Telemetry below comes from the connected gateway (${data.channel_count} channel(s)).`,
          `NON-QNX (${os.sysname || 'MOCK'})`,
        );
      }

      const channels = Array.isArray(data.channels) ? data.channels : [];
      syncChannelSelectors(channels);
      renderHardwareCards(channels);

      const latChIdx = Number($('lat-ch-select').value || 0);
      renderLatencyAndCounters(channels[latChIdx] || channels[0] || null);

      const fltChIdx = Number($('flt-ch').value || 0);
      renderFilterBytes(channels[fltChIdx] || channels[0] || null);

      // Frames are always fetched so Sentinel keeps guarding; Pause only freezes the stream table.
      const fRes = await apiFetch(`/api/frames?since=${state.lastSeq}&limit=128`);
      if (fRes.ok && fRes.data?.ok) {
        if (typeof fRes.data.latest_seq === 'number') {
          if (fRes.data.latest_seq < state.lastSeq) {
            state.frames = [];
            state.heldFrames = [];
          }
          state.lastSeq = fRes.data.latest_seq;
        }
        if (Array.isArray(fRes.data.frames) && fRes.data.frames.length > 0) {
          for (const fr of fRes.data.frames) sentinel?.observe(fr);
          renderSentinel();
          state.heldFrames.push(...fRes.data.frames);
          if (!state.streamPaused) flushHeldFrames();
          else if (state.heldFrames.length > 500) state.heldFrames = state.heldFrames.slice(-500);
        }
      }

      await fetchRegisters();
    } catch (err) {
      state.connected = false;
      setControlsEnabled(false);
      updateConnectionUI(
        'offline',
        'QNX 8.0 can_gateway unreachable (offline)',
        `Network error: ${err.message}. Open evidence.html for offline judge verification data.`,
        'GATEWAY OFFLINE',
      );
    } finally {
      state.inFlight = false;
    }
  }

  function schedulePolling() {
    if (state.pollTimer) {
      clearTimeout(state.pollTimer);
      state.pollTimer = null;
    }
    if (state.pollMs > 0) {
      const delay = state.connected ? state.pollMs : Math.max(3000, state.pollMs);
      state.pollTimer = setTimeout(async () => {
        await pollOnce();
        schedulePolling();
      }, delay);
    }
  }

  function bindEvents() {
    $('btn-retry').addEventListener('click', () => pollOnce().then(schedulePolling));

    $('poll-interval').addEventListener('change', (e) => {
      state.pollMs = Number(e.target.value);
      if (state.pollMs > 0) {
        pollOnce().then(schedulePolling);
      } else {
        schedulePolling();
      }
    });

    $('btn-reset-stats').addEventListener('click', async () => {
      const r = await apiFetch('/api/reset-stats?ch=all', { method: 'POST' });
      state.frames = [];
      state.heldFrames = [];
      state.lastSeq = 0;
      renderFrameStream();
      addReceipt('POST /api/reset-stats?ch=all', r.data?.ok, r.data);
      await pollOnce();
    });

    $('stream-ch-filter').addEventListener('change', renderFrameStream);
    $('stream-dir-filter').addEventListener('change', renderFrameStream);

    $('btn-stream-pause').addEventListener('click', () => {
      state.streamPaused = !state.streamPaused;
      $('btn-stream-pause').textContent = state.streamPaused ? 'Resume' : 'Pause';
      if (!state.streamPaused) flushHeldFrames();
    });

    $('btn-stream-clear').addEventListener('click', () => {
      state.frames = [];
      state.heldFrames = [];
      renderFrameStream();
    });

    $('lat-ch-select').addEventListener('change', () => {
      const channels = state.status?.channels || [];
      const idx = Number($('lat-ch-select').value || 0);
      renderLatencyAndCounters(channels[idx] || channels[0] || null);
    });

    $('flt-ch').addEventListener('change', () => {
      state.syncedFilterCh = null;
      const channels = state.status?.channels || [];
      const idx = Number($('flt-ch').value || 0);
      renderFilterBytes(channels[idx] || channels[0] || null);
    });

    $('regs-ch-select').addEventListener('change', fetchRegisters);
    $('btn-regs-refresh').addEventListener('click', fetchRegisters);

    // Frame Composer
    $('tx-data').addEventListener('input', () => {
      if (!$('tx-rtr').checked) {
        const clean = $('tx-data').value.replace(/\s+/g, '');
        if (clean.length % 2 === 0) {
          $('tx-dlc').value = String(clean.length / 2);
        }
      }
    });

    document.querySelectorAll('[data-tx-preset]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const kind = btn.dataset.txPreset;
        if (kind === 'sff') {
          $('tx-id').value = '123';
          $('tx-data').value = 'DEADBEEF01020304';
          $('tx-dlc').value = '8';
          $('tx-eff').checked = false;
          $('tx-rtr').checked = false;
        } else if (kind === 'eff') {
          $('tx-id').value = '18DAF110';
          $('tx-data').value = '02010D00';
          $('tx-dlc').value = '4';
          $('tx-eff').checked = true;
          $('tx-rtr').checked = false;
        } else if (kind === 'rtr') {
          $('tx-id').value = '3A5';
          $('tx-data').value = '';
          $('tx-dlc').value = '4';
          $('tx-eff').checked = false;
          $('tx-rtr').checked = true;
        } else if (kind === 'bad-dlc') {
          $('tx-id').value = '100';
          $('tx-data').value = '0102';
          $('tx-dlc').value = '9';
          $('tx-eff').checked = false;
          $('tx-rtr').checked = false;
        }
      });
    });

    $('btn-ids-reset').addEventListener('click', () => {
      sentinel?.reset();
      renderSentinel();
    });
    $('btn-ids-drill').addEventListener('click', () => runAttackDrill());

    $('tx-form').addEventListener('submit', async (e) => {
      e.preventDefault();
      const ch = $('tx-ch').value;
      const id = $('tx-id').value.trim().replace(/^0x/i, '');
      const data = $('tx-data').value.replace(/\s+/g, '');
      const dlc = $('tx-dlc').value;
      const eff = $('tx-eff').checked ? 1 : 0;
      const rtr = $('tx-rtr').checked ? 1 : 0;

      const qs = new URLSearchParams({ ch, id, eff: String(eff), rtr: String(rtr), dlc: String(dlc) });
      if (!rtr && data) qs.set('data', data);

      const r = await apiFetch(`/api/tx?${qs.toString()}`, { method: 'POST' });
      const fb = $('tx-feedback');
      if (r.ok && r.data?.ok) {
        fb.className = 'feedback-line ok';
        fb.textContent = `TX OK on /dev/can${ch}: ID=${r.data.id} DLC=${r.data.dlc} ${r.data.eff ? 'EFF' : 'SFF'}${r.data.rtr ? ' RTR' : ''}`;
      } else {
        fb.className = 'feedback-line err';
        fb.textContent = `Driver refused TX (errno=${r.data?.errno ?? '?'}): ${r.data?.error || 'error'} (${r.data?.detail || ''})`;
      }
      await pollOnce();
    });

    // Hardware Acceptance Filter
    document.querySelectorAll('[data-flt-preset]').forEach((btn) => {
      btn.addEventListener('click', () => {
        const kind = btn.dataset.fltPreset;
        if (kind === 'open') {
          $('flt-enabled').checked = false;
          $('flt-eff').checked = false;
          $('flt-single').checked = true;
          $('flt-code').value = '0';
          $('flt-mask').value = '0';
          $('flt-rtr').value = '0';
        } else if (kind === 'range120') {
          $('flt-enabled').checked = true;
          $('flt-eff').checked = false;
          $('flt-single').checked = true;
          $('flt-code').value = '120';
          $('flt-mask').value = '7F0';
          $('flt-rtr').value = '0';
        } else if (kind === 'exact123') {
          $('flt-enabled').checked = true;
          $('flt-eff').checked = false;
          $('flt-single').checked = true;
          $('flt-code').value = '123';
          $('flt-mask').value = '7FF';
          $('flt-rtr').value = '0';
        }
      });
    });

    $('filter-form').addEventListener('submit', async (e) => {
      e.preventDefault();
      const ch = $('flt-ch').value;
      const qs = new URLSearchParams({
        ch,
        enabled: $('flt-enabled').checked ? '1' : '0',
        eff: $('flt-eff').checked ? '1' : '0',
        single: $('flt-single').checked ? '1' : '0',
        rtr: $('flt-rtr').value,
        code: $('flt-code').value.trim().replace(/^0x/i, '') || '0',
        mask: $('flt-mask').value.trim().replace(/^0x/i, '') || '0',
      });
      const r = await apiFetch(`/api/config/filter?${qs.toString()}`, { method: 'POST' });
      const fb = $('flt-feedback');
      if (r.ok && r.data?.ok) {
        fb.className = 'feedback-line ok';
        fb.textContent = `Programmed /dev/can${ch}: ${r.data.enabled ? `ACTIVE code=${r.data.code} mask=${r.data.mask}` : 'OPEN'} · ACR=${r.data.acr.join(' ')} · AMR=${r.data.amr.join(' ')}`;
        $('acr-cells').innerHTML = r.data.acr
          .map((b, i) => `<div class="byte-cell"><small>ACR${i}</small><strong>0x${esc(b)}</strong></div>`)
          .join('');
        $('amr-cells').innerHTML = r.data.amr
          .map((b, i) => `<div class="byte-cell"><small>AMR${i}</small><strong>0x${esc(b)}</strong></div>`)
          .join('');
      } else {
        fb.className = 'feedback-line err';
        fb.textContent = `Filter rejected (errno=${r.data?.errno ?? '?'}): ${r.data?.error || 'error'}`;
      }
      await pollOnce();
    });

    // Verification & Fault Triggers
    async function runAction(label, url) {
      const r = await apiFetch(url, { method: 'POST' });
      addReceipt(label, r.ok && r.data?.ok, r.data);
      await pollOnce();
    }

    $('btn-test-burst').addEventListener('click', () =>
      runAction('Burst IRQ Roundtrip (50 frames)', '/api/test/burst?count=50&id=200'),
    );
    $('btn-test-filter').addEventListener('click', () =>
      runAction('Hardware Acceptance Filter Test', '/api/test/filter'),
    );
    $('btn-test-invalid').addEventListener('click', () =>
      runAction('Driver Boundary EINVAL Rejection Test', '/api/test/invalid'),
    );
    $('btn-test-busoff').addEventListener('click', () =>
      runAction('Bus-Off Inject + ENETDOWN + Recovery Test', '/api/test/busoff'),
    );
    $('btn-busoff-inject').addEventListener('click', () =>
      runAction('Inject Bus-Off (/dev/can0)', '/api/busoff?ch=0&action=inject'),
    );
    $('btn-busoff-recover').addEventListener('click', () =>
      runAction('Recover Bus-Off (/dev/can0)', '/api/busoff?ch=0&action=recover'),
    );
  }

  bindEvents();
  setControlsEnabled(false);
  renderLatencyAndCounters(null);
  pollOnce().then(schedulePolling);
})();

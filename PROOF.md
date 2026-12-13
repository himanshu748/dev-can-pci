# Judge proof

A QNX OS 8.0 PCI CAN driver for stock QEMU's SJA1000 cards, plus a learned CAN intrusion detector in the analyzer.

[QNX demo (1:02)](https://youtu.be/pHiZ1Pk3DxY) · [Walkthrough with Sentinel (1:56)](docs/media/ironbus-walkthrough.mp4) · [Driver codelab](docs/codelab-qnx-pci-driver.md)

| Claim | Evidence | How to verify |
| --- | --- | --- |
| The driver runs on QNX OS 8.0.0 and passes all 7 live checks on both stock QEMU card types. | [`evidence/run-2026-12-08.json`](evidence/run-2026-12-08.json) (MIOe-3680) · [`evidence/run-2026-12-08-kvaser.json`](evidence/run-2026-12-08-kvaser.json) (two Kvaser PCICANx) · [boot consoles](evidence/README.md) | Check `os.sysname` `QNX`, `os.release` `8.0.0`, `all_passed: true`, and the 7 `checks`. Both runs had 100/100 burst frames with 0 lost. Bus-Off recovery took 63 µs (MIOe) and 66 µs (Kvaser). |
| Interrupts reach a `SCHED_FIFO` service thread through `InterruptAttachEvent()` pulses. | [`qnx/dev_can_pci.c`](qnx/dev_can_pci.c) · MIOe `test_burst.rx_isr_latency` | 102 IRQ samples in the MIOe capture: p50 83 µs, p99 358 µs. The Kvaser capture recorded 0 latency samples, so quote MIOe only. |
| The 2026-12-05 capture is still embedded in the offline report. | [`web/evidence.html`](web/evidence.html) · [`evidence/run-2026-12-05.json`](evidence/run-2026-12-05.json) | `node scripts/test-web.mjs` fails if the JSON and the embedded block diverge. |
| IronBus Sentinel flags injected, flooded, spoofed and fuzzed frames without labels or a cloud service. | [`web/ids.js`](web/ids.js) · [`evidence/ids-scorecard.json`](evidence/ids-scorecard.json) | `node scripts/test-ids.mjs`: 85/85 attack frames caught, 0 false alarms on 1,259 clean frames. |
| A reader can rebuild the driver step by step (Best Codelab / Tutorial). | [`docs/codelab-qnx-pci-driver.md`](docs/codelab-qnx-pci-driver.md) | 8 steps from booting stock QEMU with a PCI CAN card to verifying filters and Bus-Off on QNX 8.0. |

**Host checks (no SDK):** `make -C qnx test && node scripts/test-web.mjs && node scripts/test-ids.mjs`, which also run in CI.

**Limits.** The 2026-12-08 captures ran under QEMU software emulation without KVM, so timings are emulator measurements, not hardware benchmarks. So far Sentinel and the attack drill have run against the synthetic demo gateway and seeded test bus, not on a QNX guest. The walkthrough labels those clips `NON-QNX (DEMO)`.

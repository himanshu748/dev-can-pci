# Archived QNX 8.0 capture

`run-2026-12-05.json` is the `scripts/verify-qnx.sh` capture taken on 2026-12-05 (captured_utc `2026-12-05T16:24:31Z`) on a QNX OS 8.0.0 `x86pc` guest in stock QEMU 10.0.13 (`pc-i440fx-6.2`, `mioe3680_pci`). It reports `all_passed: true` with 7/7 checks.

Provenance: the original file was embedded into `web/evidence.html` by `scripts/embed-evidence.mjs` in commit 24ead7a (PR #1). This JSON file is that embedded block extracted verbatim, so reviewers can read it without a browser. `node scripts/test-web.mjs` fails if the two ever diverge.

Scope: one run on an emulated guest. It covers the MIOe-3680 card only and predates the 2026-12-06 verifier changes in PR #2. Timings are emulator measurements, not hardware benchmarks.

To add a new capture, run `./scripts/verify-qnx.sh evidence/run-<date>.json` against a freshly booted guest; the verifier refuses to overwrite an existing path.

## 2026-12-08 captures (current verifier)

| File | Card | Result |
|---|---|---|
| `run-2026-12-08.json` + `console-2026-12-08-mioe3680.txt` | `mioe3680_pci` (dual port) | `all_passed: true`, 7/7, captured_utc `2026-12-08T05:11:50Z` |
| `run-2026-12-08-kvaser.json` + `console-2026-12-08-kvaser.txt` | two `kvaser_pci` cards | `all_passed: true`, 7/7, captured_utc `2026-12-08T05:13:25Z` |

Both were produced by `./scripts/build-image.sh`, `QEMU_MACHINE=pc-i440fx-6.2 ./scripts/run.sh` and `./scripts/verify-qnx.sh` from commit `5bbd0d7` on a QNX OS 8.0.0 `x86pc` guest (SDP 8.0.0 installed with QNX Software Center, `qcc -Vgcc_ntox86_64`), in QEMU 10.0.13 without KVM (the host's nested KVM failed at vCPU creation), so the guest ran under software emulation with `-cpu max`. Timings are emulator measurements, not hardware benchmarks. The Kvaser capture shows `rx_irq_count` 102 but 0 samples in `rx_isr_latency`; MIOe is the reference for latency. These files are standalone and are not embedded in `web/evidence.html`, which still embeds the 2026-12-05 capture.

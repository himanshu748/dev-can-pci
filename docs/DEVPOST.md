# IronBus Devpost Submission Draft

**Tagline:** A register-level QNX OS 8.0 PCI CAN hardware driver (`dev-can-pci`) and `/dev/can*` resource manager for stock QEMU's built-in SJA1000 PCI cards, with zero physical boards and zero QEMU patches.

**Primary Category:** Low-level Software

**Bonus Prizes:** Best Use of QNX-specific Technologies, Best Codelab / Tutorial. Use the [codelab URL](https://github.com/himanshu748/dev-can-pci/blob/main/docs/codelab-qnx-pci-driver.md) in the designated submission field.

---

## Inspiration

Embedded and automotive developers learning or prototyping on QNX OS 8.0 in QEMU usually hit a wall when they want real hardware I/O. Without a physical CAN interface card, teams either stub CAN frames in user space over sockets or stay on `/dev/hello`-style sample resource managers, never exercising `pci-server` discovery, BAR I/O mapping, `InterruptAttachEvent()`, or controller acceptance filters and Bus-Off states.

Stock `qemu-system-x86_64` already emulates real Philips/NXP SJA1000 PeliCAN PCI controllers (`mioe3680_pci` and `kvaser_pci`) connected over a virtual CAN bus. **IronBus** (`dev-can-pci`) puts a real QNX 8.0 PCI driver on top of that stock emulated silicon so anyone with QNX Everywhere and QEMU can build, trace, and test a real hardware CAN stack locally.

## What it does

IronBus (`dev-can-pci`) ships a complete hardware-driver stack for QNX OS 8.0 x86_64:

1. **QNX 8.0 PCI CAN Driver (`dev-can-pci`):** Discovers Advantech MIOe-3680 (`0x13FE:0xC302`, dual SJA1000 channels) and Kvaser PCICANx (`0x10E8:0x8406`, S5920 bridge + SJA1000) cards through `<pci/pci.h>`, maps their PCI I/O or MMIO BARs, attaches PCI INTx interrupts via `InterruptAttachEvent()`, and publishes `/dev/can0` and `/dev/can1`.
2. **POSIX + `devctl()` Control Plane (`qnx/can_abi.h`):** Supports standard 11-bit (SFF), extended 29-bit (EFF), and Remote Transmission Request (RTR) frames over `read()`/`write()` with `CLOCK_MONOTONIC` timestamps, `poll()`/`select()` notifications, and 12 `DCMD_CAN_*` commands for bitrate (`125k`/`250k`/`500k`/`1M` bps), SJA1000 hardware acceptance filtering (`ACR0..3`/`AMR0..3`), operating modes (`normal`, `listen_only`, `self_test`), non-destructive register snapshots, ISR wake latency percentiles, and Bus-Off inject/recovery.
3. **Strict Boundary Enforcement:** Rejects malformed frames (`dlc > 8`, out-of-range SFF/EFF IDs, invalid flags) and unsupported bitrates with `EINVAL`, rejects TX in `listen_only` mode with `EPERM`, and rejects TX in `CAN_STATE_BUS_OFF` with `ENETDOWN`, tracking every refusal in per-channel driver stats.
4. **CLI Tools & Telemetry Bridge (`cansend`, `candump`, `canstat`, `can_gateway`):** Every tool runs in its own QNX process and talks strictly through `/dev/can0` and `/dev/can1`.
5. **Live Web Analyzer, Offline Evidence Viewer, and Codelab:** A zero-dependency Node.js web analyzer (`web/index.html`, `http://127.0.0.1:3000`) proxies to `can_gateway` for live frame streaming, ISR wake latency histograms, hardware acceptance filter programming, and non-destructive SJA1000 register inspection. `scripts/verify-qnx.sh` captures a 7-check `run.json` that `scripts/embed-evidence.mjs` bundles into a standalone `file://`-readable `web/evidence.html`. The companion codelab (`docs/codelab-qnx-pci-driver.md`) walks through every layer of writing a QNX 8.0 PCI hardware driver in QEMU.

## Intrusion detection on top of the driver

A driver that delivers frames is table stakes; knowing which frames should not be there is what a vehicle actually needs. IronBus Sentinel is an unsupervised detector in the web analyzer that learns normal traffic per identifier (period, DLCs, byte envelope, rolling counters) and scores every frame received through `/dev/can*`. It explains each alert, for example "byte 3 of ID 0x217 was always 0x51, now 0x00". On a seeded synthetic bus it caught all 85 injected, flooded, spoofed and fuzzed frames with zero false alarms on 1,259 clean frames, and the **Run Attack Drill** button is built to send the same kinds of attack through the driver on a QNX guest. Sentinel and the drill have so far run against the mock gateway and those tests, not yet on a QNX guest.

## How we built it

During the November 2–December 15, 2026 submission period, the [November 30 implementation](https://github.com/himanshu748/dev-can-pci/commit/c4d1889) added the PCI driver, SJA1000 core, web analyzer, codelab, and host emulator. The [December 5 capture](https://github.com/himanshu748/dev-can-pci/commit/24ead7a) records the MIOe-3680 run on QNX 8.0.

- **Portable SJA1000 PeliCAN Core (`qnx/sja1000.c`, `qnx/can_ring.c`):** Isolates register sequencing, 16 MHz BTR0/BTR1 timing tables, SJA1000 single/dual acceptance filter bit-packing, 512-frame RX ring buffering, and 1,024-sample / 8-bucket ISR latency statistics behind a 2-function `read_reg`/`write_reg` hardware ops interface.
- **Native QNX OS 8.0 Driver Shim (`qnx/dev_can_pci.c`):** Wires the portable core to `<pci/pci.h>` (`-lpci`), `ThreadCtl(_NTO_TCTL_IO_LEVEL, ...)`, `mmap_device_io()`/`mmap_device_memory()`, `<hw/inout.h>` (`in8`/`out8`/`in32`/`out32`), `InterruptAttachEvent()` (`SIGEV_PULSE` to a `SCHED_FIFO` priority-55 Interrupt Service Thread + `InterruptUnmask()`), and `resmgr_attach()`/`iofunc_*`.
- **Host SJA1000 Hardware Emulator (`qnx/test/sja1000_emu.c`, `qnx/test/test_pcican.c`):** Models dual MIOe-3680 stride-4 register banks, Kvaser S5920 bit-13 IRQ gating, and QEMU's `SJA_RMC == 0xFF` behavior so 8 end-to-end register tests run in seconds on macOS, Linux, and GitHub Actions (`make -C qnx test`, compiled with `-Wall -Wextra -Werror` under both `cc` and `clang`).
- **QNX Image & Stock QEMU Scripts (`scripts/build-image.sh`, `scripts/run.sh`, `scripts/verify-qnx.sh`):** Cross-compiles all 5 QNX binaries with `qcc -Vgcc_ntox86_64`, packs them with `mkqnximage --type=qemu --arch=x86_64`, starts `pci-server --aspace-enable`, and boots stock `qemu-system-x86_64` with `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0`.

## Evidence of the QNX connection

- **QNX Version, Target, and Toolchain:** QNX OS 8.0 (`QNX SDP 8.0`), target `x86_64` in stock `qemu-system-x86_64`, compiled with `qcc -Vgcc_ntox86_64` (`-lpci`, `-lsocket`) and packaged with `mkqnximage`.
- **Native QNX 8.0 APIs Exercised in `qnx/dev_can_pci.c`:** `pci_device_find()`, `pci_device_attach()` with `pci_attachFlags_EXCLUSIVE_OWNER`, `pci_device_read_ba()`, `pci_device_read_irq()`, `pci_device_read_cmd()`, `pci_device_write_cmd()`, `ThreadCtl(_NTO_TCTL_IO_LEVEL, ...)`, `mmap_device_io()`, `mmap_device_memory()`, `InterruptAttachEvent()`, `SIGEV_PULSE_INIT()`, `ChannelCreate(_NTO_CHF_PRIVATE)`, `ConnectAttach()`, `MsgReceivePulse()`, `InterruptUnmask()`, `resmgr_attach()`, `iofunc_*`, `iofunc_notify_trigger()`, `MsgReply()`, and `devctl()`.
- **Verification:** The [host suites](../README.md#quick-host-verification-macos--linux-no-qnx-sdp-needed) exercise the portable driver core, web proxy, and verifier against test doubles. The current verifier passed **7/7** on fresh QNX OS 8.0.0 `x86pc` guests on 2026-12-08, run in QEMU 10.0.13 (`pc-i440fx-6.2`) under software emulation: once with a MIOe-3680 ([`evidence/run-2026-12-08.json`](../evidence/run-2026-12-08.json): 100/100 burst frames, IRQ wake p50 83 µs / p99 358 µs over 102 samples, Bus-Off recovery 63 µs) and once with two Kvaser PCICANx cards ([`evidence/run-2026-12-08-kvaser.json`](../evidence/run-2026-12-08-kvaser.json): 100/100 frames, Bus-Off recovery 66 µs). The earlier 2026-12-05 MIOe capture ([`evidence/run-2026-12-05.json`](../evidence/run-2026-12-05.json), also 7/7) is the one embedded in `web/evidence.html`. These are emulator measurements, not hardware benchmarks.

## Build and run (QNX version, target, toolchain)

- **QNX version:** QNX SDP 8.0 / QNX OS 8.0.0 (`x86pc`), free QNX Everywhere non-commercial licence.
- **Target:** x86_64 guest in stock `qemu-system-x86_64` (capture used QEMU 10.0.13, machine `pc-i440fx-6.2`) with `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0`.
- **Toolchain:** `qcc -Vgcc_ntox86_64` (`-lpci`, `-lsocket`), `mkqnximage --type=qemu --arch=x86_64`; host tests need a C11 compiler and Node.js 18+.

```sh
source ~/qnx800/qnxsdp-env.sh
./scripts/build-image.sh
QEMU_MACHINE=pc-i440fx-6.2 ./scripts/run.sh
./scripts/verify-qnx.sh evidence/run-$(date +%F).json   # from a second terminal, fresh boot
make -C qnx test && node scripts/test-web.mjs           # host checks, no SDK needed
```

## Why QNX

The driver is a user-space resource manager, so a driver fault ends one process rather than the OS. `InterruptAttachEvent()` turns the PCI interrupt into a pulse for a `SCHED_FIFO` priority-55 thread, so the receive path runs at a priority the integrator chooses. Every client uses only POSIX calls and `devctl()` on `/dev/can*`. Latencies in the capture come from an emulated guest and are not hardware real-time measurements.

## New during the submission period

The repository was created on 2026-11-30 and all of its code was written during the November 2 to December 15, 2026 submission period.

## AI assistance

AI coding tools assisted development: most commits came from Devin (Cognition) sessions (`devin/*` branches in the history), reviewed and merged by the author. At runtime, IronBus Sentinel (learned anomaly detection) runs in the analyzer; the driver itself runs no learned model.

## Judge evidence

| [Equally weighted criterion](https://qnx.devpost.com/rules) | What to review |
| --- | --- |
| Technological Implementation | [`dev_can_pci.c`](../qnx/dev_can_pci.c) discovers PCI devices, maps BARs, handles IRQ pulses, and publishes `/dev/can*`. The 2026-12-08 captures passed 7/7 on both stock QEMU cards (MIOe-3680 and Kvaser PCICANx) with the current verifier. |
| Design | The CLI, Node analyzer, offline evidence viewer, and [driver codelab](codelab-qnx-pci-driver.md) let reviewers move from a received frame to its register and driver path. |
| Potential Impact | Teams learning or developing QNX CAN drivers can exercise PCI discovery, receive filtering, and Bus-Off recovery in stock QEMU before acquiring hardware. Emulator timings are not hardware benchmarks. |
| Innovation & AI Creativity | IronBus Sentinel learns each CAN ID's period, DLCs, byte envelope and rolling counters from received traffic, then flags injection, floods, spoofing and fuzzing with plain-language reasons: 85/85 attack frames caught and 0 false alarms on 1,259 clean frames in the seeded test bus ([scorecard](https://github.com/himanshu748/dev-can-pci/blob/main/evidence/ids-scorecard.json)). The attack drill is built to send them through the QNX driver; it has run against the mock gateway so far. |

| Artifact | What it verifies | Scope / Status |
|---|---|---|
| `make -C qnx test` (`qnx/test/test_pcican.c`) | Bitrate validation, boundary `EINVAL` rejections, dual MIOe-3680 SFF/EFF/RTR round-trip (stride 4), SJA1000 SFF/EFF acceptance filters, Kvaser S5920 bit-13 IRQ gating, listen-only `EPERM` + Bus-Off `ENETDOWN` recovery, RX ring overflow + latency percentiles, non-destructive register dump (`SJA_IR` untouched). | **Verified** on host (8/8 passing) and in `.github/workflows/ci.yml` (`cc` + `clang`, `-Wall -Wextra -Werror`). |
| `node scripts/test-ids.mjs` | IronBus Sentinel against a seeded synthetic bus: injection, flood, spoof, fuzz, a slow ECU first seen late, and a non-counter byte drift. | **Verified** on host and in CI: 85/85 attack frames, 0 false alarms on 1,259 clean frames ([scorecard](../evidence/ids-scorecard.json)). |
| `node scripts/test-web.mjs` | Static serving, `.mjs`/traversal protection, `/api/*` proxy, HTTP 400 `EINVAL` passthrough, offline HTTP 502 handling, `web/evidence.html` JS validity, and `scripts/embed-evidence.mjs` round-trip. | **Verified** on host and in `.github/workflows/ci.yml`. |
| `docs/codelab-qnx-pci-driver.md` | Standalone 8-step tutorial covering stock QEMU PCI CAN hardware, `pci-tool`, `<pci/pci.h>`, BAR mapping, `InterruptAttachEvent` + `SCHED_FIFO` IST, `resmgr_attach`, host testing, and live verification. | **Verified** against exact driver source and ABI. |
| `web/evidence.html` + `run.json` | Live QNX OS 8.0 `uname`, PCI `0x13FE:0xC302` BAR/IRQ discovery, SFF/EFF/RTR transfer, hardware acceptance filter drops, 4 `EINVAL` rejections, 100-frame burst IRQ round-trip with wake latency percentiles, and Bus-Off `ENETDOWN` refusal + recovery. | **Verified live 7/7 on 2026-12-05** with QNX SDP 8.0 on Linux x86_64; `web/evidence.html` embeds the immutable capture. |
| `evidence/run-2026-12-08.json`, `evidence/run-2026-12-08-kvaser.json` | The same 7 checks with the hardened verifier (PR #2) on fresh guests, one per stock QEMU card type, with the serial boot consoles alongside. | **Verified live 7/7 on 2026-12-08** for both MIOe-3680 and Kvaser PCICANx (software emulation, no KVM). |

## Challenges

Every real hardware catch below was verified directly against upstream QEMU `hw/net/can/` source and built into both `qnx/dev_can_pci.c` and the host emulator:

- **QEMU QOM `canbus0` naming collision:** `mioe3680_pci` declares QOM link properties named `canbus0` and `canbus1`. Naming the bus object `-object can-bus,id=canbus0` collides with that namespace in QEMU, so `scripts/run.sh` uses `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0`.
- **Card-specific register stride:** `mioe3680_pci` maps SJA1000 registers at a 4-byte stride (`addr >> 2` in QEMU's `can_mioe3680_pci.c`), while `kvaser_pci` uses a 1-byte stride. Parameterizing `reg_stride` in the channel hardware callback supports both cards cleanly.
- **Kvaser S5920 bridge interrupt gate:** Enabling `SJA_IER` on `kvaser_pci` alone delivers zero PCI interrupts because the AMCC S5920 PCI bridge on BAR0 masks add-on interrupts by default. The driver explicitly sets bit 13 (`S5920_INTCSR_ADDON_INT_EN = 0x2000`) in `BAR0 + 0x38`.
- **QEMU `SJA_RMC` returning `0xFF`:** Upstream `can_sja1000.c` does not implement reads on the RX Message Counter register (`SJA_RMC`, `0x1D`) and returns `0xFF`. Draining the RX FIFO by looping on `SJA_SR & SJA_SR_RBS` (`0x01`) and issuing `SJA_CMR = SJA_CMR_RRB` (`0x04`) works reliably on both QEMU and physical SJA1000 silicon.
- **SJA1000 Single Filter Mode (`AFM=1`) payload masking:** For 11-bit SFF frames in Single Filter Mode, `ACR2..3`/`AMR2..3` filter `data[0]` and `data[1]`. Setting `AMR2 = 0xFF` and `AMR3 = 0xFF` ensures ID-only SFF filtering accepts all payloads.
- **Destructive `SJA_IR` reads:** Reading `SJA_IR` (`0x03`) clears latched hardware interrupt flags. `DCMD_CAN_GET_REGS` deliberately skips `0x03` so diagnostic dumps never swallow an interrupt.
- **Shared level-triggered PCI INTx:** On `mioe3680_pci`, both SJA1000 chips share one PCI INTx line. The `SCHED_FIFO` IST drains both channels' `SJA_IR` and RX FIFOs before calling `InterruptUnmask()` to prevent interrupt storms.

- **QEMU SFF acceptance-mask erratum (fixed in QEMU 9):** QEMU 8 and older decode the second SFF acceptance-mask byte with `amr[1] << 5` instead of the hardware-correct `amr[1] >> 5`, making even exact-ID filters impossible to express correctly. IronBus keeps the datasheet-correct register encoding and uses QEMU 10.0.13 for live filtering proof.
- **QEMU RTR RX FIFO length erratum through 10.2:** Release branches through QEMU 10.2 store RTR payload bytes in the SJA1000 RX FIFO but release only header bytes, skewing `rxbuf_start` relative to `rx_ptr`. Upstream master now fixes the store length; `scripts/verify-qnx.sh` intentionally runs the RTR proof last so this emulator erratum cannot contaminate filter/burst evidence.
- **QEMU 10 default-machine compatibility:** QEMU 10 booted QNX but the forwarded guest gateway did not answer on the default `pc-i440fx-10.0` machine. The same stock QEMU 10 build works with the versioned stock `pc-i440fx-6.2` machine type, now exposed as `QEMU_MACHINE` in `scripts/run.sh`.

## Accomplishments

- Built a real register-level QNX OS 8.0 PCI hardware driver, resource manager, CLI suite, HTTP telemetry bridge, web analyzer, offline evidence viewer, and 8-step codelab with zero external runtime dependencies and zero QEMU patches.
- Separated hardware-independent SJA1000 PeliCAN register logic from QNX PCI/IRQ plumbing so contributors can verify every register quirk and refusal path in milliseconds via `make -C qnx test` before booting QNX.
- Enforced honest evidence separation and then completed the real capture: the web UI shows an explicit offline banner rather than fake numbers, while `web/evidence.html` now embeds the verified live QNX 8.0 `run.json`.

## What's next

- Add optional CAN-FD PCI controller support (`ctucanfd_pci` in stock QEMU) alongside SJA1000 PeliCAN.
- Add SocketCAN-style replay/pcap import to `cansend` and the web analyzer.

## Built with

`c` `qnx` `qnx-8.0` `pci` `can-bus` `sja1000` `qemu` `device-driver` `resource-manager` `embedded` `nodejs`

## Links

- **Public Repository:** https://github.com/himanshu748/dev-can-pci
- **Judge proof:** https://github.com/himanshu748/dev-can-pci/blob/main/PROOF.md
- **Codelab:** https://github.com/himanshu748/dev-can-pci/blob/main/docs/codelab-qnx-pci-driver.md
- **Offline Evidence Report:** https://github.com/himanshu748/dev-can-pci/blob/main/web/evidence.html (Verified live QNX 8.0 capture, 7/7 checks)
- **Demo Video (YouTube, 1:02):** https://youtu.be/pHiZ1Pk3DxY
- **Walkthrough with Sentinel (YouTube, 1:56, Devpost video):** https://youtu.be/HF94hHdYMKw
- **Live showcase:** https://himanshu748.github.io/dev-can-pci/
- **Codelab PR to qnx/codelabs:** https://github.com/qnx/codelabs/pull/145
- **Release v1.0.0:** https://github.com/himanshu748/dev-can-pci/releases/tag/v1.0.0

## Walkthrough chapters (`docs/media/ironbus-walkthrough.mp4`, 1:56)

| Time | What is shown |
|---|---|
| 0:00 - 0:20 | IronBus title, then how a frame reaches a program on QNX 8.0: `pci-server`, BAR mapping, IRQ pulse to the `SCHED_FIFO` 55 thread, `/dev/can*`. |
| 0:20 - 0:30 | Real serial boot log of the QNX OS 8.0.0 guest for the 2026-12-08 run. |
| 0:30 - 1:00 | `verify-qnx.sh` capture in the offline evidence viewer: 7/7 checks, filter drops, burst IRQ latency, `EINVAL` refusals, `ENETDOWN` during Bus-Off and the 63 µs recovery. |
| 1:00 - 1:08 | Summary of what both 2026-12-08 QNX guests reported (MIOe-3680 and Kvaser, 7/7 each). |
| 1:08 - 1:40 | IronBus Sentinel in the analyzer on the synthetic demo bus, labelled `NON-QNX (DEMO)`: learning, guarding, then the attack drill with each alert explained. |
| 1:40 - 1:56 | Seeded-bus scorecard from CI (85/85 caught, 0 false alarms on 1,259 clean frames) and links. |

## Video chapters (YouTube demo, 1:02)

| Time | What is shown |
|---|---|
| 0:00 - 0:12 | Live terminal evidence of QNX OS 8.0.0 `x86pc`, two `/dev/can*` channels, `mioe3680_pci` `0x13FE:0xC302`, BAR0/BAR1, and IRQ assignment. |
| 0:12 - 0:35 | Fresh `./scripts/verify-qnx.sh /tmp/ironbus-video-run.json` execution with all seven checks passing. |
| 0:35 - 0:46 | Exact result summary: acceptance filter `0x123`/`0x12A` passed and two frames dropped; burst 100/100 with zero loss; malformed-input rejection; Bus-Off recovery. |
| 0:46 - 1:02 | Offline `web/evidence.html` report showing the embedded immutable capture, PCI/BAR/IRQ table, filter proof, IRQ latency evidence, and all 7/7 checks. |

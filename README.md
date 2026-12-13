# IronBus (`dev-can-pci`)

[![CI](https://github.com/himanshu748/dev-can-pci/actions/workflows/ci.yml/badge.svg)](https://github.com/himanshu748/dev-can-pci/actions/workflows/ci.yml)

**IronBus** is a QNX OS 8.0 PCI CAN driver for stock QEMU. A QNX interrupt pulse wakes a priority-scheduled thread to drain the emulated SJA1000 receive FIFO promptly. Applications get a familiar `/dev/can*` interface; developers can trace frames from PCI registers to user space without a physical board or QEMU patches, and a learned intrusion detector (IronBus Sentinel) flags injected, flooded and spoofed frames as they arrive.

[QNX demo (1:02)](https://youtu.be/pHiZ1Pk3DxY) · [Walkthrough with Sentinel (1:56)](https://youtu.be/HF94hHdYMKw) · [Judge proof and limits](PROOF.md) · [Devpost](https://devpost.com/software/ironbus) · [Driver codelab](docs/codelab-qnx-pci-driver.md)

> **Target at a glance:** QNX SDP 8.0 / QNX OS 8.0.0 (`x86pc`) · stock `qemu-system-x86_64` 10.0.13, machine `pc-i440fx-6.2`, device `mioe3680_pci` · toolchain `qcc -Vgcc_ntox86_64` + `mkqnximage --type=qemu --arch=x86_64`.

## Verify in three steps

1. [Review the archived QNX capture](#verification-status-host-vs-live-qnx-80-guest): the MIOe-3680 guest passed 7/7 checks, including 100/100 frames and Bus-Off recovery. Download `web/evidence.html` from the checkout and open it in a browser for the full report. The same capture is also stored as plain JSON in [`evidence/run-2026-12-05.json`](evidence/run-2026-12-05.json). Fresh captures taken on 2026-12-08 with the current verifier (MIOe-3680 and Kvaser PCICANx, both 7/7) are in [`evidence/run-2026-12-08.json`](evidence/run-2026-12-08.json) and [`evidence/run-2026-12-08-kvaser.json`](evidence/run-2026-12-08-kvaser.json); see [evidence/README.md](evidence/README.md) for provenance.
2. [Run the host tests](#quick-host-verification-macos--linux-no-qnx-sdp-needed) for register behavior and the web analyzer without the QNX SDK.
3. [Boot QNX 8.0 and capture your own run](#build-boot-and-verify-on-qnx-os-80) to check the guest PCI, IRQ, and resource-manager paths.

> Built for the QNX Global Hackathon 2026: **Low-level Software** (primary), **Best Use of QNX-specific Technologies**, and **Best Codelab / Tutorial**.

## Target Platform and Toolchain

| Item | Specification |
|---|---|
| **QNX Version** | QNX OS 8.0 / QNX SDP 8.0 ([QNX Everywhere](https://www.qnx.com/products/everywhere)) |
| **Target Architecture & Machine** | `x86_64` on stock `qemu-system-x86_64` with `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0` (optional: `CAN_CARD=kvaser_pci`) |
| **QNX Toolchain** | `qcc -Vgcc_ntox86_64` (`-std=gnu11 -O2 -Wall -Wextra -Werror`, linked against `-lpci` and `-lsocket`), `mkqnximage --type=qemu --arch=x86_64` |
| **Host Tooling** | C11 compiler (`cc` / `gcc` / `clang`) for host SJA1000 tests; Node.js 18+ for the zero-dependency web analyzer and evidence tools; `bash`, `curl`, `python3` for verification scripts |

## Supported Stock QEMU PCI CAN Hardware

Both controllers are built into upstream `qemu-system-x86_64` (`hw/net/can/`):

| Card | PCI VID:DID | Channels | BAR Layout | Register Stride | Bridge IRQ Gate | Stock QEMU Flags |
|---|---|---|---|---|---|---|
| **Advantech MIOe-3680** (`mioe3680_pci`, default) | `0x13FE:0xC302` | 2 (`/dev/can0`, `/dev/can1`) | BAR0 = ch0 (`IO`, 1024 B), BAR1 = ch1 (`IO`, 1024 B) | 4 bytes (`reg << 2`, `in8`/`out8`) | None (shared PCI INTx) | `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0` |
| **Kvaser PCICANx** (`kvaser_pci`) | `0x10E8:0x8406` | 1 per card | BAR0 = S5920 (`IO`, 128 B), BAR1 = SJA1000 (`IO`, 128 B), BAR2 = Xilinx (`IO`, 8 B) | 1 byte (`reg * 1`, `in8`/`out8`) | Required: `out32(BAR0 + 0x38, INTCSR \| 0x2000)` | `-object can-bus,id=bus0 -device kvaser_pci,canbus=bus0` |

Note on QEMU QOM naming: `mioe3680_pci` declares QOM link properties named `canbus0` and `canbus1`, so the `-object can-bus` object uses `id=bus0` to avoid colliding with those property names.

## Evidence of QNX Use

`dev-can-pci` is written directly against native QNX OS 8.0 DDK and microkernel APIs rather than a user-space socket stub:

- **QNX PCI Server Discovery (`qnx/dev_can_pci.c`, `<pci/pci.h>`, `-lpci`):** Enumerates hardware with `pci_device_find()`, claims exclusive device ownership with `pci_device_attach(..., pci_attachFlags_EXCLUSIVE_OWNER, ...)`, reads BAR descriptors via `pci_device_read_ba()`, reads the routed IRQ via `pci_device_read_irq()`, and enables I/O/MEM decoding while unmasking INTx via `pci_device_read_cmd()` and `pci_device_write_cmd()`.
- **Hardware I/O Mapping (`qnx/dev_can_pci.c`, `<sys/neutrino.h>`, `<sys/mman.h>`, `<hw/inout.h>`):** Requests level-1 I/O privileges with `ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(_NTO_IO_LEVEL_1 | _NTO_TCTL_IO_LEVEL_INHERIT))`, maps PCI BARs with `mmap_device_io()` (or `mmap_device_memory(..., PROT_NOCACHE, ...)`), and drives SJA1000 PeliCAN registers with `in8()`/`out8()` and Kvaser S5920 `INTCSR` with `in32()`/`out32()`.
- **Pulse-Based Hardware Interrupts (`qnx/dev_can_pci.c`, `<sys/neutrino.h>`):** Attaches PCI IRQs with `InterruptAttachEvent()` delivering a kernel `SIGEV_PULSE` to a dedicated `SCHED_FIFO` (priority 55) Interrupt Service Thread (`MsgReceivePulse()`). The IST measures trigger-to-IST wake latency via `clock_gettime(CLOCK_MONOTONIC)`, drains every shared channel's `SJA_IR` and RX FIFO (`SJA_SR & SJA_SR_RBS` + `SJA_CMR_RRB`), wakes blocked readers and `poll()`/`select()` clients, and calls `InterruptUnmask()`.
- **POSIX Resource Manager (`qnx/dev_can_pci.c`, `<sys/dispatch.h>`, `<sys/iofunc.h>`, `<devctl.h>`):** Publishes `/dev/can0` and `/dev/can1` with `resmgr_attach()` and `iofunc_*` handlers (`io_read`, `io_write`, `io_devctl`, `io_notify`, `io_unblock`, `io_close_ocb`). All client tools (`qnx/cansend.c`, `qnx/candump.c`, `qnx/canstat.c`, `qnx/can_gateway.c`) communicate strictly through `/dev/can*`.
- **QNX Image Integration (`scripts/build-image.sh`, `scripts/run.sh`, `scripts/verify-qnx.sh`):** Cross-compiles all 5 QNX binaries with `qcc -Vgcc_ntox86_64`, bundles them with `mkqnximage`, starts `pci-server --aspace-enable`, launches `dev-can-pci` and `can_gateway`, and captures a 7-check live verification artifact (`run.json`).

### Verification Status (Host vs. Live QNX 8.0 Guest)

| Suite | Scope | Command | Current Status |
|---|---|---|---|
| **Portable SJA1000 & Driver Core Suite** | 8 host unit and hardware-emulator tests (`qnx/test/test_pcican.c`, `qnx/test/sja1000_emu.c`) covering MIOe-3680 stride-4, Kvaser S5920 bit-13 IRQ gating, SFF/EFF/RTR round-trip, SJA1000 acceptance filters, `EINVAL`/`EPERM`/`ENETDOWN` guards, Bus-Off recovery, ring overflow, latency percentiles, and non-destructive register dumps | `make -C qnx test` | **Verified locally and in CI** (8/8 passing) |
| **Web Analyzer & Evidence Viewer Suite** | Static file serving, path traversal blocking, `/api/*` proxy, offline 502 handling, `web/evidence.html` inline JS check, and `scripts/embed-evidence.mjs` round-trip | `node scripts/test-web.mjs` | **Verified locally and in CI** |
| **Shell Script Syntax Check** | `scripts/build-image.sh`, `scripts/run.sh`, `scripts/verify-qnx.sh` | [Host verification commands](#quick-host-verification-macos--linux-no-qnx-sdp-needed) | **Verified locally and in CI** |
| **Live QNX OS 8.0 QEMU Verification** | Native `qcc` cross-build, `mkqnximage`, stock QEMU boot with `mioe3680_pci`, 7-check `verify-qnx.sh` capture embedded into `web/evidence.html` | `./scripts/build-image.sh && ./scripts/run.sh` + `./scripts/verify-qnx.sh run.json` | **Verified live 7/7 on 2026-12-05** with QNX OS 8.0.0 `x86pc`, QEMU 10.0.13 (`pc-i440fx-6.2` stock machine type), `mioe3680_pci`: acceptance filter accepted exactly `0x123`/`0x12A` and dropped 2, 100/100 burst frames with 0 lost, median IRQ wake latency 339 µs, and Bus-Off recovery in 425 µs. Embedded in `web/evidence.html`. |

### Live coverage by card

| Card | Host emulator tests | Live QNX 8.0 guest run |
|---|---|---|
| Advantech MIOe-3680 (`mioe3680_pci`) | Yes | Yes, 7/7 on 2026-12-05 and again 7/7 on 2026-12-08 (current verifier) |
| Kvaser PCICANx (`kvaser_pci`, two cards) | Yes (S5920 IRQ gating) | Yes, 7/7 on 2026-12-08 ([`evidence/run-2026-12-08-kvaser.json`](evidence/run-2026-12-08-kvaser.json)) |

The archived capture predates the 2026-12-06 verifier hardening (PR #2: complete round trips, zero-padded burst counts, no overwrite of existing captures). The updated verifier was then run against fresh QNX OS 8.0.0 guests on 2026-12-08 (QEMU 10.0.13, machine `pc-i440fx-6.2`, software emulation with `-cpu max` because the build host had no working KVM): MIOe-3680 7/7 with 100/100 burst frames and Bus-Off recovery in 63 µs; Kvaser PCICANx 7/7 with 100/100 burst frames and Bus-Off recovery in 66 µs. Both runs used SDP 8.0.0 (`qcc -Vgcc_ntox86_64`) with the console logs stored beside the JSON. Caveat: the Kvaser capture reports `rx_irq_count` 102 but an empty `rx_isr_latency` histogram (0 samples), so use the MIOe capture for latency numbers. Timings are from emulation, not hardware.

## IronBus Sentinel: learned CAN intrusion detection

Raw frames are only half the story on a vehicle bus: you also want to know when one of them should not be there. IronBus Sentinel ([`web/ids.js`](web/ids.js)) is an unsupervised anomaly detector that learns what normal traffic looks like for every received identifier and then scores each new frame in the analyzer:

| It learns, per CAN ID | It flags |
|---|---|
| Inter-arrival period (running mean and variance) | **Flood**: frames far faster than the learned period |
| The set of DLCs used | **DLC change**: a length that ID never sent |
| Per-byte min/max and constant bytes | **Payload drift**: a byte outside its envelope or a constant that changed |
| Rolling counters (step and wrap width) | **Counter jump**: a counter out of sequence, a classic spoofing tell |
| Which IDs exist at all | **Unknown ID**: injection from a node that never spoke before |

No labels, no cloud, no API key: it learns in the browser from the frames the analyzer receives from `can_gateway`, and every alert says why in plain words. Learning lasts 200 frames and at least 2 s of bus time (`learnMinMs`); an ID that first appears after that is reported as unknown, so raise `learnMinMs` if an ECU sends less often. Pausing the frame stream only freezes the table: Sentinel keeps scoring. The **Run Attack Drill** button transmits on `can0` so that, on a QNX guest, the injected and spoofed frames cross the emulated bus and come back on `can1` through the driver's interrupt path. So far Sentinel and the drill have run against the mock gateway and the tests below, not yet on a QNX guest.

Measured on a seeded synthetic bus of four periodic ECUs with ±5% jitter and counters ([`scripts/test-ids.mjs`](scripts/test-ids.mjs), scorecard in [`evidence/ids-scorecard.json`](evidence/ids-scorecard.json)):

| Scenario | Attack frames | Detected | False alarms on clean traffic |
|---|---|---|---|
| Clean traffic (1,259 scored frames) | 0 | n/a | 0 |
| Unknown-ID injection | 20 | 20 | 0 |
| Flood of a legitimate ID | 40 | 40 | 0 |
| Spoofed body-status frame | 10 | 10 | 0 |
| Fuzzing (random DLC and payload) | 15 | 15 | 0 |
| Slow ECU (1.5 s period) first seen after 200 frames | 0 | n/a | 0 (27 without the 2 s minimum) |
| Byte that climbs and falls back (not a counter) | 0 | n/a | 0 |

Genuine frames that land right next to an attack frame on the same ID can also be flagged, because the pair together breaks the learned period; the scorecard counts those separately as `collateral_alerts`.

Run it: `node scripts/test-ids.mjs` (CI runs it on every push).

Try it in the analyzer without a QNX guest (two terminals):

```sh
node scripts/demo-gateway.mjs                              # synthetic bus, reports itself as DEMO, not QNX
QNX_URL=http://127.0.0.1:8080 node web/server.mjs         # open http://127.0.0.1:3000
```

Wait for the Sentinel badge to read **guarding**, then press **Run Attack Drill**. In a run on 2026-12-13 the demo bus gave 764 scored frames with 0 false alarms, and the drill's 7 frames (five from an unknown ID, one length change, one spoofed byte) were all flagged.

## Why QNX for this driver

- **The driver is an ordinary user-space process.** On QNX the CAN driver is a resource manager outside the kernel, so a driver bug crashes `dev-can-pci`, not the OS; it can be restarted while the rest of the system keeps running.
- **Interrupts become scheduled work.** `InterruptAttachEvent()` turns the PCI interrupt into a pulse that wakes a `SCHED_FIFO` priority-55 service thread, so the receive path runs at a priority the system integrator chooses rather than in an unbounded kernel context.
- **One POSIX interface for every client.** `cansend`, `candump`, `canstat` and `can_gateway` only use `open`/`read`/`write`/`poll`/`devctl` on `/dev/can*`, so they are unchanged whichever card is underneath.

The IRQ wake latencies in the capture are from an emulated guest and are not hardware real-time measurements.

## Strict Driver Boundary and Refusal Semantics

Every `write()` and `devctl()` crossing into `dev-can-pci` is validated and accounted for in `struct can_stats`:

| Condition | Entry Point | `errno` | Counter |
|---|---|---|---|
| `dlc > 8`, SFF `id > 0x7FF`, EFF `id > 0x1FFFFFFF`, invalid TX flags, bad write length | `write()` | `EINVAL` | `invalid_rejected` |
| Unsupported bitrate (must be `125000`, `250000`, `500000`, or `1000000` bps) | `DCMD_CAN_SET_BITRATE` | `EINVAL` | `invalid_rejected` |
| Transmit attempted while in `CAN_MODE_LISTEN_ONLY` | `write()` | `EPERM` | `listen_only_rejected` |
| Transmit attempted while in `CAN_STATE_BUS_OFF` | `write()` | `ENETDOWN` | `bus_off_rejected` |
| Non-blocking `read()` with empty RX ring | `read()` | `EAGAIN` | (normal flow) |
| Unknown `devctl()` code | `devctl()` | `ENOTTY` | (normal flow) |

## Repository Layout

| Path | Description |
|---|---|
| `qnx/dev_can_pci.c` | QNX OS 8.0 PCI CAN driver, `InterruptAttachEvent` `SCHED_FIFO` IST, and `/dev/can*` resource manager |
| `qnx/sja1000.c`, `qnx/sja1000.h` | Portable SJA1000 PeliCAN register codec, BTR0/BTR1 table, single/dual acceptance filter encoder, non-destructive register dump |
| `qnx/can_ring.c`, `qnx/can_ring.h` | 512-frame RX ring buffer and rolling 1,024-sample / 8-bucket ISR wake latency tracker |
| `qnx/can_abi.h` | Shared 32-byte `struct can_frame_qnx` format and 12 `DCMD_CAN_*` `devctl()` definitions |
| `qnx/cansend.c`, `qnx/candump.c`, `qnx/canstat.c` | QNX CLI tools talking strictly via POSIX I/O and `devctl()` on `/dev/can*` |
| `qnx/can_gateway.c` | Lightweight QNX HTTP/JSON telemetry bridge on `:8080` talking strictly through `/dev/can*` |
| `qnx/test/sja1000_emu.c`, `qnx/test/test_pcican.c` | Register-level SJA1000 + S5920 hardware emulator and 8-test host suite |
| `scripts/build-image.sh`, `scripts/run.sh` | QNX SDP 8.0 cross-build, `mkqnximage` packer, and stock QEMU launcher |
| `scripts/verify-qnx.sh`, `scripts/embed-evidence.mjs` | Automated 7-check live QNX verifier (`run.json`) and offline HTML evidence embedder |
| `web/index.html`, `web/app.js`, `web/server.mjs` | Zero-dependency live CAN Analyzer UI (`http://127.0.0.1:3000`) proxying to QNX `can_gateway` |
| `web/evidence.html` | Self-contained offline evidence report viewer (`file://` compatible) |
| `docs/codelab-qnx-pci-driver.md` | Standalone hands-on codelab: *Write a Real QNX 8.0 PCI Hardware Driver in QEMU* |
| `docs/driver-api.md` | Frozen hardware register map, `/dev/can*` ABI, `can_gateway` HTTP schema, and `run.json` schema |
| `docs/DEVPOST.md`, `docs/VIDEO_SHOTLIST.md` | Hackathon submission text and under-3-minute one-take demo script |

## Quick Host Verification (macOS / Linux, No QNX SDP Needed)

Run these commands from the repository root with `make`, a C11 compiler, Node.js 18+, Bash, `curl`, and Python 3. The web suite uses a mock gateway to test the verifier; no guest is required.

```sh
make -C qnx test
node scripts/test-web.mjs
(for s in scripts/*.sh; do bash -n "$s" || exit; done)
```

## Build, Boot, and Verify on QNX OS 8.0

Requires a Linux x86_64 host (KVM recommended), **QNX SDP 8.0**, stock `qemu-system-x86_64`, `make`, Bash, `curl`, `python3`, and Node.js 18+. Use QEMU 9 or newer for the filter check: QEMU 8 and older mis-decode SJA1000 SFF acceptance masks. The archived run used QEMU 10.0.13:

```sh
# 1. Cross-compile all 5 QNX binaries and build the QEMU image
./scripts/build-image.sh

# 2. Boot stock QEMU with Advantech MIOe-3680 (dual SJA1000 on shared bus0)
#    Also starts the Web CAN Analyzer at http://127.0.0.1:3000
QEMU_MACHINE=pc-i440fx-6.2 ./scripts/run.sh
```

The image builder defaults to `~/qnx800` and sources the SDP environment itself; set `QNX_SDP` to its installation directory if different. On QEMU versions through 10.2, run the automated verifier on a fresh boot **before** sending any RTR frames manually. The verifier sends its RTR sample last to work around an emulator FIFO bug.

From a second host terminal while a fresh QNX 8.0 guest is running, capture a new `run.json` and embed it into a copy of the report template. The verifier refuses an existing output path, requires the full requested burst to arrive, and checks fresh SFF, EFF, and RTR receives on `/dev/can1`:

```sh
capture=$(mktemp -d)
./scripts/verify-qnx.sh "$capture/run.json" &&
  cp web/evidence.html "$capture/evidence.html" &&
  node scripts/embed-evidence.mjs "$capture/run.json" "$capture/evidence.html"
```

Open the new `evidence.html` in the capture directory in a browser to inspect your run. The repository's `web/evidence.html` still contains the original archive.

For manual guest commands, see [the codelab's interactive CLI checks](docs/codelab-qnx-pci-driver.md#8a-interactive-cli-checks-inside-qnx-80). To try two Kvaser PCICANx cards, stop the MIOe guest first, then use `CAN_CARD=kvaser_pci QEMU_MACHINE=pc-i440fx-6.2 ./scripts/run.sh`. Both card types have a live 2026-12-08 capture in `evidence/`. If `/dev/kvm` is unusable on your host, wrap QEMU (`QEMU_BIN=/path/to/wrapper.sh`, where the wrapper runs `qemu-system-x86_64 -cpu max "$@"`) so the guest boots under software emulation; the default TCG CPU model hangs in the QNX boot loader.

## Codelab and Documentation

- **Codelab (Best Codelab / Tutorial):** [Write a Real QNX 8.0 PCI Hardware Driver in QEMU (No Physical Board Required)](docs/codelab-qnx-pci-driver.md)
- **Driver ABI & Hardware Map:** [docs/driver-api.md](docs/driver-api.md)
- **Offline Evidence Viewer:** Download [the self-contained HTML file](web/evidence.html) and open it in a browser.
- **Demo Video (YouTube, 1:02):** https://youtu.be/pHiZ1Pk3DxY
- **Walkthrough video (YouTube, 1:56):** https://youtu.be/HF94hHdYMKw ([MP4](docs/media/ironbus-walkthrough.mp4)). It replays the 2026-12-08 QNX console and capture, then shows Sentinel on the synthetic demo bus. Those Sentinel clips are labelled as not QNX on screen.
- **Devpost Draft & Demo Script:** [docs/DEVPOST.md](docs/DEVPOST.md) and [docs/VIDEO_SHOTLIST.md](docs/VIDEO_SHOTLIST.md)

## AI assistance and trademarks

AI coding tools assisted development: most commits came from Devin (Cognition) sessions, visible as `devin/*` branches and Devin co-author lines in the history, reviewed and merged by the author. IronBus Sentinel is a learned (unsupervised, statistical) anomaly detector that runs in the analyzer on received frames; the kernel-facing driver itself stays deterministic and runs no learned model.

Advantech MIOe-3680 and Kvaser PCICANx are named only to identify the PCI devices that stock QEMU emulates; IronBus is not affiliated with or endorsed by either company.

## License

MIT. See [LICENSE](LICENSE).

# IronBus (`dev-can-pci`) One-Take Demo Video Shotlist & Script

**Target Duration:** 2:35 to 2:45 (strictly under the 3:00 QNX Global Hackathon judging cutoff).
**Format:** 1080p (1920x1080) screen recording, one continuous take, clear voiceover only (no background music, no copyrighted audio, no third-party trademarks or logos).

---

## Pre-Flight Setup

Run these steps on a Linux x86_64 host with QNX SDP 8.0, stock `qemu-system-x86_64`, `curl`, `python3`, and Node.js 18+ before hitting Record:

1. **Build and boot QNX 8.0 with stock QEMU `mioe3680_pci`:**
   ```sh
   source ~/qnx800/qnxsdp-env.sh
   ./scripts/build-image.sh
   ./scripts/run.sh
   ```
   Confirm `run.sh` prints both:
   - `QNX 8.0 PCI CAN gateway ready at http://127.0.0.1:8080`
   - `CAN Analyzer UI ready at http://127.0.0.1:3000`

2. **Arrange two clean desktop windows (1080p, 16-18pt monospace terminal font, browser at 100% zoom):**
   - **Window A (Terminal, split or two tabs):**
     - Left pane: QNX 8.0 guest console (or serial/SSH session) with `uname -a`, `pci-tool -vvv`, `/system/pcican/canstat`, `candump`, and `cansend` ready.
     - Right pane: Host shell in the `dev-can-pci` repo root ready for `curl` burst trigger and `./scripts/verify-qnx.sh run.json`.
   - **Window B (Browser):**
     - Tab 1: `http://127.0.0.1:3000` (Live **IronBus Hardware Analyzer**, confirmed green **Connected** pill).
     - Tab 2: `web/evidence.html` (pre-loaded or ready to refresh after `embed-evidence.mjs`).
     - Tab 3: `docs/codelab-qnx-pci-driver.md` rendered in Markdown preview or GitHub.

3. **Reset counters right before recording so every counter starts from zero:**
   ```sh
   curl -fsS -X POST "http://127.0.0.1:8080/api/reset-stats?ch=all"
   ```

4. **Preserve raw recording evidence from the exact same QNX session:**
   ```sh
   capture_dir=$(mktemp -d "./ironbus-recording.XXXXXX")
   curl -fsS http://127.0.0.1:8080/api/status -o "$capture_dir/before.json"
   ```

---

## Shotlist & Narration Script (0:00 to 2:45)

### Segment 1 (0:00 - 0:20): Stock QEMU Boot & Real QNX 8.0 PCI Discovery

**On Screen (Window A - Terminal):**
- Briefly highlight the stock QEMU command in `scripts/run.sh`:
  `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0`
- In the QNX 8.0 guest console, run:
  ```sh
  uname -a
  pci-tool -vvv | grep -A 18 -i "13fe"
  ```
- Keep visible: `QNX ... 8.0.0 x86_64`, Vendor ID `0x13FE`, Device ID `0xC302`, BAR0 (`IO`, `0x400`), BAR1 (`IO`, `0x400`), and the assigned PCI IRQ.

**Narration (~45 words):**
> "This is IronBus, a register-level QNX 8.0 PCI CAN driver running on stock QEMU with zero physical boards and zero QEMU patches. We attach QEMU's built-in Advantech MIOe-3680 dual SJA1000 card. Inside QNX 8.0, pci-tool confirms real PCI BAR0, BAR1, and hardware IRQ enumeration for device 13FE:C302."

---

### Segment 2 (0:20 - 0:55): `/dev/can0` & `/dev/can1` Round-Trip Over Hardware PCI Interrupts

**On Screen (Window A - QNX Guest Console):**
- Show both device nodes published by `dev-can-pci`, start `candump` on `/dev/can1`, transmit SFF, EFF, and RTR frames on `/dev/can0`, and inspect `canstat`:
  ```sh
  ls -l /dev/can0 /dev/can1
  /system/pcican/candump /dev/can1 -n 3 &
  /system/pcican/cansend /dev/can0 123#DEADBEEF01020304
  /system/pcican/cansend /dev/can0 18DAF110#02010D00 -e
  /system/pcican/cansend /dev/can0 3A5#R4
  /system/pcican/canstat /dev/can1
  ```
- Keep visible: all 3 received frames printed by `candump` (`SFF 123`, `EFF 18DAF110`, `SFF 3A5 [4] RTR`) and `canstat` showing `VID=0x13FE DID=0xC302`, `stride=4`, `IRQs`, and `IRQ Lat: min/p50/p95/p99/max us`.

**Narration (~75 words):**
> "dev-can-pci claims this card with QNX's pci_device_attach, maps BAR0 and BAR1 with mmap_device_io, and binds the shared PCI IRQ using InterruptAttachEvent into a SCHED_FIFO interrupt service thread. Every tool talks strictly through /dev/can0 and /dev/can1. Here candump blocks on /dev/can1 while cansend transmits standard 11-bit, extended 29-bit, and remote frames from /dev/can0 across QEMU's CAN bus. canstat shows live hardware IRQ counts and wake latency in microseconds."

---

### Segment 3 (0:55 - 1:40): Web CAN Analyzer, 100-Frame Burst Histogram & SJA1000 Register Inspector

**On Screen (Window B - Browser at `http://127.0.0.1:3000`):**
- Show the live **PCI Hardware Discovery** cards (`/dev/can0` and `/dev/can1` with `0x13FE:0xC302`, BDF, BAR0/BAR1, IRQ) and the **Dual-Channel CAN Frame Stream**.
- Trigger a 100-frame burst so the live **ISR-to-Thread Wake Latency** histogram populates cleanly:
  - Option A (host terminal): `curl -fsS -X POST "http://127.0.0.1:8080/api/test/burst?count=100&id=200"`
  - Option B (browser UI): click **Burst IRQ (50 frames)** twice (total 100 frames) and show the green verification receipt (`lost=0`).
- Scroll to the **SJA1000 PeliCAN Register Inspector (0x00..0x1F)** and click **Refresh**.
- Keep visible: live frame rows, p50/p95/p99 latency KPIs + 8-bucket histogram, and the register grid callout highlighting `IR (0x03)` skipped.

**Narration (~90 words):**
> "On port 3000, the Web CAN Analyzer talks to QNX's can_gateway, which only uses POSIX I/O and devctl on /dev/can0 and /dev/can1. You can see both PCI channels and the live frame stream. Let's run a 100-frame hardware burst from can0 to can1. All 100 frames arrive with zero drops, updating the SCHED_FIFO interrupt wake latency histogram in real time. Below that, the SJA1000 register inspector shows live PeliCAN registers and intentionally skips register 0x03, IR, so diagnostic snapshots never clear latched hardware interrupts."

---

### Segment 4 (1:40 - 2:20): Hardware Refusal & Failure Proofs (Filter, EINVAL, Bus-Off)

**On Screen (Window B - Browser at `http://127.0.0.1:3000`):**
- **Proof 1 (Hardware Acceptance Filter):** Click **HW Filter Pass/Drop**. Show the receipt: `/dev/can1` programmed to `0x120/0x7F0` (`AMR2=FF`, `AMR3=FF` so SFF payload bytes pass), sending `0x123`, `0x456`, `0x12A`, `0x700` -> `received_count: 2` (`0x123`, `0x12A`), `hw_filtered_dropped: 2`.
- **Proof 2 (Malformed Frame `EINVAL`):** In **CAN Frame Composer**, click **Probe Bad DLC=9 (EINVAL)** (and/or click **Boundary EINVAL Suite**). Show the driver returning `EINVAL` (errno 22) and `invalid_rejected` incrementing.
- **Proof 3 (Bus-Off `ENETDOWN` + Recovery):** Click **Bus-Off + Recovery**. Show the receipt: TX during Bus-Off refused with `ENETDOWN`, deterministic recovery time in microseconds, and post-recovery TX/RX returning to `error_active`.

**Narration (~85 words):**
> "Next, three driver boundary proofs. First, HW Filter Pass/Drop programs SJA1000 ACR and AMR registers on can1 for IDs 0x120 through 0x12F, keeping AMR2 and AMR3 at 0xFF for standard frame payloads. Four frames go out; two pass and two are dropped in silicon. Second, sending a malformed frame with DLC 9 is rejected at write() with EINVAL, and the boundary suite checks all four invalid cases. Third, Bus-Off injection refuses transmits with ENETDOWN, then recovers cleanly back to error-active."

---

### Segment 5 (2:20 - 2:45): Automated Verification, Offline Evidence & Codelab

**On Screen (Window A -> Window B):**
- In the host terminal, run:
  ```sh
  ./scripts/verify-qnx.sh run.json
  node scripts/embed-evidence.mjs run.json
  ```
  Show all 7 `[PASS]` lines printed by `verify-qnx.sh`.
- Switch to Browser Tab 2 (`web/evidence.html`, reload) to show the self-contained offline evidence report populated from `run.json`.
- Switch briefly to Browser Tab 3 (`docs/codelab-qnx-pci-driver.md`) showing the 8-step codelab table and architecture diagram.

**Narration (~55 words):**
> "Finally, verify-qnx.sh runs all seven live QNX 8.0 checks into an immutable run.json, and embed-evidence.mjs bundles it into web/evidence.html so judges can inspect the full run offline without QEMU. Every step of building this driver is also documented in our standalone QNX 8.0 PCI driver codelab. Thanks for watching."

---

## Post-Recording Capture & Verification Checklist

Immediately after ending the recording (while the same QNX guest is still running), save the closing evidence alongside your video file:

```sh
curl -fsS http://127.0.0.1:8080/api/status -o "$capture_dir/after.json"
cp run.json "$capture_dir/run.json"
cp "${VM_DIR:-$HOME/ironbus-vm}/console.log" "$capture_dir/console.log"
```

Verify every item before uploading to YouTube and attaching to Devpost:

- [ ] **Duration strictly under 3:00** (target 2:35 - 2:45; Devpost judges stop watching at 3:00).
- [ ] **Real QNX 8.0 identity legible at 1080p:** `uname -a` (`QNX ... 8.0.0 x86_64`), `pci-tool` (`0x13FE:0xC302`, BAR0/BAR1, IRQ), and live `can_gateway` status match the saved `run.json`.
- [ ] **All 5 proofs clearly visible on screen:** PCI enumeration, `cansend`/`candump` + `canstat` IRQ latency, 100-frame burst histogram + `IR (0x03)` skipped, hardware filter + `DLC=9` `EINVAL` + Bus-Off `ENETDOWN`/recovery, and `verify-qnx.sh` -> `web/evidence.html` + codelab.
- [ ] **Audio & rights clean:** Clear voiceover, zero background music or copyrighted media, zero unauthorized third-party logos or trademarks.
- [ ] **No fabricated numbers:** Every metric spoken or shown matches the actual QNX 8.0 guest run captured in `$capture_dir/run.json`.
- [ ] **Upload visibility:** Uploaded to YouTube as Public (or Unlisted if required during draft review, Public before submission deadline) and captions verified.

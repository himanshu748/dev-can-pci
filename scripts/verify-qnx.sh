#!/usr/bin/env bash
# End-to-end verification script against a booted QNX 8.0 guest running dev-can-pci + can_gateway.
# Captures an immutable JSON evidence artifact (default: run.json).
set -euo pipefail

GATEWAY=${GATEWAY:-http://127.0.0.1:8080}
OUT_FILE=${1:-run.json}
BURST_COUNT=${BURST_COUNT:-100}

if [[ ! $BURST_COUNT =~ ^0*([1-9][0-9]?|1[0-9]{2}|200)$ ]]; then
  echo "BURST_COUNT must be an integer from 1 to 200" >&2
  exit 1
fi
BURST_COUNT=${BASH_REMATCH[1]}
if [[ -e $OUT_FILE || -L $OUT_FILE ]]; then
  echo "Evidence output already exists: $OUT_FILE" >&2
  exit 1
fi

for cmd in curl python3; do
  if ! command -v "$cmd" >/dev/null; then
    echo "Required command missing: $cmd" >&2
    exit 1
  fi
done

echo "==> Verifying QNX 8.0 PCI CAN driver at $GATEWAY..."

# 1. Reset stats for a clean measurement run
curl -fsS -X POST "$GATEWAY/api/reset-stats?ch=all" >/dev/null

# 2. Capture initial status (OS uname + PCI BDF/VID/DID/BAR/IRQ)
STATUS_BEFORE=$(curl -fsS "$GATEWAY/api/status")

# 3. Capture SJA1000 hardware registers on /dev/can0 and /dev/can1
REGS_CH0=$(curl -fsS "$GATEWAY/api/regs?ch=0")
REGS_CH1=$(curl -fsS "$GATEWAY/api/regs?ch=1" 2>/dev/null || echo '{"ok":false}')

# 4. Hardware acceptance filter pass & drop proof. Run this before the RTR
# sample: QEMU releases through 10.2 store RTR payload bytes in the RX FIFO but
# release only the header bytes, permanently skewing rxbuf_start/rx_ptr. That
# emulator erratum is orthogonal to the driver, so RTR is intentionally last.
TEST_FILTER=$(curl -fsS -X POST "$GATEWAY/api/test/filter")

# 5. Malformed frame & invalid bitrate EINVAL rejection proof
TEST_INVALID=$(curl -fsS -X POST "$GATEWAY/api/test/invalid")

# 6. Burst TX -> QEMU CAN bus -> PCI IRQ -> RX latency proof
TEST_BURST=$(curl -fsS -X POST "$GATEWAY/api/test/burst?count=${BURST_COUNT}&id=200")

# 7. Bus-Off inject -> ENETDOWN refusal -> deterministic recovery -> post-recovery TX/RX proof
TEST_BUSOFF=$(curl -fsS -X POST "$GATEWAY/api/test/busoff")

# 8. Single SFF + EFF + RTR round-trip frames /dev/can0 -> /dev/can1
BEFORE_SEQ=$(curl -fsS "$GATEWAY/api/frames?limit=1" | python3 -c 'import json, sys; print(json.load(sys.stdin)["latest_seq"])')
TX_SFF=$(curl -fsS -X POST "$GATEWAY/api/tx?ch=0&id=123&data=DEADBEEF01020304")
TX_EFF=$(curl -fsS -X POST "$GATEWAY/api/tx?ch=0&id=18DAF110&eff=1&data=02010D00")
TX_RTR=$(curl -fsS -X POST "$GATEWAY/api/tx?ch=0&id=3A5&rtr=1&dlc=4")
sleep 0.2
SAMPLE_FRAMES=$(curl -fsS "$GATEWAY/api/frames?limit=20")

# 9. Final status & latency histogram snapshot
STATUS_AFTER=$(curl -fsS "$GATEWAY/api/status")

python3 - "$OUT_FILE" "$BURST_COUNT" "$BEFORE_SEQ" <<'PY' \
  "$STATUS_BEFORE" "$REGS_CH0" "$REGS_CH1" "$TX_SFF" "$TX_EFF" "$TX_RTR" \
  "$SAMPLE_FRAMES" "$TEST_FILTER" "$TEST_INVALID" "$TEST_BURST" "$TEST_BUSOFF" "$STATUS_AFTER"
import datetime, json, sys

out_path, burst_count, before_seq = sys.argv[1:4]
burst_count, before_seq = int(burst_count), int(before_seq)
(
    status_before, regs_ch0, regs_ch1, tx_sff, tx_eff, tx_rtr,
    sample_frames, test_filter, test_invalid, test_burst, test_busoff, status_after
) = [json.loads(x) for x in sys.argv[4:]]

frames = sample_frames.get("frames", [])
expected = (
    (0x123, False, False, 8, "DEADBEEF01020304"),
    (0x18DAF110, True, False, 4, "02010D00"),
    (0x3A5, False, True, 4, None),
)

def received_frame(id_num, eff, rtr, dlc, data):
    return any(f.get("gw_seq", 0) > before_seq and f.get("ch") == 1 and f.get("dir") == "rx"
               and f.get("id_num") == id_num and f.get("eff") is eff and f.get("rtr") is rtr
               and f.get("dlc") == dlc and (rtr or f.get("data") == data) for f in frames)

checks = {
    "qnx_8_0_os": status_after.get("os", {}).get("sysname") == "QNX"
                  and str(status_after.get("os", {}).get("release", "")).startswith("8.0"),
    "dual_pci_channels": status_after.get("channel_count", 0) >= 2,
    "sff_eff_rtr_tx": all(x.get("ok") is True for x in (tx_sff, tx_eff, tx_rtr))
                      and all(received_frame(*frame) for frame in expected),
    "hardware_acceptance_filter": test_filter.get("ok") is True and test_filter.get("hw_filtered_dropped") == 2,
    "invalid_boundary_rejection": test_invalid.get("ok") is True,
    "burst_irq_roundtrip": test_burst.get("ok") is True and test_burst.get("lost") == 0
                           and test_burst.get("sent") == test_burst.get("received") == burst_count,
    "bus_off_recovery": test_busoff.get("ok") is True and test_busoff.get("tx_during_busoff_refused") is True,
}

evidence = {
    "schema_version": 1,
    "captured_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "all_passed": all(checks.values()),
    "checks": checks,
    "os": status_after.get("os"),
    "channels_before": status_before.get("channels"),
    "channels_after": status_after.get("channels"),
    "regs_ch0": regs_ch0,
    "regs_ch1": regs_ch1,
    "sample_frames": frames,
    "test_filter": test_filter,
    "test_invalid": test_invalid,
    "test_burst": test_burst,
    "test_busoff": test_busoff,
}

try:
    with open(out_path, "x", encoding="utf-8") as f:
        json.dump(evidence, f, indent=2)
except FileExistsError:
    sys.exit(f"Evidence output already exists: {out_path}")

print(f"Evidence written to {out_path}")
for k, v in checks.items():
    print(f"  [{'PASS' if v else 'FAIL'}] {k}")

if not evidence["all_passed"]:
    sys.exit(1)
PY

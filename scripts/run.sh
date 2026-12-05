#!/usr/bin/env bash
# Boots the IronBus (dev-can-pci) QNX 8.0 x86_64 image in stock QEMU with built-in SJA1000 PCI CAN hardware
# (default: dual-port mioe3680_pci wired to -object can-bus,id=bus0; optional: kvaser_pci).
# Forwards QNX can_gateway on http://127.0.0.1:8080.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
VM=${VM_DIR:-$HOME/ironbus-vm}
IMAGE=${QNX_IMAGE:-$VM/output/disk-qemu.vmdk}
CONSOLE=${QNX_CONSOLE:-$VM/console.log}
BOOT_TIMEOUT=${QNX_BOOT_TIMEOUT:-120}
GATEWAY_PORT=${GATEWAY_PORT:-8080}
GATEWAY="http://127.0.0.1:${GATEWAY_PORT}"
CAN_CARD=${CAN_CARD:-mioe3680_pci} # mioe3680_pci (dual-port) or kvaser_pci (single/dual card)
HEADLESS=${HEADLESS:-0}
QEMU_BIN=${QEMU_BIN:-qemu-system-x86_64}
QEMU_MACHINE=${QEMU_MACHINE:-}

if [[ ! $BOOT_TIMEOUT =~ ^[1-9][0-9]{0,3}$ ]]; then
  echo "QNX_BOOT_TIMEOUT must be a whole number from 1 to 9999 (seconds)" >&2
  exit 1
fi
if [[ ! -f $IMAGE || ! -r $IMAGE ]]; then
  echo "Cannot read QNX image at $IMAGE. Build it first with scripts/build-image.sh." >&2
  exit 1
fi
for cmd in "$QEMU_BIN" curl; do
  if ! command -v "$cmd" >/dev/null; then
    echo "Required host command missing: $cmd" >&2
    exit 1
  fi
done
if (exec 3<>"/dev/tcp/127.0.0.1/${GATEWAY_PORT}") 2>/dev/null; then
  echo "Port ${GATEWAY_PORT} is already in use. Stop the other gateway first." >&2
  exit 1
fi

CAN_ARGS=()
case "$CAN_CARD" in
  mioe3680_pci)
    # Note: Use id=bus0 (not id=canbus0) because mioe3680_pci owns QOM link properties named canbus0/canbus1
    CAN_ARGS=(-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0)
    ;;
  kvaser_pci)
    # Attach two Kvaser PCICANx cards on shared bus0 for dual-channel verification
    CAN_ARGS=(-object can-bus,id=bus0 -device kvaser_pci,canbus=bus0 -device kvaser_pci,canbus=bus0)
    ;;
  kvaser_pci_single)
    CAN_ARGS=(-object can-bus,id=bus0 -device kvaser_pci,canbus=bus0)
    ;;
  *)
    echo "Unsupported CAN_CARD='$CAN_CARD' (use mioe3680_pci, kvaser_pci, or kvaser_pci_single)" >&2
    exit 1
    ;;
esac

gateway_ready() {
  local status
  if ! status=$(curl --fail --silent --max-time 2 "$GATEWAY/api/status"); then
    echo "Gateway did not answer on $GATEWAY"
    return 1
  fi
  if command -v python3 >/dev/null; then
    python3 -c '
import json, sys
try:
    d = json.load(sys.stdin)
    if d.get("os", {}).get("sysname") != "QNX":
        print("OS is not QNX"); sys.exit(1)
    if not str(d.get("os", {}).get("release", "")).startswith("8.0"):
        print("OS release is not QNX 8.0"); sys.exit(1)
    if int(d.get("channel_count", 0)) < 1:
        print("No PCI CAN channels reported"); sys.exit(1)
except Exception as e:
    print(f"Invalid JSON: {e}"); sys.exit(1)
' <<< "$status"
  else
    grep -q '"sysname":"QNX"' <<< "$status" && grep -q '"channel_count":[1-9]' <<< "$status"
  fi
}

KVM=()
if [[ -w /dev/kvm ]]; then
  KVM=(-enable-kvm -cpu host)
fi

mkdir -p "$(dirname "$CONSOLE")"
MACHINE_ARGS=()
if [[ -n $QEMU_MACHINE ]]; then
  MACHINE_ARGS=(-machine "$QEMU_MACHINE")
fi
echo "Booting QNX 8.0 in stock QEMU with CAN_CARD=${CAN_CARD} (console: $CONSOLE)"
"$QEMU_BIN" "${MACHINE_ARGS[@]}" "${KVM[@]}" -smp "${CPUS:-4}" -m 1G -nographic \
  -drive file="$IMAGE",if=ide,id=drv0 \
  -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${GATEWAY_PORT}-:8080" \
  -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  "${CAN_ARGS[@]}" \
  -serial "file:$CONSOLE" -monitor none &
QEMU_PID=$!

WEB_PORT=${WEB_PORT:-3000}
WEB_UI=${WEB_UI:-1}
WEB_PID=""

cleanup() {
  if [[ -n "$WEB_PID" ]]; then
    kill "$WEB_PID" 2>/dev/null || true
    wait "$WEB_PID" 2>/dev/null || true
  fi
  kill "$QEMU_PID" 2>/dev/null || true
  wait "$QEMU_PID" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 143' TERM
trap 'exit 130' INT

deadline=$((SECONDS + BOOT_TIMEOUT))
until issue=$(gateway_ready); do
  if ! kill -0 "$QEMU_PID" 2>/dev/null; then
    echo "QEMU exited before QNX PCI CAN gateway was ready. Check $CONSOLE." >&2
    exit 1
  fi
  if (( SECONDS >= deadline )); then
    echo "Boot timed out after ${BOOT_TIMEOUT}s ($issue). Check $CONSOLE." >&2
    exit 1
  fi
  sleep 1
done

echo "QNX 8.0 PCI CAN gateway ready at $GATEWAY (PID $QEMU_PID)"
if [[ "$HEADLESS" == "1" ]]; then
  wait "$QEMU_PID"
else
  if [[ "$WEB_UI" != "0" && -f "$ROOT/web/server.mjs" ]] && command -v node >/dev/null; then
    QNX_URL="$GATEWAY" PORT="$WEB_PORT" node "$ROOT/web/server.mjs" &
    WEB_PID=$!
    echo "CAN Analyzer UI ready at http://127.0.0.1:${WEB_PORT} (PID $WEB_PID)"
  fi
  echo "Press Ctrl-C to stop QEMU. Gateway API: $GATEWAY/api/status"
  wait "$QEMU_PID"
fi

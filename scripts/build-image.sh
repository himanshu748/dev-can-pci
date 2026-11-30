#!/usr/bin/env bash
# Builds IronBus (dev-can-pci) QNX 8.0 x86_64 binaries and a bootable QEMU disk image via mkqnximage.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
QNX_SDP=${QNX_SDP:-$HOME/qnx800}
VM=${VM_DIR:-$HOME/ironbus-vm}
BITRATE=${CAN_BITRATE:-500000}

if [[ ! -f "$QNX_SDP/qnxsdp-env.sh" ]]; then
  echo "QNX SDP 8.0 not found at $QNX_SDP (set QNX_SDP=/path/to/qnx800)" >&2
  exit 1
fi

# shellcheck disable=SC1091
source "$QNX_SDP/qnxsdp-env.sh"

echo "==> Building QNX 8.0 x86_64 binaries (qcc -Vgcc_ntox86_64)..."
make -C "$ROOT/qnx" clean
make -C "$ROOT/qnx"

echo "==> Preparing mkqnximage snippets in $VM..."
mkdir -p "$VM/local/snippets"
cd "$VM"

{
  for b in dev-can-pci cansend candump canstat can_gateway; do
    echo "[perms=0755] pcican/$b=$ROOT/qnx/build/$b"
  done
} > local/snippets/system_files.custom

cat > local/snippets/post_start.custom <<SH
# Ensure QNX PCI server is running with I/O address spaces enabled for QEMU PCI CAN cards
if [ ! -e /dev/pci ]; then
  pci-server --aspace-enable &
  sleep 1
fi

# Start QNX 8.0 PCI CAN hardware driver (/dev/can0, /dev/can1)
/system/pcican/dev-can-pci -b ${BITRATE} -v >/dev/console 2>&1 &
sleep 1

# Start HTTP/JSON telemetry gateway on :8080 (talks strictly through /dev/can*)
/system/pcican/can_gateway 8080 >/dev/console 2>&1 &
SH

echo "==> Running mkqnximage --type=qemu --arch=x86_64..."
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=none --hostname=ironbus --build

echo "==> QNX 8.0 QEMU image ready at $VM/output/disk-qemu.vmdk"

# IronBus Published Demo Video Record

**Published video:** https://youtu.be/pHiZ1Pk3DxY
**Duration:** 1:02, within the QNX Global Hackathon's three-minute review limit.
**Format:** silent screen capture of a fresh live QNX OS 8.0 verification run and the resulting offline evidence report.

## Timeline

| Time | What is shown |
|---|---|
| 0:00 - 0:12 | Live terminal evidence of QNX OS 8.0.0 `x86pc`, two `/dev/can*` channels, `mioe3680_pci` `0x13FE:0xC302`, BAR0/BAR1, and IRQ assignment. |
| 0:12 - 0:35 | Fresh `./scripts/verify-qnx.sh /tmp/ironbus-video-run.json` execution with all seven checks passing. |
| 0:35 - 0:46 | Exact result summary: acceptance filter `0x123`/`0x12A` passed and two frames dropped; burst 100/100 with zero loss; malformed-input rejection; Bus-Off recovery. |
| 0:46 - 1:02 | Offline `web/evidence.html` report showing the embedded immutable capture, PCI/BAR/IRQ table, filter proof, IRQ latency evidence, and all 7/7 checks. |

## Reproduce the evidence

On a Linux x86_64 host with QNX SDP 8.0 installed:

```sh
source ~/qnx800/qnxsdp-env.sh
./scripts/build-image.sh
QEMU_MACHINE=pc-i440fx-6.2 ./scripts/run.sh
./scripts/verify-qnx.sh run.json
node scripts/embed-evidence.mjs run.json
```

Open `web/evidence.html` directly in a browser to inspect the embedded capture without starting QEMU. The capture in the video was a fresh boot because QEMU release branches through 10.2 have an RTR RX FIFO indexing erratum; `verify-qnx.sh` therefore runs the RTR sample last.

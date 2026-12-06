# Write a Real QNX 8.0 PCI Hardware Driver in QEMU (No Physical Board Required)

Most introductory QNX tutorials stop at in-memory resource managers like `/dev/hello` or software simulators. Real embedded work on QNX OS 8.0 means talking to silicon: discovering a PCI card through the QNX PCI server, mapping its BAR registers into user space, attaching a real hardware IRQ with `InterruptAttachEvent()`, and publishing a POSIX device under `/dev/`.

You do not need a physical CAN card or dev board to practice that entire path. Stock `qemu-system-x86_64` already emulates real Philips/NXP SJA1000 PeliCAN PCI controllers (`mioe3680_pci` and `kvaser_pci`) wired onto a virtual CAN bus. In this codelab you will build, understand, and verify `dev-can-pci`, a hardware-register QNX 8.0 PCI CAN driver that publishes `/dev/can0` and `/dev/can1` on stock QEMU with zero QEMU patches.

| Step | What you build or verify | Time |
|---|---|---|
| 1 | Boot stock QEMU with `mioe3680_pci` / `kvaser_pci` CAN hardware | 6 min |
| 2 | Confirm PCI BARs and IRQs inside QNX 8.0 with `pci-tool` | 4 min |
| 3 | Discover and claim the card in C using `<pci/pci.h>` | 6 min |
| 4 | Map hardware BARs safely (`ThreadCtl`, `mmap_device_io`, stride & S5920) | 6 min |
| 5 | Handle shared PCI interrupts with `InterruptAttachEvent` + `SCHED_FIFO` IST | 8 min |
| 6 | Publish `/dev/can0` and `/dev/can1` with `resmgr_attach` and `devctl()` | 6 min |
| 7 | Unit-test the SJA1000 register core on macOS/Linux (`make -C qnx test`) | 4 min |
| 8 | Verify frames, hardware acceptance filters, and Bus-Off recovery on QNX 8.0 | 5 min |

---

## Architecture at a Glance

Because QNX OS 8.0 is a microkernel, `dev-can-pci` runs as a regular user-space process. Hardware registers are mapped directly into the driver's address space, interrupts arrive as kernel pulses in a dedicated `SCHED_FIFO` thread, and every client tool (`cansend`, `candump`, `canstat`, `can_gateway`) talks strictly through `/dev/can0` and `/dev/can1`.

```mermaid
flowchart LR
  CLI["CLI / can_gateway"] -->|"open/read/write/devctl"| RM["dev-can-pci ResMgr"]
  RM -->|"in8/out8 BAR0/BAR1"| SJA["QEMU mioe3680_pci"]
  SJA -->|"Virtual CAN bus0"| SJA2["SJA1000 ch0 / ch1"]
  SJA2 -->|"PCI INTx IRQ"| KERN["QNX 8.0 Kernel"]
  KERN -->|"SIGEV_PULSE"| IST["SCHED_FIFO IST"]
  IST -->|"drain RX ring"| RM
```

---

## 1. Prerequisites and Booting Stock QEMU with PCI CAN Hardware (6 min)

### What you need

- A Linux x86_64 host (KVM recommended) with stock `qemu-system-x86_64`, `curl`, and `python3`
- QNX Software Development Platform (SDP) 8.0 (available free for non-commercial use via [QNX Everywhere](https://www.qnx.com/products/everywhere))
- The `dev-can-pci` (IronBus) repository checked out locally

Note: If you are on macOS or a Linux box without QNX SDP 8.0 installed yet, you can still run the portable SJA1000 register and hardware-emulator tests in Step 7 (`make -C qnx test`).

### Two stock QEMU PCI CAN cards

Stock QEMU ships two SJA1000-based PCI CAN adapters in `hw/net/can/`:

| Card | PCI VID:DID | Channels | BAR Layout | Register Stride | Bridge IRQ Gate |
|---|---|---|---|---|---|
| **Advantech MIOe-3680** (`mioe3680_pci`, default) | `0x13FE:0xC302` | 2 (`/dev/can0`, `/dev/can1`) | BAR0 = ch0 (`IO`, 1024 B), BAR1 = ch1 (`IO`, 1024 B) | **4 bytes** (`reg * 4`) | None (shared PCI INTx) |
| **Kvaser PCICANx** (`kvaser_pci`) | `0x10E8:0x8406` | 1 per card | BAR0 = S5920 (`IO`, 128 B), BAR1 = SJA1000 (`IO`, 128 B), BAR2 = Xilinx (`IO`, 8 B) | **1 byte** (`reg * 1`) | Required: `S5920 INTCSR \|= 0x2000` |

`mioe3680_pci` is the ideal default because one PCI slot gives you two independent SJA1000 chips wired to the same virtual CAN bus. Anything you transmit on `/dev/can0` travels through QEMU's CAN bus and raises a real PCI interrupt on `/dev/can1`.

### The QEMU QOM `can-bus` ID gotcha

Do **not** name your QEMU CAN bus object `id=canbus0`. `mioe3680_pci` declares QOM link properties named `canbus0` and `canbus1`, so passing `-object can-bus,id=canbus0` collides with the property namespace in some QEMU builds. Name the bus object `id=bus0` instead:

```sh
# Dual-port Advantech MIOe-3680 (both channels on shared bus0)
-object can-bus,id=bus0 \
-device mioe3680_pci,canbus0=bus0,canbus1=bus0

# Or two single-port Kvaser PCICANx cards on shared bus0
-object can-bus,id=bus0 \
-device kvaser_pci,canbus=bus0 \
-device kvaser_pci,canbus=bus0
```

### Build the QNX 8.0 image and boot QEMU

The repository scripts cross-compile all five QNX binaries (`dev-can-pci`, `cansend`, `candump`, `canstat`, `can_gateway`), pack them into a `mkqnximage` QEMU disk image, and boot stock QEMU with `mioe3680_pci`:

```sh
source ~/qnx800/qnxsdp-env.sh
./scripts/build-image.sh
./scripts/run.sh
```

To test the Kvaser card instead, override `CAN_CARD`:

```sh
CAN_CARD=kvaser_pci ./scripts/run.sh
```

Inside `scripts/build-image.sh`, the boot hook (`local/snippets/post_start.custom`) starts the QNX PCI server with address-space allocation enabled, launches `dev-can-pci`, and starts `can_gateway`:

```sh
if [ ! -e /dev/pci ]; then
  pci-server --aspace-enable &
  sleep 1
fi
/system/pcican/dev-can-pci -b 500000 -v >/dev/console 2>&1 &
sleep 1
/system/pcican/can_gateway 8080 >/dev/console 2>&1 &
```

---

## 2. Verify Hardware Visibility Inside QNX 8.0 with `pci-tool` (4 min)

Before writing or debugging a single line of PCI driver code, confirm that QNX's `pci-server` sees the card, assigned its I/O BARs, and routed an IRQ line. Inside the QNX guest shell, run:

```sh
# Check pci-server is alive
ls -l /dev/pci

# Dump all PCI devices with BARs and IRQs
pci-tool -vvv
```

Look for the Advantech MIOe-3680 entry (`VID = 0x13FE`, `DID = 0xC302`, class `0x000C09`):

- **BAR0** and **BAR1**: I/O space (`IO`), size `0x400` (1024 bytes), non-zero base addresses (for example `0xC000` and `0xC400`).
- **IRQ**: a valid INTx vector (for example IRQ `11`).
- **Command register**: I/O space enable bit (`0x0001`).

If BAR addresses read back as `0x0` or `pci-tool` reports disabled address spaces, confirm `pci-server` was started with `--aspace-enable`.

---

## 3. Discover and Claim the PCI Device in C with `<pci/pci.h>` (6 min)

QNX 8.0 replaces legacy `pci_attach_device()` workflows with the typed `<pci/pci.h>` library (`-lpci`). In `qnx/dev_can_pci.c`, discovery has five clean steps:

1. **Find matching BDFs** with `pci_device_find(idx, vid, did, PCI_CCODE_ANY)`.
2. **Claim exclusive ownership** with `pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &perr)` so two driver instances cannot collide on the same silicon.
3. **Read BAR descriptors** with `pci_device_read_ba()`.
4. **Read the routed IRQ** with `pci_device_read_irq()`.
5. **Enable I/O (or MEM) decoding and unmask INTx** in the PCI command register (`PCI_CMD_IO_EN | PCI_CMD_MEM_EN`, clearing `PCI_CMD_INTX_DIS` `0x0400`).

Here is the real discovery and attach sequence from `qnx/dev_can_pci.c`:

```c
/* Discover every Advantech MIOe-3680 card on the PCI bus */
for (uint_t idx = 0; ; idx++) {
    pci_bdf_t bdf = pci_device_find(idx, PCI_VID_MIOE3680, PCI_DID_MIOE3680, PCI_CCODE_ANY);
    if (bdf == PCI_BDF_NONE) break;
    (void)attach_pci_card(bdf, PCI_VID_MIOE3680, PCI_DID_MIOE3680, false, default_bitrate);
}
```

Inside `attach_pci_card()`:

```c
pci_err_t perr = PCI_ERR_OK;
pci_devhdl_t hdl = pci_device_attach(bdf, pci_attachFlags_EXCLUSIVE_OWNER, &perr);
if (hdl == NULL) {
    log_msg("pci_device_attach(%02u:%02u.%u) failed: %s",
            PCI_BUS(bdf), PCI_DEV(bdf), PCI_FUNC(bdf), pci_strerror(perr));
    return -1;
}

pci_ba_t bars[6];
int_t nba = 6;
perr = pci_device_read_ba(hdl, &nba, bars, pci_reqType_e_UNSPECIFIED);

pci_irq_t irq = 0;
int_t nirq = 1;
perr = pci_device_read_irq(hdl, &nirq, &irq);

/* Enable I/O or MEM decode and ensure INTx is not disabled in PCI CMD */
pci_cmd_t cmd = 0;
if (pci_device_read_cmd(bdf, &cmd) == PCI_ERR_OK) {
    pci_cmd_t enable_bits = 0;
    for (int i = 0; i < valid_bars; i++) {
        if (bars[i].type == pci_asType_e_IO)  enable_bits |= PCI_CMD_IO_EN;
        if (bars[i].type == pci_asType_e_MEM) enable_bits |= PCI_CMD_MEM_EN;
    }
    pci_cmd_t want = (pci_cmd_t)((cmd | enable_bits) & ~PCI_CMD_INTX_DIS);
    if (want != cmd) {
        pci_cmd_t actual = 0;
        (void)pci_device_write_cmd(hdl, want, &actual);
    }
}
```

Link with `-lpci` in `qnx/Makefile`:

```makefile
$(OUT)/dev-can-pci: dev_can_pci.c sja1000.c can_ring.c can_abi.h sja1000.h can_ring.h
	qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -o $@ dev_can_pci.c sja1000.c can_ring.c -lpci
```

---

## 4. Map Hardware BAR Registers Safely (6 min)

### Step 4a: Request hardware I/O privileges

On QNX 8.0 x86_64, calling `in8()`/`out8()` or `InterruptAttachEvent()` without I/O privileges kills the thread with `SIGSEGV`. Request level-1 I/O privileges with inheritance at process startup, and also request them explicitly in the IST thread:

```c
if (ThreadCtl(_NTO_TCTL_IO_LEVEL,
              (void *)(uintptr_t)(_NTO_IO_LEVEL_1 | _NTO_TCTL_IO_LEVEL_INHERIT)) == -1) {
    log_msg("ThreadCtl(_NTO_TCTL_IO_LEVEL) failed: %s", strerror(errno));
    return 1;
}
```

### Step 4b: Map PCI I/O vs MMIO BARs

Check `ba->type` from `pci_device_read_ba()` and use `mmap_device_io()` for PCI I/O port BARs (`pci_asType_e_IO`) or `mmap_device_memory(..., PROT_READ | PROT_WRITE | PROT_NOCACHE, ...)` for MMIO BARs (`pci_asType_e_MEM`):

```c
if (ba->type == pci_asType_e_IO) {
    ch->is_io = true;
    ch->io_handle = mmap_device_io((size_t)ba->size, ba->addr);
    if (ch->io_handle == (uintptr_t)MAP_DEVICE_FAILED) return -1;
} else if (ba->type == pci_asType_e_MEM) {
    ch->is_io = false;
    void *p = mmap_device_memory(NULL, (size_t)ba->size,
                                 PROT_READ | PROT_WRITE | PROT_NOCACHE,
                                 0, ba->addr);
    if (p == MAP_FAILED) return -1;
    ch->mmio_base = (volatile uint8_t *)p;
}
```

### Step 4c: Handle card-specific hardware quirks

Two subtle hardware differences distinguish `mioe3680_pci` and `kvaser_pci`. Missing either one produces silent register reads or missing interrupts:

1. **4-byte register stride on `mioe3680_pci`:** QEMU's `can_mioe3680_pci.c` shifts incoming I/O addresses right by 2 (`addr >> 2`). That means SJA1000 register `r` lives at `BAR + (r * 4)` on `mioe3680_pci`, whereas on `kvaser_pci` it lives at `BAR + (r * 1)`. Parameterizing `ch->reg_stride` handles both cards cleanly in one callback:

```c
static uint8_t qnx_sja_read_reg(void *ctx, uint8_t reg)
{
    struct can_channel *ch = (struct can_channel *)ctx;
    size_t off = (size_t)reg * (size_t)ch->reg_stride;
    return ch->is_io ? in8(ch->io_handle + off) : ch->mmio_base[off];
}

static void qnx_sja_write_reg(void *ctx, uint8_t reg, uint8_t val)
{
    struct can_channel *ch = (struct can_channel *)ctx;
    size_t off = (size_t)reg * (size_t)ch->reg_stride;
    if (ch->is_io) out8(ch->io_handle + off, val);
    else ch->mmio_base[off] = val;
}
```

2. **S5920 bridge interrupt gate on `kvaser_pci`:** On `kvaser_pci`, the SJA1000 sits behind an AMCC S5920 PCI bridge on BAR0. Even after you enable `SJA_IER` on the SJA1000, the S5920 masks add-on interrupts until you set bit 13 (`S5920_INTCSR_ADDON_INT_EN = 0x2000`) in `BAR0 + 0x38`:

```c
if (is_kvaser) {
    card->s5920_io = mmap_device_io((size_t)b0->size, b0->addr);
    uint32_t intcsr = in32(card->s5920_io + S5920_REG_INTCSR);
    intcsr |= S5920_INTCSR_ADDON_INT_EN; /* 0x00002000 */
    out32(card->s5920_io + S5920_REG_INTCSR, intcsr);
}
```

---

## 5. Handle Real PCI Interrupts in User Space with `InterruptAttachEvent` (8 min)

QNX 8.0 strongly favors `InterruptAttachEvent()` over in-kernel ISR callbacks (`InterruptAttach()`). When the PCI IRQ asserts:

1. The QNX kernel masks the interrupt line and enqueues a `SIGEV_PULSE` onto your driver's private channel.
2. Your dedicated `SCHED_FIFO` Interrupt Service Thread (priority 55 in `dev_can_pci.c`) wakes from `MsgReceivePulse()`.
3. The IST drains the hardware, pushes frames into the per-channel RX ring buffer, wakes blocked readers and `poll()`/`select()` waiters, and calls `InterruptUnmask()`.

### Attaching the pulse event

```c
/* Private channel + side-channel connection for kernel IRQ pulses */
g_ist_chid = ChannelCreate(_NTO_CHF_PRIVATE);
g_ist_coid = ConnectAttach(0, 0, g_ist_chid, _NTO_SIDE_CHANNEL, 0);

struct sigevent ev;
SIGEV_PULSE_INIT(&ev, g_ist_coid, PRIO_IST_THREAD,
                 (short)(PULSE_IRQ_BASE + card->card_idx), (int)card->card_idx);
card->iid = InterruptAttachEvent((int)card->irq, &ev, 0);
```

### Three real-world interrupt pitfalls to get right

1. **Drain every shared channel BEFORE calling `InterruptUnmask()`:** On `mioe3680_pci`, both SJA1000 controllers share one level-triggered PCI INTx pin. If you unmask before draining both ch0 and ch1, the line re-triggers immediately in an interrupt storm. `ist_thread()` iterates `for (uint32_t i = 0; i < card->num_ch; i++)`, drains `SJA_IR` and the RX FIFO for each channel, and unmasks once at the end.

2. **Loop on `SJA_SR & SJA_SR_RBS`, not `SJA_RMC`:** Real SJA1000 datasheets list `SJA_RMC` (`0x1D`) as the RX message counter, but QEMU's `can_sja1000.c` does not implement reads from `SJA_RMC` and returns `0xFF`. Draining by polling `SJA_SR & SJA_SR_RBS` (`0x01`) and writing `SJA_CMR = SJA_CMR_RRB` (`0x04`) works reliably on both QEMU and real SJA1000 silicon:

```c
uint8_t ir = hw_rd(dev, SJA_IR); /* Acknowledges latched IRQ flags */
for (uint32_t guard = 0; guard < 64u; guard++) {
    uint8_t sr = hw_rd(dev, SJA_SR);
    if ((sr & SJA_SR_RBS) == 0u) break;

    struct can_frame_qnx frame;
    read_rx_fifo_head(dev, &frame);
    hw_wr(dev, SJA_CMR, SJA_CMR_RRB); /* Advance hardware RX FIFO */
    res.rx_drained++;
    if (on_rx) on_rx(cb_ctx, &frame);
}
```

3. **Never read `SJA_IR` (`0x03`) inside diagnostic register dumps:** Reading `SJA_IR` clears pending interrupt bits in hardware. If a monitoring tool calls `DCMD_CAN_GET_REGS` concurrently with traffic and reads `0x03`, it can silently swallow a `TI`, `DOI`, or `EI` interrupt. `sja1000_dump_regs()` explicitly skips `SJA_IR` (`dump->regs[SJA_IR] = 0x00u`).

### Measuring ISR-to-thread wake latency

Right before writing the TX command in `io_write()`, `dev-can-pci` stamps `card->last_tx_trigger_ns = now_ns()` with release semantics. When `ist_thread()` wakes from `MsgReceivePulse()`, it atomically exchanges `last_tx_trigger_ns`, computes `(wake_ns - trig_ns) / 1000`, and records the microsecond delta into a rolling 1,024-sample window + 8-bucket histogram (`<10`, `10-24`, `25-49`, `50-99`, `100-249`, `250-499`, `500-999`, `>=1000 us`).

---

## 6. Expose `/dev/can0` and `/dev/can1` with `resmgr_attach` and `devctl()` (6 min)

With the hardware running, wrap each channel as a standard QNX character device so any process can use `open()`, `read()`, `write()`, `poll()`, and `devctl()`.

### Wiring the resource manager

```c
dispatch_t *dpp = dispatch_create();

static resmgr_connect_funcs_t cf;
static resmgr_io_funcs_t iof;
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
iof.read      = io_read;
iof.write     = io_write;
iof.devctl    = io_devctl;
iof.notify    = io_notify;
iof.unblock   = io_unblock;
iof.close_ocb = io_close_ocb;

for (uint32_t i = 0; i < g_channel_count; i++) {
    struct can_channel *ch = &g_channels[i];
    iofunc_attr_init(&ch->attr, S_IFCHR | 0666, NULL, NULL);
    resmgr_attach(dpp, &ra, ch->pci_info.dev_path, _FTYPE_ANY, 0, &cf, &iof, ch);
}
```

Because `IOFUNC_ATTR_T` is typedef'd to `struct can_channel` (with `iofunc_attr_t attr;` as its first field), every handler receives its exact channel pointer via `ocb->attr`.

### Enforcing strict driver boundaries

Treat every `write()` and `devctl()` from user space as untrusted input. `dev-can-pci` enforces these refusals at the driver boundary and tracks each one in `struct can_stats`:

| Violation | Entry Point | Returned `errno` | Counter |
|---|---|---|---|
| `dlc > 8`, SFF `id > 0x7FF`, EFF `id > 0x1FFFFFFF`, bad TX flags, or non-multiple write size | `write()` | `EINVAL` | `invalid_rejected` |
| Unsupported bitrate (anything other than 125k / 250k / 500k / 1M bps) | `DCMD_CAN_SET_BITRATE` | `EINVAL` | `invalid_rejected` |
| TX attempted while channel is in `CAN_MODE_LISTEN_ONLY` | `write()` | `EPERM` | `listen_only_rejected` |
| TX attempted while controller is in `CAN_STATE_BUS_OFF` | `write()` | `ENETDOWN` | `bus_off_rejected` |
| Non-blocking `read()` with empty RX ring | `read()` | `EAGAIN` | (normal flow) |
| Unknown `devctl()` command | `devctl()` | `ENOTTY` | (normal flow) |

### Handling blocking `read()`, `io_unblock`, and `poll()`

When a client opens `/dev/can1` without `O_NONBLOCK` and the RX ring is empty, `io_read()` stores `{ ctp->rcvid, nbytes, ocb }` in `ch->waiters[]` and returns `_RESMGR_NOREPLY`. As soon as the IST drains a frame from the SJA1000 RX FIFO, it calls `MsgReply()` to deliver the frame directly to the waiting client and triggers `iofunc_notify_trigger(ch->notify, ..., IOFUNC_NOTIFY_INPUT)` for `poll()`/`select()` clients like `can_gateway`. Implementing `io_unblock` ensures Ctrl-C cleanly interrupts a blocked `candump` with `EINTR`.

### Control plane via `devctl()` (`qnx/can_abi.h`)

Twelve typed `devctl()` commands cover inspection and live reconfiguration without extra files or sockets:

- `DCMD_CAN_GET_PCI_INFO`, `DCMD_CAN_GET_STATS`, `DCMD_CAN_RESET_STATS`, `DCMD_CAN_GET_REGS`
- `DCMD_CAN_GET_BITRATE` / `DCMD_CAN_SET_BITRATE`
- `DCMD_CAN_GET_FILTER` / `DCMD_CAN_SET_FILTER`
- `DCMD_CAN_GET_MODE` / `DCMD_CAN_SET_MODE`
- `DCMD_CAN_BUSOFF_CTRL` (`CAN_BUSOFF_INJECT` / `CAN_BUSOFF_RECOVER`), `DCMD_CAN_FLUSH_RX`

---

## 7. Test Hardware Register Logic on macOS/Linux Without QNX SDP (4 min)

Waiting for an image rebuild and QEMU reboot just to test bit-packing math in `SJA_ACR0..3` slows iteration down. IronBus (`dev-can-pci`) isolates all SJA1000 PeliCAN register sequencing in `qnx/sja1000.c` behind a tiny 2-function hardware interface:

```c
typedef struct sja1000_hw_ops {
    uint8_t (*read_reg)(void *ctx, uint8_t reg);
    void    (*write_reg)(void *ctx, uint8_t reg, uint8_t val);
    void    *ctx;
} sja1000_hw_ops_t;
```

On QNX 8.0, `ops` points to `in8`/`out8` over PCI BARs. On macOS/Linux (and GitHub Actions), `qnx/test/sja1000_emu.c` implements a register-faithful fake SJA1000 chip bank, including MIOe-3680 stride-4 addressing, Kvaser S5920 `INTCSR` bit-13 IRQ gating, and QEMU's `SJA_RMC == 0xFF` quirk.

Run the host suite anywhere with a C11 compiler:

```sh
make -C qnx test
```

Verified host output:

```text
IronBus (dev-can-pci) host unit & SJA1000 hardware-emulator test suite
  [RUN ] test_bitrate_table_and_validation
  [PASS] test_bitrate_table_and_validation
  [RUN ] test_boundary_frame_rejection
  [PASS] test_boundary_frame_rejection
  [RUN ] test_dual_mioe3680_sff_eff_rtr_roundtrip
  [PASS] test_dual_mioe3680_sff_eff_rtr_roundtrip
  [RUN ] test_hardware_acceptance_filter_sff_and_eff
  [PASS] test_hardware_acceptance_filter_sff_and_eff
  [RUN ] test_kvaser_s5920_irq_gating
  [PASS] test_kvaser_s5920_irq_gating
  [RUN ] test_listen_only_and_bus_off_recovery
  [PASS] test_listen_only_and_bus_off_recovery
  [RUN ] test_ring_overflow_and_latency_percentiles
  [PASS] test_ring_overflow_and_latency_percentiles
  [RUN ] test_register_dump_does_not_clear_ir
  [PASS] test_register_dump_does_not_clear_ir
ALL 8 TESTS PASSED
```

---

## 8. End-to-End Verification on QNX 8.0 (5 min)

With QNX 8.0 booted via `./scripts/run.sh`, you can verify the live driver from both the QNX shell and the host HTTP/web analyzer.

### 8a. Interactive CLI checks inside QNX 8.0

```sh
# Confirm both PCI SJA1000 channels attached with BARs and IRQs
/system/pcican/canstat /dev/can0 -r
/system/pcican/canstat /dev/can1

# Listen on /dev/can1 for 3 frames while sending SFF, EFF, and RTR from /dev/can0
/system/pcican/candump /dev/can1 -n 3 &
/system/pcican/cansend /dev/can0 123#DEADBEEF01020304
/system/pcican/cansend /dev/can0 18DAF110#02010D00 -e
/system/pcican/cansend /dev/can0 3A5#R4
```

### 8b. Hardware acceptance filter gotcha (`AMR2 = 0xFF`, `AMR3 = 0xFF`)

In SJA1000 PeliCAN Single Filter Mode (`MOD.AFM = 1`) for 11-bit Standard frames, `ACR0..1`/`AMR0..1` filter the 11-bit ID and RTR bit, while **`ACR2..3`/`AMR2..3` filter payload bytes `data[0]` and `data[1]`**. If you leave `AMR2` and `AMR3` at `0x00`, the silicon silently drops every SFF frame whose first two payload bytes are non-zero.

`sja1000_encode_filter()` sets `AMR2 = 0xFF` and `AMR3 = 0xFF` for ID-only SFF filtering (remember: in SJA1000 mask registers, bit `1` means "don't care", the inverse of typical software masks). Test it live via `can_gateway`:

```sh
# Programs /dev/can1 for 0x120/0x7F0, sends 0x123, 0x456, 0x12A, 0x700 from /dev/can0,
# verifies 2 pass (0x123, 0x12A) and 2 are dropped in hardware (0x456, 0x700)
curl -fsS -X POST http://127.0.0.1:8080/api/test/filter
```

### 8c. Automated full verification and offline evidence report

From the host, run the automated verifier against a fresh QNX boot. In particular, reboot if you ran the interactive RTR send above: on QEMU versions through 10.2, an RTR receive can leave the emulated FIFO out of sync. The verifier sends its RTR sample last. It captures seven checks, including fresh SFF/EFF/RTR receives on channel 1, four boundary `EINVAL` rejections, a complete 100-frame burst, and Bus-Off refusal and recovery.

```sh
capture=$(mktemp -d)
./scripts/verify-qnx.sh "$capture/run.json"
```

You can inspect live bus traffic, histograms, and non-destructive register dumps in the browser at `http://127.0.0.1:3000` (started automatically by `./scripts/run.sh`, or manually with `node web/server.mjs`). After verification succeeds, embed the new capture in a copy of the report so the repository's archive stays intact:

```sh
cp web/evidence.html "$capture/evidence.html" &&
  node scripts/embed-evidence.mjs "$capture/run.json" "$capture/evidence.html"
```

Open `evidence.html` in the capture directory in your browser; the report works offline.

---

## Where to Go Next

- **Inspect the full driver source:** `qnx/dev_can_pci.c` (QNX PCI/IRQ/resmgr layer), `qnx/sja1000.c` (portable SJA1000 PeliCAN core), `qnx/can_abi.h` (POSIX frame and `devctl()` ABI).
- **Try Kvaser PCICANx:** Boot with `CAN_CARD=kvaser_pci ./scripts/run.sh` and watch `canstat /dev/can0` report `VID=0x10E8 DID=0x8406`, `stride=1`, and `S5920 INTCSR` with bit 13 enabled.
- **QNX 8.0 Official Documentation:**
  - [PCI Server & `<pci/pci.h>` Reference](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.pci/topic/about.html)
  - [`InterruptAttachEvent()`](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/i/interruptattachevent.html)
  - [Writing a Resource Manager](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.resmgr/topic/about.html)
  - [`mmap_device_io()`](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/m/mmap_device_io.html)

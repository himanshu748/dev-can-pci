# IronBus (`dev-can-pci`) Driver Architecture & API Contract (Frozen)

This document defines the hardware register interface, QNX OS 8.0 `/dev/can*` POSIX + `devctl()` ABI, `can_gateway` HTTP/JSON API, and `verify-qnx.sh` evidence schema implemented in `dev-can-pci`.

---

## 1. Verified Stock QEMU PCI CAN Hardware Targets

Verified against upstream QEMU `hw/net/can/can_mioe3680_pci.c`, `can_kvaser_pci.c`, `can_sja1000.c`, and live `qemu-system-x86_64` `info pci`:

| Card | PCI VID:DID | Class | Channels | BAR Layout | Register Stride | Bridge IRQ Gate | Stock QEMU CLI |
|---|---|---|---|---|---|---|---|
| **Advantech MIOe-3680** (`mioe3680_pci`, default) | `0x13FE:0xC302` | `0x000C09` | 2 (`/dev/can0`, `/dev/can1`) | BAR0 = SJA1000 ch0 (`IO`, `0x400`), BAR1 = SJA1000 ch1 (`IO`, `0x400`) | **4 bytes** (`reg << 2`, 8-bit `in8`/`out8`) | None (both chips share PCI INTx pin A) | `-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0` |
| **Kvaser PCICANx** (`kvaser_pci`) | `0x10E8:0x8406` | `0x00FF00` | 1 per card | BAR0 = S5920 bridge (`IO`, `0x80`), BAR1 = SJA1000 (`IO`, `0x80`), BAR2 = Xilinx (`IO`, `0x08`) | **1 byte** (`reg * 1`, 8-bit `in8`/`out8`) | **Required:** `out32(BAR0 + 0x38, INTCSR \| 0x2000)` (`S5920_INTCSR_ADDON_INT_EN`) | `-object can-bus,id=bus0 -device kvaser_pci,canbus=bus0` |

### Critical Hardware & QEMU Implementation Notes
1. **QEMU QOM Object ID Quirk:** For `mioe3680_pci`, the `-object can-bus` `id=` MUST NOT be `canbus0` or `canbus1` because `mioe3680_pci` declares QOM link properties named `canbus0` and `canbus1`. Using `id=bus0` (`-object can-bus,id=bus0 -device mioe3680_pci,canbus0=bus0,canbus1=bus0`) avoids QOM path ambiguity.
2. **SJA1000 RX FIFO Draining:** QEMU's `can_sja1000.c` returns `0xFF` on reads to `SJA_RMC` (`0x1D`). `dev-can-pci` drains all received frames by looping on `SJA_SR & SJA_SR_RBS` (`0x01`) and issuing `SJA_CMR = SJA_CMR_RRB` (`0x04`) per frame.
3. **Shared Level-Triggered PCI IRQ:** On `mioe3680_pci`, both SJA1000 channels share a single PCI INTx vector. The `SCHED_FIFO` Interrupt Service Thread drains BOTH channels' `SJA_IR` and RX FIFOs before calling `InterruptUnmask()`.
4. **SJA1000 Single Filter Mode (`AFM=1`) SFF Data Masking:** In PeliCAN Single Filter Mode for 11-bit SFF frames, `ACR2/AMR2` and `ACR3/AMR3` filter payload bytes `data[0]` and `data[1]`. `sja1000_encode_filter()` sets `AMR2 = 0xFF` and `AMR3 = 0xFF` so ID-only SFF filtering accepts all payload bytes.
5. **Non-Destructive Register Dumps:** Reading `SJA_IR` (`0x03`) clears pending interrupt flags in hardware. `DCMD_CAN_GET_REGS` deliberately skips reading `0x03` so diagnostic snapshots never swallow an interrupt.

---

## 2. QNX OS 8.0 Driver Architecture (`dev-can-pci`)

- **PCI Discovery (`-lpci`, `<pci/pci.h>`):** `pci_device_find()` -> `pci_device_attach(..., pci_attachFlags_EXCLUSIVE_OWNER, ...)` -> `pci_device_read_ba()` -> `pci_device_read_irq()` -> `pci_device_read_cmd()` / `pci_device_write_cmd()` (enables I/O/MEM decode and clears `PCI_CMD_INTX_DIS`).
- **Privileges & Register Mapping:** `ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(_NTO_IO_LEVEL_1 | _NTO_TCTL_IO_LEVEL_INHERIT))`, `mmap_device_io()` / `mmap_device_memory()`, `<hw/inout.h>` `in8`/`out8`/`in32`/`out32`.
- **Interrupt Path (QNX 8.0 Native):** `InterruptAttachEvent(irq, &sigev_pulse, 0)` delivers a kernel `SIGEV_PULSE` to a dedicated `SCHED_FIFO` (priority 55) Interrupt Service Thread (`MsgReceivePulse`), which records hardware-trigger-to-IST wake latency (`clock_gettime(CLOCK_MONOTONIC)`), drains hardware RX FIFOs into a 512-frame per-channel ring buffer, wakes blocked readers + `iofunc_notify_trigger()`, and calls `InterruptUnmask()`.
- **POSIX Namespace:** `resmgr_attach()` publishes `/dev/can0` and `/dev/can1` (`S_IFCHR | 0666`) with `io_read` (blocking & `O_NONBLOCK`), `io_write`, `io_devctl`, `io_notify` (`poll`/`select`), `io_unblock`, and `io_close_ocb`.
- **Strict Separation:** CLI tools (`cansend`, `candump`, `canstat`) and `can_gateway` communicate ONLY through `/dev/can0` and `/dev/can1` using POSIX I/O and `devctl()`.

---

## 3. `/dev/can*` POSIX & `devctl()` ABI (`qnx/can_abi.h`)

### `read()` / `write()` Frame Format (`struct can_frame_qnx`, 32 bytes)
```c
struct can_frame_qnx {
    uint32_t id;           /* 11-bit SFF (0..0x7FF) or 29-bit EFF (0..0x1FFFFFFF) */
    uint8_t  dlc;          /* 0..8 */
    uint8_t  pad[3];
    uint32_t flags;        /* CAN_FLAG_EFF (0x1), CAN_FLAG_RTR (0x2), CAN_FLAG_ERR (0x4), CAN_FLAG_TX (0x8) */
    uint32_t seq;          /* Per-channel monotonic RX sequence number */
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC nanoseconds */
    uint8_t  data[8];
};
```

### Refusal & Boundary Error Codes
| Condition | Operation | `errno` / Return | Counter Incremented |
|---|---|---|---|
| `dlc > 8`, SFF `id > 0x7FF`, EFF `id > 0x1FFFFFFF`, invalid TX flags, bad write length | `write()` | `EINVAL` | `invalid_rejected` |
| Unsupported bitrate (not `125000`/`250000`/`500000`/`1000000`), invalid filter/mode/action | `devctl()` | `EINVAL` | `invalid_rejected` |
| TX attempted while channel is in `CAN_MODE_LISTEN_ONLY` | `write()` | `EPERM` | `listen_only_rejected` |
| TX attempted while controller state is `CAN_STATE_BUS_OFF` | `write()` | `ENETDOWN` | `bus_off_rejected` |
| Non-blocking `read()` when RX ring is empty | `read()` | `EAGAIN` | — |
| Unknown `devctl()` code | `devctl()` | `ENOTTY` | — |

### `devctl()` Commands (`_DCMD_MISC`, `0x40..0x4B`)
| Command | Direction | Payload Type | Description |
|---|---|---|---|
| `DCMD_CAN_GET_PCI_INFO` | `FROM` | `struct can_pci_info` | Card name, `/dev/canN`, VID/DID, BDF, BAR index/type/addr/size, stride, IRQ, S5920 INTCSR |
| `DCMD_CAN_GET_STATS` | `FROM` | `struct can_stats` | TX/RX/IRQ/error/rejection/bus-off counts, state, mode, bitrate, HW SR/TXERR/RXERR/ECC, `isr_latency` (min/p50/p95/p99/max + 8 buckets) |
| `DCMD_CAN_RESET_STATS` | `NONE` | — | Resets per-channel counters and ISR latency tracker |
| `DCMD_CAN_GET_BITRATE` | `FROM` | `struct can_bitrate_cfg` | Current bitrate and 16 MHz XTAL `BTR0`/`BTR1` |
| `DCMD_CAN_SET_BITRATE` | `TO` | `struct can_bitrate_cfg` | Programs `125000`, `250000`, `500000`, or `1000000` bps |
| `DCMD_CAN_GET_FILTER` | `FROM` | `struct can_filter_cfg` | Active acceptance filter config plus encoded `ACR[4]` / `AMR[4]` |
| `DCMD_CAN_SET_FILTER` | `TO` | `struct can_filter_cfg` | Programs SJA1000 hardware acceptance filter (`mask`: 1 = must match, 0 = don't care) |
| `DCMD_CAN_GET_MODE` | `FROM` | `uint32_t` | `CAN_MODE_NORMAL` (0), `CAN_MODE_LISTEN_ONLY` (1), `CAN_MODE_SELF_TEST` (2) |
| `DCMD_CAN_SET_MODE` | `TO` | `uint32_t` | Switches SJA1000 operating mode |
| `DCMD_CAN_GET_REGS` | `FROM` | `struct can_reg_dump` | 32-byte SJA1000 register snapshot (`0x00..0x1F`) + shadow `ACR`/`AMR`/`BTR0`/`BTR1`/`OCR`/`CDR` |
| `DCMD_CAN_BUSOFF_CTRL` | `TOFROM` | `struct can_busoff_cmd` | `CAN_BUSOFF_INJECT` (1) or `CAN_BUSOFF_RECOVER` (0); returns `recovery_us` |
| `DCMD_CAN_FLUSH_RX` | `NONE` | — | Clears buffered RX ring frames |

---

## 4. `can_gateway` HTTP/JSON API (Default `:8080`)

All responses include `Content-Type: application/json`, `Access-Control-Allow-Origin: *`, and `Cache-Control: no-store`. `OPTIONS` preflight returns `204 No Content`. Error responses return HTTP `400` with `{"ok":false,"errno":<int>,"error":"<strerror>","detail":"<msg>"}`.

### Read Endpoints (`GET`)

1. **`GET /api/status`**
   ```json
   {
     "ok": true,
     "uptime_ms": 12450,
     "os": { "sysname": "QNX", "release": "8.0.0", "version": "...", "machine": "x86_64", "cpus": 4 },
     "channel_count": 2,
     "channels": [
       {
         "index": 0,
         "path": "/dev/can0",
         "card": "mioe3680_pci",
         "pci": {
           "vid": "0x13FE", "did": "0xC302", "bdf": "00:04.0",
           "bus": 0, "dev": 4, "func": 0, "channel": 0,
           "bar_index": 0, "bar_type": "IO", "bar_addr": "0xC000", "bar_size": 1024,
           "reg_stride": 4, "irq": 11, "has_s5920": false, "s5920_intcsr": "0x00000000"
         },
         "config": {
           "bitrate": 500000, "btr0": "0x00", "btr1": "0x1C", "mode": "normal",
           "filter": {
             "enabled": false, "extended": false, "single_mode": true, "rtr_match": 0,
             "code": "0x0", "mask": "0x0",
             "acr": ["00","00","00","00"], "amr": ["FF","FF","FF","FF"]
           }
         },
         "stats": {
           "state": "error_active",
           "tx_frames": 105, "rx_frames": 0,
           "tx_errors": 0, "rx_errors": 0, "rx_overruns": 0, "rx_ring_drops": 0,
           "invalid_rejected": 4, "listen_only_rejected": 0, "bus_off_rejected": 1,
           "irq_count": 105, "rx_irqs": 0, "tx_irqs": 105,
           "bus_off_events": 1, "bus_off_recoveries": 1, "rx_queue_depth": 0,
           "hw_sr": "0x3C", "hw_txerr": 0, "hw_rxerr": 0, "hw_ecc": "0x00",
           "isr_latency": {
             "samples": 105, "min_us": 12, "p50_us": 28, "p95_us": 64, "p99_us": 92,
             "max_us": 115, "last_us": 24,
             "buckets": [0, 38, 45, 19, 3, 0, 0, 0]
           }
         }
       }
     ]
   }
   ```
   Latency bucket edges (microseconds): `[<10, 10-24, 25-49, 50-99, 100-249, 250-499, 500-999, >=1000]`.

2. **`GET /api/frames?since=<gw_seq>&limit=<1..256>`**
   Returns `{ "ok": true, "latest_seq": <u64>, "frames": [ { "gw_seq", "ch", "dir": "tx"|"rx", "id": "0x123", "id_num": 291, "eff": false, "rtr": false, "dlc": 8, "data": "DEADBEEF01020304", "drv_seq": 1, "timestamp_ns": 123456789 } ] }`.

3. **`GET /api/regs?ch=<0|1>`**
   Returns `{ "ok": true, "ch": 0, "regs": [32 uint8s], "named": { "MOD", "SR", "IER", "BTR0", "BTR1", "OCR", "CDR", "RXERR", "TXERR", "ECC" }, "acr": [...], "amr": [...] }`.

### Control & Test Endpoints (`POST`)

- `POST /api/tx?ch=<0|1>&id=<hex>&data=<hex>&eff=<0|1>&rtr=<0|1>&dlc=<n>`
- `POST /api/config/bitrate?ch=<0|1>&bitrate=<125000|250000|500000|1000000>`
- `POST /api/config/filter?ch=<0|1>&enabled=<0|1>&code=<hex>&mask=<hex>&eff=<0|1>&single=<0|1>&rtr=<0|1|2>`
- `POST /api/config/mode?ch=<0|1>&mode=<normal|listen_only|self_test>`
- `POST /api/busoff?ch=<0|1>&action=<inject|recover>`
- `POST /api/reset-stats?ch=<0|1|all>`
- `POST /api/test/burst?count=<1..200>&id=<hex>` -> `{ ok, sent, received, lost, elapsed_us, rx_irq_count, rx_isr_latency }`
- `POST /api/test/filter` -> `{ ok, filter_code, filter_mask, acr, amr, sent_ids, received_count, hw_filtered_dropped, received_ids }`
- `POST /api/test/invalid` -> `{ ok, cases: [{name, errno, rejected}...], invalid_rejected_delta }`
- `POST /api/test/busoff` -> `{ ok, tx_during_busoff_errno, tx_during_busoff_refused, recovery_us, post_recovery_tx_ok, post_recovery_rx_count, state, bus_off_events, bus_off_recoveries }`

---

## 5. Build, Boot, & Verification Commands

- **Host unit + SJA1000 hardware emulator tests (macOS/Linux/CI):**
  ```bash
  make -C qnx test
  ```
- **QNX 8.0 x86_64 image build (requires QNX SDP 8.0):**
  ```bash
  ./scripts/build-image.sh
  ```
- **Boot stock QEMU with `mioe3680_pci` (or `CAN_CARD=kvaser_pci`):**
  ```bash
  ./scripts/run.sh
  ```
- **Automated live QNX 8.0 verification -> new `run.json` (existing files are not overwritten):**
  ```bash
  ./scripts/verify-qnx.sh run.json
  ```
  `BURST_COUNT` defaults to 100 and accepts 1–200; the burst only passes when all requested frames were sent and received. The `sff_eff_rtr_tx` key retains its schema 1 name but now also requires a matching fresh RX frame on `/dev/can1` for each TX. The archived report predates these checks.
  `run.json` top-level keys: `schema_version`, `captured_utc`, `all_passed`, `checks` (`qnx_8_0_os`, `dual_pci_channels`, `sff_eff_rtr_tx`, `hardware_acceptance_filter`, `invalid_boundary_rejection`, `burst_irq_roundtrip`, `bus_off_recovery`), `os`, `channels_before`, `channels_after`, `regs_ch0`, `regs_ch1`, `sample_frames`, `test_filter`, `test_invalid`, `test_burst`, `test_busoff`.

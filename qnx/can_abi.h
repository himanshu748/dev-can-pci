/*
 * IronBus (dev-can-pci): Shared CAN frame, configuration, telemetry, and QNX devctl() ABI.
 * Portable between QNX OS 8.0 target and POSIX host unit tests.
 */
#ifndef QNX_PCICAN_ABI_H
#define QNX_PCICAN_ABI_H

#include <stdint.h>
#include <stddef.h>

#ifdef __QNXNTO__
#include <devctl.h>
#else
/* Host-side compatibility definitions matching QNX <devctl.h> bit layout */
#ifndef _DCMD_MISC
#define _DCMD_MISC 5
#endif
#ifndef _POSIX_DEVDIR_NONE
#define _POSIX_DEVDIR_NONE   0x00000000u
#define _POSIX_DEVDIR_TO     0x80000000u
#define _POSIX_DEVDIR_FROM   0x40000000u
#define _POSIX_DEVDIR_TOFROM (_POSIX_DEVDIR_TO | _POSIX_DEVDIR_FROM)
#endif
#ifndef __DIOF
#define __DIOF(cls, cmd, data)  (int)(((unsigned)sizeof(data) << 16) | ((unsigned)(cls) << 8) | (unsigned)(cmd) | _POSIX_DEVDIR_FROM)
#define __DIOT(cls, cmd, data)  (int)(((unsigned)sizeof(data) << 16) | ((unsigned)(cls) << 8) | (unsigned)(cmd) | _POSIX_DEVDIR_TO)
#define __DIOTF(cls, cmd, data) (int)(((unsigned)sizeof(data) << 16) | ((unsigned)(cls) << 8) | (unsigned)(cmd) | _POSIX_DEVDIR_TOFROM)
#define __DION(cls, cmd)        (int)(((unsigned)(cls) << 8) | (unsigned)(cmd) | _POSIX_DEVDIR_NONE)
#endif
#endif /* __QNXNTO__ */

#ifdef __cplusplus
extern "C" {
#endif

/* Frame flags */
#define CAN_FLAG_EFF    0x00000001u /* 29-bit Extended Frame Format */
#define CAN_FLAG_RTR    0x00000002u /* Remote Transmission Request */
#define CAN_FLAG_ERR    0x00000004u /* Error / status notification frame */
#define CAN_FLAG_TX     0x00000008u /* Transmitted frame marker */
#define CAN_FLAG_VALID_TX_MASK (CAN_FLAG_EFF | CAN_FLAG_RTR)

/* CAN 2.0A / 2.0B bounds */
#define CAN_SFF_MAX_ID  0x000007FFu
#define CAN_EFF_MAX_ID  0x1FFFFFFFu
#define CAN_MAX_DLC     8u

/* Supported standard CAN bitrates (bps) for 16 MHz SJA1000 XTAL */
#define CAN_BITRATE_125K  125000u
#define CAN_BITRATE_250K  250000u
#define CAN_BITRATE_500K  500000u
#define CAN_BITRATE_1000K 1000000u

/* Operating modes */
enum can_mode {
    CAN_MODE_NORMAL      = 0,
    CAN_MODE_LISTEN_ONLY = 1,
    CAN_MODE_SELF_TEST   = 2,
    CAN_MODE_RESET       = 3  /* Read-only diagnostic state (cannot be directly selected via SET_MODE) */
};

/* Controller error states */
enum can_ctrl_state {
    CAN_STATE_ERROR_ACTIVE  = 0,
    CAN_STATE_ERROR_WARNING = 1,
    CAN_STATE_ERROR_PASSIVE = 2,
    CAN_STATE_BUS_OFF       = 3
};

/* Bus-off control actions */
enum can_busoff_action {
    CAN_BUSOFF_RECOVER = 0,
    CAN_BUSOFF_INJECT  = 1
};

/* Canonical CAN frame transferred over read()/write() on /dev/can* */
struct can_frame_qnx {
    uint32_t id;           /* 11-bit SFF (0..0x7FF) or 29-bit EFF (0..0x1FFFFFFF) */
    uint8_t  dlc;          /* Payload byte count: 0..8 */
    uint8_t  pad[3];       /* Reserved, must be 0 */
    uint32_t flags;        /* CAN_FLAG_* bitmask */
    uint32_t seq;          /* Per-channel monotonic sequence number assigned by driver */
    uint64_t timestamp_ns; /* CLOCK_MONOTONIC timestamp in nanoseconds */
    uint8_t  data[8];      /* Payload bytes 0..dlc-1 */
};

/* Bitrate & SJA1000 BTR0/BTR1 configuration */
struct can_bitrate_cfg {
    uint32_t bitrate;      /* 125000, 250000, 500000, or 1000000 */
    uint8_t  btr0;         /* Derived SJA1000 BTR0 (16 MHz XTAL) */
    uint8_t  btr1;         /* Derived SJA1000 BTR1 (16 MHz XTAL) */
    uint8_t  pad[2];
};

/* SJA1000 PeliCAN hardware acceptance filter configuration */
struct can_filter_cfg {
    uint32_t code;         /* Target CAN ID (11-bit SFF or 29-bit EFF) */
    uint32_t mask;         /* Match bitmask: 1 = bit must match code, 0 = don't care */
    uint8_t  extended;     /* 0 = 11-bit SFF filter, 1 = 29-bit EFF filter */
    uint8_t  single_mode;  /* 1 = SJA1000 Single Filter Mode (AFM=1), 0 = Dual Filter Mode */
    uint8_t  rtr_match;    /* 0 = don't care, 1 = data only (RTR=0), 2 = remote only (RTR=1) */
    uint8_t  enabled;      /* 0 = open/accept-all (AMR=0xFF), 1 = active hardware filter */
    uint8_t  acr[4];       /* Read-only: encoded SJA1000 ACR0..ACR3 bytes programmed to hardware */
    uint8_t  amr[4];       /* Read-only: encoded SJA1000 AMR0..AMR3 bytes programmed to hardware */
};

/* PCI hardware attachment metadata for a /dev/can* channel */
struct can_pci_info {
    char     card_name[32]; /* "mioe3680_pci" or "kvaser_pci" */
    char     dev_path[32];  /* "/dev/can0", "/dev/can1", ... */
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t  bus;
    uint8_t  dev;
    uint8_t  func;
    uint8_t  channel;       /* Channel index on card (0 or 1) */
    uint8_t  bar_index;     /* PCI BAR index mapped for this SJA1000 */
    uint8_t  bar_is_io;     /* 1 = PCI I/O port space, 0 = PCI MMIO */
    uint8_t  reg_stride;    /* Register byte stride (4 for mioe3680_pci, 1 for kvaser_pci) */
    uint8_t  has_s5920;     /* 1 = Kvaser S5920 bridge present on BAR0 */
    uint64_t bar_addr;      /* Physical / I/O base address assigned by PCI server */
    uint64_t bar_size;      /* BAR region size in bytes */
    uint32_t irq;           /* System IRQ vector from pci_device_read_irq() */
    uint32_t s5920_intcsr;  /* S5920 INTCSR value (kvaser_pci only) */
};

/* Latency histogram bucket upper bounds (microseconds):
 * [0]: <10, [1]: 10..24, [2]: 25..49, [3]: 50..99,
 * [4]: 100..249, [5]: 250..499, [6]: 500..999, [7]: >=1000
 */
#define CAN_LAT_BUCKETS 8u

struct can_latency_stats {
    uint64_t samples;
    uint64_t min_us;
    uint64_t p50_us;
    uint64_t p95_us;
    uint64_t p99_us;
    uint64_t max_us;
    uint64_t last_us;
    uint64_t buckets[CAN_LAT_BUCKETS];
};

/* Per-channel driver & hardware counters */
struct can_stats {
    uint64_t tx_frames;
    uint64_t rx_frames;
    uint64_t tx_errors;
    uint64_t rx_errors;
    uint64_t rx_overruns;
    uint64_t rx_ring_drops;
    uint64_t invalid_rejected;     /* Boundary validation refusals (EINVAL) */
    uint64_t listen_only_rejected; /* TX refusals while in listen-only mode (EPERM) */
    uint64_t bus_off_rejected;     /* TX refusals while bus-off (ENETDOWN) */
    uint64_t irq_count;
    uint64_t rx_irqs;
    uint64_t tx_irqs;
    uint64_t bus_off_events;
    uint64_t bus_off_recoveries;
    uint32_t state;                /* enum can_ctrl_state */
    uint32_t mode;                 /* enum can_mode */
    uint32_t bitrate;
    uint32_t rx_queue_depth;       /* Current buffered RX frames awaiting read() */
    uint8_t  hw_txerr;             /* SJA1000 TXERR register */
    uint8_t  hw_rxerr;             /* SJA1000 RXERR register */
    uint8_t  hw_ecc;               /* SJA1000 ECC register */
    uint8_t  hw_sr;                /* SJA1000 SR register */
    struct can_latency_stats isr_latency;
};

/* Snapshot of SJA1000 PeliCAN register space (0x00..0x1F) + shadow reset-mode regs */
struct can_reg_dump {
    uint8_t regs[32];
    uint8_t acr[4];
    uint8_t amr[4];
    uint8_t btr0;
    uint8_t btr1;
    uint8_t ocr;
    uint8_t cdr;
};

/* Bus-off inject / deterministic recovery request & response */
struct can_busoff_cmd {
    uint32_t action;      /* CAN_BUSOFF_RECOVER or CAN_BUSOFF_INJECT */
    uint32_t recovery_us; /* Output: recovery duration in microseconds */
};

/* QNX devctl() command codes (class _DCMD_MISC, subcommands 0x40..0x4B) */
#define DCMD_CAN_GET_PCI_INFO __DIOF(_DCMD_MISC, 0x40, struct can_pci_info)
#define DCMD_CAN_GET_STATS    __DIOF(_DCMD_MISC, 0x41, struct can_stats)
#define DCMD_CAN_RESET_STATS  __DION(_DCMD_MISC, 0x42)
#define DCMD_CAN_GET_BITRATE  __DIOF(_DCMD_MISC, 0x43, struct can_bitrate_cfg)
#define DCMD_CAN_SET_BITRATE  __DIOT(_DCMD_MISC, 0x44, struct can_bitrate_cfg)
#define DCMD_CAN_GET_FILTER   __DIOF(_DCMD_MISC, 0x45, struct can_filter_cfg)
#define DCMD_CAN_SET_FILTER   __DIOT(_DCMD_MISC, 0x46, struct can_filter_cfg)
#define DCMD_CAN_GET_MODE     __DIOF(_DCMD_MISC, 0x47, uint32_t)
#define DCMD_CAN_SET_MODE     __DIOT(_DCMD_MISC, 0x48, uint32_t)
#define DCMD_CAN_GET_REGS     __DIOF(_DCMD_MISC, 0x49, struct can_reg_dump)
#define DCMD_CAN_BUSOFF_CTRL  __DIOTF(_DCMD_MISC, 0x4A, struct can_busoff_cmd)
#define DCMD_CAN_FLUSH_RX     __DION(_DCMD_MISC, 0x4B)

#ifdef __cplusplus
}
#endif

#endif /* QNX_PCICAN_ABI_H */

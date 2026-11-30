/*
 * dev-can-pci: Genuine hardware-register QNX OS 8.0 PCI CAN driver & /dev/can* resource manager.
 *
 * Targets stock QEMU built-in SJA1000 PCI CAN adapters (zero QEMU patches):
 *   - Advantech MIOe-3680 (VID 0x13FE, DID 0xC302): dual SJA1000 on BAR0 & BAR1 (stride 4, I/O space)
 *   - Kvaser PCICANx      (VID 0x10E8, DID 0x8406): S5920 bridge BAR0 + SJA1000 BAR1 (stride 1, I/O space)
 *
 * Uses native QNX 8.0 DDK & microkernel interfaces:
 *   - PCI server discovery & ownership: pci_device_find, pci_device_attach, pci_device_read_ba,
 *     pci_device_read_irq, pci_device_read_cmd, pci_device_write_cmd (-lpci)
 *   - Hardware I/O mapping: ThreadCtl(_NTO_TCTL_IO_LEVEL), mmap_device_io / mmap_device_memory, in8/out8/in32/out32
 *   - Interrupt handling: InterruptAttachEvent (SIGEV_PULSE) -> SCHED_FIFO IST thread + InterruptUnmask
 *   - POSIX device namespace: resmgr_attach (/dev/can0, /dev/can1, ...), iofunc_*, blocking read/unblock,
 *     iofunc_notify (poll/select), and structured devctl() control plane.
 */
struct can_channel;
struct _iofunc_ocb;
#define IOFUNC_ATTR_T   struct can_channel
#define RESMGR_HANDLE_T struct can_channel
#define IOFUNC_OCB_T    struct _iofunc_ocb
#define RESMGR_OCB_T    struct _iofunc_ocb

#include <errno.h>
#include <fcntl.h>
#include <hw/inout.h>
#include <pci/pci.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

#include "can_abi.h"
#include "can_ring.h"
#include "sja1000.h"

#define MAX_PCI_CARDS     4u
#define MAX_CAN_CHANNELS  8u
#define MAX_READ_WAITERS  16u
#define PRIO_IST_THREAD   55
#define PRIO_RESMGR       25
#define PULSE_IRQ_BASE    (_PULSE_CODE_MINAVAIL + 1)

/* PCI command register bits */
#define PCI_CMD_IO_EN     0x0001u
#define PCI_CMD_MEM_EN    0x0002u
#define PCI_CMD_INTX_DIS  0x0400u

typedef struct read_waiter {
    rcvid_t      rcvid;
    size_t       nbytes;
    iofunc_ocb_t *ocb;
} read_waiter_t;

typedef struct pci_can_card pci_can_card_t;

struct can_channel {
    iofunc_attr_t       attr; /* Must be first for IOFUNC_ATTR_T */
    pthread_mutex_t     mu;
    pci_can_card_t     *card;
    uint32_t            global_idx;
    struct can_pci_info pci_info;

    /* Mapped hardware register access */
    uintptr_t           io_handle;
    volatile uint8_t   *mmio_base;
    bool                is_io;
    uint8_t             reg_stride;

    /* Portable SJA1000 core & queues */
    sja1000_dev_t       sja;
    can_ring_t          rx_ring;
    can_lat_tracker_t   lat;
    uint32_t            rx_seq;

    /* Per-channel counters */
    uint64_t            tx_frames;
    uint64_t            rx_frames;
    uint64_t            tx_errors;
    uint64_t            rx_errors;
    uint64_t            rx_overruns;
    uint64_t            invalid_rejected;
    uint64_t            listen_only_rejected;
    uint64_t            bus_off_rejected;
    uint64_t            irq_count;
    uint64_t            rx_irqs;
    uint64_t            tx_irqs;
    uint64_t            bus_off_events;
    uint64_t            bus_off_recoveries;

    /* Notification & blocked reader state */
    iofunc_notify_t     notify[3];
    read_waiter_t       waiters[MAX_READ_WAITERS];
    uint32_t            waiter_count;
};

struct pci_can_card {
    pci_bdf_t       bdf;
    pci_devhdl_t    hdl;
    pci_irq_t       irq;
    int             iid;
    uint16_t        vid;
    uint16_t        did;
    bool            is_kvaser;
    uintptr_t       s5920_io;
    uint32_t        s5920_intcsr;
    uint32_t        card_idx;
    struct can_channel *ch[2];
    uint32_t        num_ch;

    /* Timestamp of most recent TX trigger on this card for hardware IRQ wake latency */
    volatile uint64_t last_tx_trigger_ns;
};

static pci_can_card_t     g_cards[MAX_PCI_CARDS];
static uint32_t           g_card_count = 0;
static struct can_channel g_channels[MAX_CAN_CHANNELS];
static uint32_t           g_channel_count = 0;
static int                g_ist_chid = -1;
static int                g_ist_coid = -1;
static volatile sig_atomic_t g_running = 1;
static bool               g_verbose = false;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void log_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[dev-can-pci] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void set_thread_fifo(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

/* SJA1000 hardware register callbacks */
static uint8_t qnx_sja_read_reg(void *ctx, uint8_t reg)
{
    struct can_channel *ch = (struct can_channel *)ctx;
    size_t off = (size_t)reg * (size_t)ch->reg_stride;
    if (ch->is_io) {
        return in8(ch->io_handle + off);
    }
    return ch->mmio_base[off];
}

static void qnx_sja_write_reg(void *ctx, uint8_t reg, uint8_t val)
{
    struct can_channel *ch = (struct can_channel *)ctx;
    size_t off = (size_t)reg * (size_t)ch->reg_stride;
    if (ch->is_io) {
        out8(ch->io_handle + off, val);
    } else {
        ch->mmio_base[off] = val;
    }
}

static void wake_blocked_readers_locked(struct can_channel *ch)
{
    while (ch->waiter_count > 0u && can_ring_count(&ch->rx_ring) > 0u) {
        read_waiter_t w = ch->waiters[0];
        if (ch->waiter_count > 1u) {
            memmove(&ch->waiters[0], &ch->waiters[1],
                    (size_t)(ch->waiter_count - 1u) * sizeof(read_waiter_t));
        }
        ch->waiter_count--;

        size_t max_frames = w.nbytes / sizeof(struct can_frame_qnx);
        if (max_frames == 0u) {
            MsgError(w.rcvid, EINVAL);
            continue;
        }
        if (max_frames > 16u) max_frames = 16u;

        struct can_frame_qnx batch[16];
        size_t n = 0;
        while (n < max_frames && can_ring_pop(&ch->rx_ring, &batch[n])) {
            n++;
        }
        if (n > 0u) {
            size_t nb = n * sizeof(struct can_frame_qnx);
            MsgReply(w.rcvid, (long)nb, batch, nb);
        }
    }
}

static void on_sja_rx_frame(void *cb_ctx, const struct can_frame_qnx *raw)
{
    struct can_channel *ch = (struct can_channel *)cb_ctx;
    struct can_frame_qnx fr = *raw;
    fr.seq = ++ch->rx_seq;
    fr.timestamp_ns = now_ns();
    ch->rx_frames++;
    (void)can_ring_push(&ch->rx_ring, &fr);
}

/* High-priority SCHED_FIFO Interrupt Service Thread receiving kernel SIGEV_PULSE */
static void *ist_thread(void *arg)
{
    (void)arg;
    set_thread_fifo(PRIO_IST_THREAD);
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL, (void *)(uintptr_t)_NTO_IO_LEVEL_1) == -1) {
        log_msg("IST ThreadCtl(_NTO_TCTL_IO_LEVEL) failed: %s", strerror(errno));
    }

    struct _pulse pulse;
    while (g_running) {
        int rc = MsgReceivePulse(g_ist_chid, &pulse, sizeof pulse, NULL);
        if (rc == -1) {
            if (errno == EINTR) continue;
            break;
        }
        if (pulse.code < PULSE_IRQ_BASE) continue;

        uint32_t card_idx = (uint32_t)pulse.value.sival_int;
        if (card_idx >= g_card_count) continue;
        pci_can_card_t *card = &g_cards[card_idx];

        uint64_t wake_ns = now_ns();
        uint64_t trig_ns = __atomic_exchange_n(&card->last_tx_trigger_ns, 0ULL, __ATOMIC_ACQ_REL);
        bool have_lat = (trig_ns != 0ULL && wake_ns >= trig_ns);
        uint64_t lat_us = have_lat ? ((wake_ns - trig_ns) / 1000ULL) : 0ULL;

        /* Drain every SJA1000 channel sharing this PCI INTx line BEFORE unmasking */
        for (uint32_t i = 0; i < card->num_ch; i++) {
            struct can_channel *ch = card->ch[i];
            if (!ch) continue;

            pthread_mutex_lock(&ch->mu);
            sja1000_irq_result_t res;
            sja1000_handle_irq(&ch->sja, on_sja_rx_frame, ch, &res);

            if (res.ir != 0u || res.rx_drained > 0u) {
                ch->irq_count++;
                if (have_lat) {
                    can_lat_record_us(&ch->lat, lat_us);
                }
            }
            if (res.rx_drained > 0u) {
                ch->rx_irqs++;
                wake_blocked_readers_locked(ch);
                if (can_ring_count(&ch->rx_ring) > 0u) {
                    iofunc_notify_trigger(ch->notify, (int)can_ring_count(&ch->rx_ring), IOFUNC_NOTIFY_INPUT);
                }
            }
            if (res.tx_complete) {
                ch->tx_irqs++;
                iofunc_notify_trigger(ch->notify, 1, IOFUNC_NOTIFY_OUTPUT);
            }
            if (res.overrun) {
                ch->rx_overruns++;
            }
            if (res.bus_error) {
                ch->rx_errors++;
            }
            if (res.bus_off) {
                ch->bus_off_events++;
            }
            pthread_mutex_unlock(&ch->mu);
        }

        if (card->iid >= 0) {
            InterruptUnmask((int)card->irq, card->iid);
        }
    }
    return NULL;
}

/* ---------------- Resource Manager I/O Callbacks ---------------- */

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    size_t nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes < sizeof(struct can_frame_qnx)) {
        return EINVAL;
    }

    struct can_channel *ch = ocb->attr;
    pthread_mutex_lock(&ch->mu);

    if (can_ring_count(&ch->rx_ring) == 0u) {
        if (ocb->ioflag & O_NONBLOCK) {
            pthread_mutex_unlock(&ch->mu);
            return EAGAIN;
        }
        if (ch->waiter_count >= MAX_READ_WAITERS) {
            pthread_mutex_unlock(&ch->mu);
            return EBUSY;
        }
        ch->waiters[ch->waiter_count].rcvid = ctp->rcvid;
        ch->waiters[ch->waiter_count].nbytes = nbytes;
        ch->waiters[ch->waiter_count].ocb = ocb;
        ch->waiter_count++;
        pthread_mutex_unlock(&ch->mu);
        return _RESMGR_NOREPLY;
    }

    size_t max_frames = nbytes / sizeof(struct can_frame_qnx);
    if (max_frames > 16u) max_frames = 16u;
    struct can_frame_qnx batch[16];
    size_t n = 0;
    while (n < max_frames && can_ring_pop(&ch->rx_ring, &batch[n])) {
        n++;
    }
    pthread_mutex_unlock(&ch->mu);

    size_t reply_bytes = n * sizeof(struct can_frame_qnx);
    MsgReply(ctp->rcvid, (long)reply_bytes, batch, reply_bytes);
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK) return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    struct can_channel *ch = ocb->attr;
    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);

    if (nbytes == 0u || (nbytes % sizeof(struct can_frame_qnx)) != 0u ||
        nbytes > 16u * sizeof(struct can_frame_qnx)) {
        pthread_mutex_lock(&ch->mu);
        ch->invalid_rejected++;
        pthread_mutex_unlock(&ch->mu);
        return EINVAL;
    }

    struct can_frame_qnx frames[16];
    if (resmgr_msgget(ctp, frames, nbytes, sizeof msg->i) != (ssize_t)nbytes) {
        return EIO;
    }

    size_t count = nbytes / sizeof(struct can_frame_qnx);
    for (size_t i = 0; i < count; i++) {
        if (can_validate_tx_frame(&frames[i]) != 0) {
            pthread_mutex_lock(&ch->mu);
            ch->invalid_rejected++;
            pthread_mutex_unlock(&ch->mu);
            return EINVAL;
        }
    }

    pthread_mutex_lock(&ch->mu);
    for (size_t i = 0; i < count; i++) {
        /* Stamp right before hardware TX write triggers PCI IRQ */
        __atomic_store_n(&ch->card->last_tx_trigger_ns, now_ns(), __ATOMIC_RELEASE);
        int rc = sja1000_tx_frame(&ch->sja, &frames[i]);
        if (rc != 0) {
            if (rc == -EINVAL) ch->invalid_rejected++;
            else if (rc == -EPERM) ch->listen_only_rejected++;
            else if (rc == -ENETDOWN) ch->bus_off_rejected++;
            else ch->tx_errors++;
            pthread_mutex_unlock(&ch->mu);
            return -rc;
        }
        ch->tx_frames++;
    }
    pthread_mutex_unlock(&ch->mu);

    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return EOK;
}

static int io_notify(resmgr_context_t *ctp, io_notify_t *msg, RESMGR_OCB_T *ocb)
{
    struct can_channel *ch = ocb->attr;
    pthread_mutex_lock(&ch->mu);
    int trig = _NOTIFY_COND_OUTPUT;
    if (can_ring_count(&ch->rx_ring) > 0u) {
        trig |= _NOTIFY_COND_INPUT;
    }
    int rc = iofunc_notify(ctp, msg, ch->notify, trig, NULL, NULL);
    pthread_mutex_unlock(&ch->mu);
    return rc;
}

static int io_unblock(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_OCB_T *ocb)
{
    struct can_channel *ch = ocb->attr;
    pthread_mutex_lock(&ch->mu);
    for (uint32_t i = 0; i < ch->waiter_count; i++) {
        if (ch->waiters[i].rcvid == ctp->rcvid) {
            rcvid_t rcvid = ch->waiters[i].rcvid;
            if (i + 1u < ch->waiter_count) {
                memmove(&ch->waiters[i], &ch->waiters[i + 1u],
                        (size_t)(ch->waiter_count - i - 1u) * sizeof(read_waiter_t));
            }
            ch->waiter_count--;
            pthread_mutex_unlock(&ch->mu);
            MsgError(rcvid, EINTR);
            return _RESMGR_NOREPLY;
        }
    }
    pthread_mutex_unlock(&ch->mu);
    return iofunc_unblock_default(ctp, msg, ocb);
}

static int io_close_ocb(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    struct can_channel *ch = ocb->attr;
    pthread_mutex_lock(&ch->mu);
    iofunc_notify_remove(ctp, ch->notify);
    /* Remove any waiters bound to this OCB */
    for (uint32_t i = 0; i < ch->waiter_count; ) {
        if (ch->waiters[i].ocb == ocb) {
            if (i + 1u < ch->waiter_count) {
                memmove(&ch->waiters[i], &ch->waiters[i + 1u],
                        (size_t)(ch->waiter_count - i - 1u) * sizeof(read_waiter_t));
            }
            ch->waiter_count--;
        } else {
            i++;
        }
    }
    pthread_mutex_unlock(&ch->mu);
    return iofunc_close_ocb_default(ctp, reserved, ocb);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT) {
        return status;
    }

    struct can_channel *ch = ocb->attr;
    int dcmd = msg->i.dcmd;
    size_t in_bytes = msg->i.nbytes;
    void *data = _DEVCTL_DATA(msg->i);
    size_t out_bytes = 0;
    int err = EOK;

    switch (dcmd) {
    case DCMD_CAN_GET_PCI_INFO: {
        if (in_bytes < sizeof(struct can_pci_info)) return EINVAL;
        struct can_pci_info info;
        pthread_mutex_lock(&ch->mu);
        info = ch->pci_info;
        if (ch->card->is_kvaser) {
            info.s5920_intcsr = in32(ch->card->s5920_io + S5920_REG_INTCSR);
        }
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &info, sizeof info);
        out_bytes = sizeof info;
        break;
    }
    case DCMD_CAN_GET_STATS: {
        if (in_bytes < sizeof(struct can_stats)) return EINVAL;
        struct can_stats st;
        memset(&st, 0, sizeof st);
        pthread_mutex_lock(&ch->mu);
        st.tx_frames            = ch->tx_frames;
        st.rx_frames            = ch->rx_frames;
        st.tx_errors            = ch->tx_errors;
        st.rx_errors            = ch->rx_errors;
        st.rx_overruns          = ch->rx_overruns;
        st.rx_ring_drops        = ch->rx_ring.drops;
        st.invalid_rejected     = ch->invalid_rejected;
        st.listen_only_rejected = ch->listen_only_rejected;
        st.bus_off_rejected     = ch->bus_off_rejected;
        st.irq_count            = ch->irq_count;
        st.rx_irqs              = ch->rx_irqs;
        st.tx_irqs              = ch->tx_irqs;
        st.bus_off_events       = ch->bus_off_events;
        st.bus_off_recoveries   = ch->bus_off_recoveries;
        st.state                = ch->sja.state;
        st.mode                 = ch->sja.mode;
        st.bitrate              = ch->sja.bitrate.bitrate;
        st.rx_queue_depth       = can_ring_count(&ch->rx_ring);
        sja1000_read_hw_status(&ch->sja, &st.hw_sr, &st.hw_txerr, &st.hw_rxerr, &st.hw_ecc);
        can_lat_snapshot(&ch->lat, &st.isr_latency);
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &st, sizeof st);
        out_bytes = sizeof st;
        break;
    }
    case DCMD_CAN_RESET_STATS: {
        pthread_mutex_lock(&ch->mu);
        ch->tx_frames = 0;
        ch->rx_frames = 0;
        ch->tx_errors = 0;
        ch->rx_errors = 0;
        ch->rx_overruns = 0;
        ch->rx_ring.drops = 0;
        ch->invalid_rejected = 0;
        ch->listen_only_rejected = 0;
        ch->bus_off_rejected = 0;
        ch->irq_count = 0;
        ch->rx_irqs = 0;
        ch->tx_irqs = 0;
        ch->bus_off_events = 0;
        ch->bus_off_recoveries = 0;
        can_lat_init(&ch->lat);
        pthread_mutex_unlock(&ch->mu);
        break;
    }
    case DCMD_CAN_GET_BITRATE: {
        if (in_bytes < sizeof(struct can_bitrate_cfg)) return EINVAL;
        struct can_bitrate_cfg cfg;
        pthread_mutex_lock(&ch->mu);
        cfg = ch->sja.bitrate;
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &cfg, sizeof cfg);
        out_bytes = sizeof cfg;
        break;
    }
    case DCMD_CAN_SET_BITRATE: {
        if (in_bytes < sizeof(struct can_bitrate_cfg)) return EINVAL;
        struct can_bitrate_cfg cfg;
        memcpy(&cfg, data, sizeof cfg);
        pthread_mutex_lock(&ch->mu);
        int rc = sja1000_set_bitrate(&ch->sja, cfg.bitrate);
        if (rc == -EINVAL) ch->invalid_rejected++;
        pthread_mutex_unlock(&ch->mu);
        if (rc != 0) err = -rc;
        break;
    }
    case DCMD_CAN_GET_FILTER: {
        if (in_bytes < sizeof(struct can_filter_cfg)) return EINVAL;
        struct can_filter_cfg cfg;
        pthread_mutex_lock(&ch->mu);
        cfg = ch->sja.filter;
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &cfg, sizeof cfg);
        out_bytes = sizeof cfg;
        break;
    }
    case DCMD_CAN_SET_FILTER: {
        if (in_bytes < sizeof(struct can_filter_cfg)) return EINVAL;
        struct can_filter_cfg cfg;
        memcpy(&cfg, data, sizeof cfg);
        pthread_mutex_lock(&ch->mu);
        int rc = sja1000_set_filter(&ch->sja, &cfg);
        if (rc == -EINVAL) ch->invalid_rejected++;
        pthread_mutex_unlock(&ch->mu);
        if (rc != 0) err = -rc;
        break;
    }
    case DCMD_CAN_GET_MODE: {
        if (in_bytes < sizeof(uint32_t)) return EINVAL;
        uint32_t mode;
        pthread_mutex_lock(&ch->mu);
        mode = ch->sja.mode;
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &mode, sizeof mode);
        out_bytes = sizeof mode;
        break;
    }
    case DCMD_CAN_SET_MODE: {
        if (in_bytes < sizeof(uint32_t)) return EINVAL;
        uint32_t mode;
        memcpy(&mode, data, sizeof mode);
        pthread_mutex_lock(&ch->mu);
        int rc = sja1000_set_mode(&ch->sja, mode);
        if (rc == -EINVAL) ch->invalid_rejected++;
        pthread_mutex_unlock(&ch->mu);
        if (rc != 0) err = -rc;
        break;
    }
    case DCMD_CAN_GET_REGS: {
        if (in_bytes < sizeof(struct can_reg_dump)) return EINVAL;
        struct can_reg_dump dump;
        pthread_mutex_lock(&ch->mu);
        sja1000_dump_regs(&ch->sja, &dump);
        pthread_mutex_unlock(&ch->mu);
        memcpy(data, &dump, sizeof dump);
        out_bytes = sizeof dump;
        break;
    }
    case DCMD_CAN_BUSOFF_CTRL: {
        if (in_bytes < sizeof(struct can_busoff_cmd)) return EINVAL;
        struct can_busoff_cmd cmd;
        memcpy(&cmd, data, sizeof cmd);
        cmd.recovery_us = 0;
        pthread_mutex_lock(&ch->mu);
        if (cmd.action == CAN_BUSOFF_INJECT) {
            sja1000_inject_bus_off(&ch->sja);
            ch->bus_off_events++;
        } else if (cmd.action == CAN_BUSOFF_RECOVER) {
            uint64_t t0 = now_ns();
            int rc = sja1000_recover_bus_off(&ch->sja);
            uint64_t dt_us = (now_ns() - t0) / 1000ULL;
            if (rc != 0) {
                err = -rc;
            } else {
                cmd.recovery_us = (uint32_t)dt_us;
                ch->bus_off_recoveries++;
            }
        } else {
            ch->invalid_rejected++;
            err = EINVAL;
        }
        pthread_mutex_unlock(&ch->mu);
        if (err == EOK) {
            memcpy(data, &cmd, sizeof cmd);
            out_bytes = sizeof cmd;
        }
        break;
    }
    case DCMD_CAN_FLUSH_RX: {
        pthread_mutex_lock(&ch->mu);
        can_ring_clear(&ch->rx_ring);
        pthread_mutex_unlock(&ch->mu);
        break;
    }
    default:
        return ENOTTY;
    }

    if (err != EOK) return err;

    msg->o.zero = 0;
    msg->o.ret_val = 0;
    msg->o.nbytes = (uint32_t)out_bytes;
    msg->o.zero2 = 0;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + out_bytes);
}

/* ---------------- PCI Discovery & Hardware Initialization ---------------- */

static const pci_ba_t *find_bar(const pci_ba_t *bars, int nba, int bar_num)
{
    for (int i = 0; i < nba; i++) {
        if (bars[i].bar_num == bar_num && bars[i].type != pci_asType_e_NONE) {
            return &bars[i];
        }
    }
    return NULL;
}

static int map_channel_bar(struct can_channel *ch, const pci_ba_t *ba, uint8_t stride)
{
    ch->reg_stride = stride;
    ch->pci_info.bar_index = (uint8_t)ba->bar_num;
    ch->pci_info.bar_addr  = (uint64_t)ba->addr;
    ch->pci_info.bar_size  = (uint64_t)ba->size;
    ch->pci_info.reg_stride = stride;

    if (ba->type == pci_asType_e_IO) {
        ch->is_io = true;
        ch->pci_info.bar_is_io = 1;
        ch->io_handle = mmap_device_io((size_t)ba->size, ba->addr);
        if (ch->io_handle == (uintptr_t)MAP_DEVICE_FAILED) {
            log_msg("mmap_device_io(BAR%d, 0x%llx, %llu) failed: %s",
                    ba->bar_num, (unsigned long long)ba->addr,
                    (unsigned long long)ba->size, strerror(errno));
            return -1;
        }
    } else if (ba->type == pci_asType_e_MEM) {
        ch->is_io = false;
        ch->pci_info.bar_is_io = 0;
        void *p = mmap_device_memory(NULL, (size_t)ba->size,
                                     PROT_READ | PROT_WRITE | PROT_NOCACHE,
                                     0, ba->addr);
        if (p == MAP_FAILED) {
            log_msg("mmap_device_memory(BAR%d, 0x%llx, %llu) failed: %s",
                    ba->bar_num, (unsigned long long)ba->addr,
                    (unsigned long long)ba->size, strerror(errno));
            return -1;
        }
        ch->mmio_base = (volatile uint8_t *)p;
    } else {
        return -1;
    }
    return 0;
}

static int attach_pci_card(pci_bdf_t bdf, uint16_t vid, uint16_t did, bool is_kvaser, uint32_t default_bitrate)
{
    if (g_card_count >= MAX_PCI_CARDS) return -1;
    uint32_t expected_ch = is_kvaser ? KVASER_SJA_COUNT : MIOE3680_SJA_COUNT;
    if (g_channel_count + expected_ch > MAX_CAN_CHANNELS) return -1;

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
    if (perr != PCI_ERR_OK) {
        log_msg("pci_device_read_ba failed: %s", pci_strerror(perr));
        pci_device_detach(hdl);
        return -1;
    }
    int valid_bars = (nba < 0) ? 6 : (int)nba;

    pci_irq_t irq = 0;
    int_t nirq = 1;
    perr = pci_device_read_irq(hdl, &nirq, &irq);
    if (perr != PCI_ERR_OK || nirq <= 0) {
        log_msg("pci_device_read_irq failed: %s (nirq=%d)", pci_strerror(perr), (int)nirq);
        pci_device_detach(hdl);
        return -1;
    }

    /* Ensure required PCI I/O / MEM decoding is enabled and INTx is unmasked in PCI CMD */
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
            perr = pci_device_write_cmd(hdl, want, &actual);
            if (perr != PCI_ERR_OK) {
                log_msg("warning: pci_device_write_cmd(0x%04x) returned %s", want, pci_strerror(perr));
            }
        }
    }

    pci_can_card_t *card = &g_cards[g_card_count];
    memset(card, 0, sizeof *card);
    card->bdf = bdf;
    card->hdl = hdl;
    card->irq = irq;
    card->iid = -1;
    card->vid = vid;
    card->did = did;
    card->is_kvaser = is_kvaser;
    card->card_idx = g_card_count;

    if (is_kvaser) {
        const pci_ba_t *b0 = find_bar(bars, valid_bars, KVASER_BAR_S5920);
        const pci_ba_t *b1 = find_bar(bars, valid_bars, KVASER_BAR_SJA);
        if (!b0 || !b1 || b0->type != pci_asType_e_IO) {
            log_msg("kvaser_pci missing expected BAR0(S5920 IO) or BAR1(SJA1000)");
            pci_device_detach(hdl);
            return -1;
        }
        card->s5920_io = mmap_device_io((size_t)b0->size, b0->addr);
        if (card->s5920_io == (uintptr_t)MAP_DEVICE_FAILED) {
            log_msg("kvaser_pci mmap_device_io(BAR0 S5920) failed: %s", strerror(errno));
            pci_device_detach(hdl);
            return -1;
        }
        /* Enable add-on IRQ propagation through Kvaser S5920 PCI bridge */
        uint32_t intcsr = in32(card->s5920_io + S5920_REG_INTCSR);
        intcsr |= S5920_INTCSR_ADDON_INT_EN;
        out32(card->s5920_io + S5920_REG_INTCSR, intcsr);
        card->s5920_intcsr = in32(card->s5920_io + S5920_REG_INTCSR);
    }

    for (uint32_t c = 0; c < expected_ch; c++) {
        int bar_num = is_kvaser ? (int)KVASER_BAR_SJA : (int)c;
        uint8_t stride = is_kvaser ? (uint8_t)KVASER_REG_STRIDE : (uint8_t)MIOE3680_REG_STRIDE;
        const pci_ba_t *ba = find_bar(bars, valid_bars, bar_num);
        if (!ba) {
            log_msg("PCI card %02u:%02u.%u missing BAR%d",
                    PCI_BUS(bdf), PCI_DEV(bdf), PCI_FUNC(bdf), bar_num);
            pci_device_detach(hdl);
            return -1;
        }

        struct can_channel *ch = &g_channels[g_channel_count];
        memset(ch, 0, sizeof *ch);
        pthread_mutex_init(&ch->mu, NULL);
        IOFUNC_NOTIFY_INIT(ch->notify);
        can_ring_init(&ch->rx_ring);
        can_lat_init(&ch->lat);

        ch->card = card;
        ch->global_idx = g_channel_count;

        snprintf(ch->pci_info.card_name, sizeof ch->pci_info.card_name,
                 "%s", is_kvaser ? "kvaser_pci" : "mioe3680_pci");
        snprintf(ch->pci_info.dev_path, sizeof ch->pci_info.dev_path,
                 "/dev/can%u", g_channel_count);
        ch->pci_info.vendor_id = vid;
        ch->pci_info.device_id = did;
        ch->pci_info.bus = (uint8_t)PCI_BUS(bdf);
        ch->pci_info.dev = (uint8_t)PCI_DEV(bdf);
        ch->pci_info.func = (uint8_t)PCI_FUNC(bdf);
        ch->pci_info.channel = (uint8_t)c;
        ch->pci_info.has_s5920 = is_kvaser ? 1u : 0u;
        ch->pci_info.irq = (uint32_t)irq;
        ch->pci_info.s5920_intcsr = card->s5920_intcsr;

        if (map_channel_bar(ch, ba, stride) != 0) {
            pci_device_detach(hdl);
            return -1;
        }

        sja1000_hw_ops_t ops = {
            .read_reg = qnx_sja_read_reg,
            .write_reg = qnx_sja_write_reg,
            .ctx = ch
        };
        int init_rc = sja1000_init(&ch->sja, &ops, default_bitrate);
        if (init_rc != 0) {
            log_msg("sja1000_init failed on %s (rc=%d)", ch->pci_info.dev_path, init_rc);
            pci_device_detach(hdl);
            return -1;
        }

        card->ch[c] = ch;
        card->num_ch++;
        g_channel_count++;

        log_msg("initialized %s -> %s (%04x:%04x BDF %02u:%02u.%u BAR%u %s 0x%llx stride=%u IRQ=%u)",
                ch->pci_info.dev_path, ch->pci_info.card_name,
                vid, did, ch->pci_info.bus, ch->pci_info.dev, ch->pci_info.func,
                ch->pci_info.bar_index, ch->is_io ? "IO" : "MEM",
                (unsigned long long)ch->pci_info.bar_addr, ch->reg_stride, ch->pci_info.irq);
    }

    /* Attach QNX kernel interrupt event (SIGEV_PULSE) to IST channel */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, g_ist_coid, PRIO_IST_THREAD,
                     (short)(PULSE_IRQ_BASE + card->card_idx), (int)card->card_idx);
    card->iid = InterruptAttachEvent((int)card->irq, &ev, 0);
    if (card->iid == -1) {
        log_msg("InterruptAttachEvent(IRQ %u) failed: %s", (unsigned)card->irq, strerror(errno));
        pci_device_detach(hdl);
        return -1;
    }

    if (g_verbose) {
        log_msg("attached InterruptAttachEvent iid=%d on IRQ %u for card %u",
                card->iid, (unsigned)card->irq, card->card_idx);
    }

    g_card_count++;
    return 0;
}

static void probe_pci_devices(uint32_t default_bitrate)
{
    /* 1. Discover all Advantech MIOe-3680 dual-port SJA1000 PCI CAN cards */
    for (uint_t idx = 0; ; idx++) {
        pci_bdf_t bdf = pci_device_find(idx, PCI_VID_MIOE3680, PCI_DID_MIOE3680, PCI_CCODE_ANY);
        if (bdf == PCI_BDF_NONE) break;
        (void)attach_pci_card(bdf, PCI_VID_MIOE3680, PCI_DID_MIOE3680, false, default_bitrate);
    }

    /* 2. Discover all Kvaser PCICANx SJA1000 PCI CAN cards */
    for (uint_t idx = 0; ; idx++) {
        pci_bdf_t bdf = pci_device_find(idx, PCI_VID_KVASER, PCI_DID_KVASER, PCI_CCODE_ANY);
        if (bdf == PCI_BDF_NONE) break;
        (void)attach_pci_card(bdf, PCI_VID_KVASER, PCI_DID_KVASER, true, default_bitrate);
    }
}

static void handle_sig(int sig)
{
    (void)sig;
    g_running = 0;
}

int main(int argc, char **argv)
{
    uint32_t bitrate = CAN_BITRATE_500K;
    int opt;
    while ((opt = getopt(argc, argv, "b:v")) != -1) {
        switch (opt) {
        case 'b':
            bitrate = (uint32_t)strtoul(optarg, NULL, 10);
            break;
        case 'v':
            g_verbose = true;
            break;
        default:
            fprintf(stderr, "Usage: dev-can-pci [-b 125000|250000|500000|1000000] [-v]\n");
            return 1;
        }
    }

    uint8_t b0, b1;
    if (sja1000_bitrate_to_btr(bitrate, &b0, &b1) != 0) {
        log_msg("unsupported bitrate %u (use 125000, 250000, 500000, or 1000000)", bitrate);
        return 1;
    }

    /* Request x86_64 I/O port privilege level 1 + inheritance for driver threads */
    if (ThreadCtl(_NTO_TCTL_IO_LEVEL,
                  (void *)(uintptr_t)(_NTO_IO_LEVEL_1 | _NTO_TCTL_IO_LEVEL_INHERIT)) == -1) {
        log_msg("ThreadCtl(_NTO_TCTL_IO_LEVEL) failed: %s", strerror(errno));
        return 1;
    }

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);

    /* Create private pulse channel for kernel interrupt delivery */
    g_ist_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (g_ist_chid == -1) {
        log_msg("ChannelCreate failed: %s", strerror(errno));
        return 1;
    }
    g_ist_coid = ConnectAttach(0, 0, g_ist_chid, _NTO_SIDE_CHANNEL, 0);
    if (g_ist_coid == -1) {
        log_msg("ConnectAttach failed: %s", strerror(errno));
        return 1;
    }

    probe_pci_devices(bitrate);
    if (g_channel_count == 0u) {
        log_msg("no supported PCI CAN controllers found (mioe3680_pci 13fe:c302 or kvaser_pci 10e8:8406)");
        return 1;
    }

    /* Spawn high-priority SCHED_FIFO Interrupt Service Thread */
    pthread_t ist_tid;
    if (pthread_create(&ist_tid, NULL, ist_thread, NULL) != 0) {
        log_msg("failed to create IST thread");
        return 1;
    }

    /* Register QNX resource manager endpoints /dev/can0, /dev/can1, ... */
    dispatch_t *dpp = dispatch_create();
    if (!dpp) {
        log_msg("dispatch_create failed: %s", strerror(errno));
        return 1;
    }

    resmgr_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.nparts_max = 2;
    ra.msg_max_size = 4096;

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
        if (resmgr_attach(dpp, &ra, ch->pci_info.dev_path, _FTYPE_ANY, 0,
                          &cf, &iof, ch) == -1) {
            log_msg("resmgr_attach(%s) failed: %s", ch->pci_info.dev_path, strerror(errno));
            return 1;
        }
        log_msg("published QNX device node %s", ch->pci_info.dev_path);
    }

    set_thread_fifo(PRIO_RESMGR);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        log_msg("dispatch_context_alloc failed");
        return 1;
    }

    while (g_running) {
        dispatch_context_t *next = dispatch_block(ctp);
        if (next == NULL) {
            if (errno == EINTR) continue;
            break;
        }
        ctp = next;
        dispatch_handler(ctp);
    }

    /* Clean shutdown */
    for (uint32_t i = 0; i < g_card_count; i++) {
        if (g_cards[i].iid >= 0) InterruptDetach(g_cards[i].iid);
        if (g_cards[i].hdl != NULL) pci_device_detach(g_cards[i].hdl);
    }
    return 0;
}

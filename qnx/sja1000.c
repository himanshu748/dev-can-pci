/*
 * IronBus (dev-can-pci): Portable Philips/NXP SJA1000 PeliCAN register core.
 */
#include "sja1000.h"
#include "can_ring.h"

#include <errno.h>
#include <string.h>

static inline uint8_t hw_rd(const sja1000_dev_t *dev, uint8_t reg)
{
    return dev->ops.read_reg(dev->ops.ctx, reg);
}

static inline void hw_wr(const sja1000_dev_t *dev, uint8_t reg, uint8_t val)
{
    dev->ops.write_reg(dev->ops.ctx, reg, val);
}

/*
 * Standard CIA / Philips SJA1000 bit timing values for 16 MHz oscillator (8 MHz tSCL clock).
 * Sample point ~87.5% (125k/250k/500k) and 75% (1M).
 */
int sja1000_bitrate_to_btr(uint32_t bitrate, uint8_t *btr0, uint8_t *btr1)
{
    if (!btr0 || !btr1) return -EINVAL;
    switch (bitrate) {
    case CAN_BITRATE_125K:
        *btr0 = 0x03u; /* SJW=1, BRP=3 (tq=500ns) */
        *btr1 = 0x1Cu; /* TSEG1=13, TSEG2=2 -> 16 tq */
        return 0;
    case CAN_BITRATE_250K:
        *btr0 = 0x01u; /* SJW=1, BRP=1 (tq=250ns) */
        *btr1 = 0x1Cu; /* TSEG1=13, TSEG2=2 -> 16 tq */
        return 0;
    case CAN_BITRATE_500K:
        *btr0 = 0x00u; /* SJW=1, BRP=0 (tq=125ns) */
        *btr1 = 0x1Cu; /* TSEG1=13, TSEG2=2 -> 16 tq */
        return 0;
    case CAN_BITRATE_1000K:
        *btr0 = 0x00u; /* SJW=1, BRP=0 (tq=125ns) */
        *btr1 = 0x14u; /* TSEG1=5, TSEG2=2 -> 8 tq */
        return 0;
    default:
        return -EINVAL;
    }
}

int sja1000_encode_filter(struct can_filter_cfg *cfg)
{
    if (!cfg) return -EINVAL;
    if (cfg->extended > 1u || cfg->single_mode > 1u || cfg->rtr_match > 2u || cfg->enabled > 1u) {
        return -EINVAL;
    }

    if (!cfg->enabled) {
        /* Accept-all: AMR=0xFF means every bit is don't-care in SJA1000 hardware */
        memset(cfg->acr, 0x00, sizeof cfg->acr);
        memset(cfg->amr, 0xFF, sizeof cfg->amr);
        return 0;
    }

    if (cfg->extended) {
        if (cfg->code > CAN_EFF_MAX_ID || cfg->mask > CAN_EFF_MAX_ID) {
            return -EINVAL;
        }
        uint32_t code = cfg->code & CAN_EFF_MAX_ID;
        uint32_t inv_mask = (~cfg->mask) & CAN_EFF_MAX_ID;

        if (cfg->single_mode) {
            /* PeliCAN Single Filter Mode for 29-bit EFF (SJA1000 DS p.46 / QEMU can_sja_single_filter) */
            cfg->acr[0] = (uint8_t)((code >> 21) & 0xFFu);
            cfg->acr[1] = (uint8_t)((code >> 13) & 0xFFu);
            cfg->acr[2] = (uint8_t)((code >> 5) & 0xFFu);
            cfg->acr[3] = (uint8_t)(((code & 0x1Fu) << 3) | (cfg->rtr_match == 2u ? 0x04u : 0x00u));

            cfg->amr[0] = (uint8_t)((inv_mask >> 21) & 0xFFu);
            cfg->amr[1] = (uint8_t)((inv_mask >> 13) & 0xFFu);
            cfg->amr[2] = (uint8_t)((inv_mask >> 5) & 0xFFu);
            cfg->amr[3] = (uint8_t)(((inv_mask & 0x1Fu) << 3) | 0x03u | (cfg->rtr_match == 0u ? 0x04u : 0x00u));
        } else {
            /* Dual Filter Mode for EFF: top 16 bits in ACR0..1/AMR0..1, filter 2 rejects nothing or mirrors filter 1 */
            cfg->acr[0] = (uint8_t)((code >> 21) & 0xFFu);
            cfg->acr[1] = (uint8_t)((code >> 13) & 0xFFu);
            cfg->acr[2] = cfg->acr[0];
            cfg->acr[3] = cfg->acr[1];

            cfg->amr[0] = (uint8_t)((inv_mask >> 21) & 0xFFu);
            cfg->amr[1] = (uint8_t)((inv_mask >> 13) & 0xFFu);
            cfg->amr[2] = cfg->amr[0];
            cfg->amr[3] = cfg->amr[1];
        }
    } else {
        if (cfg->code > CAN_SFF_MAX_ID || cfg->mask > CAN_SFF_MAX_ID) {
            return -EINVAL;
        }
        uint32_t code = cfg->code & CAN_SFF_MAX_ID;
        uint32_t inv_mask = (~cfg->mask) & CAN_SFF_MAX_ID;

        if (cfg->single_mode) {
            /* PeliCAN Single Filter Mode for 11-bit SFF (SJA1000 DS p.45 / QEMU can_sja_single_filter)
             * Note: ACR2/AMR2 and ACR3/AMR3 filter data[0] and data[1] in SFF single mode,
             * so AMR2=0xFF and AMR3=0xFF are required to accept any data payload.
             */
            cfg->acr[0] = (uint8_t)((code >> 3) & 0xFFu);
            cfg->acr[1] = (uint8_t)(((code & 0x07u) << 5) | (cfg->rtr_match == 2u ? 0x10u : 0x00u));
            cfg->acr[2] = 0x00u;
            cfg->acr[3] = 0x00u;

            cfg->amr[0] = (uint8_t)((inv_mask >> 3) & 0xFFu);
            cfg->amr[1] = (uint8_t)(((inv_mask & 0x07u) << 5) | 0x0Fu | (cfg->rtr_match == 0u ? 0x10u : 0x00u));
            cfg->amr[2] = 0xFFu;
            cfg->amr[3] = 0xFFu;
        } else {
            /* Dual Filter Mode for SFF: mirror filter 1 into filter 2 and mask data nibble */
            cfg->acr[0] = (uint8_t)((code >> 3) & 0xFFu);
            cfg->acr[1] = (uint8_t)(((code & 0x07u) << 5) | (cfg->rtr_match == 2u ? 0x10u : 0x00u));
            cfg->acr[2] = cfg->acr[0];
            cfg->acr[3] = cfg->acr[1];

            cfg->amr[0] = (uint8_t)((inv_mask >> 3) & 0xFFu);
            cfg->amr[1] = (uint8_t)(((inv_mask & 0x07u) << 5) | 0x0Fu | (cfg->rtr_match == 0u ? 0x10u : 0x00u));
            cfg->amr[2] = cfg->amr[0];
            cfg->amr[3] = cfg->amr[1];
        }
    }
    return 0;
}

static uint8_t build_operating_mod(const sja1000_dev_t *dev)
{
    uint8_t mod = 0;
    if (dev->filter.single_mode) {
        mod |= SJA_MOD_AFM;
    }
    if (dev->mode == CAN_MODE_LISTEN_ONLY) {
        mod |= SJA_MOD_LOM;
    } else if (dev->mode == CAN_MODE_SELF_TEST) {
        mod |= SJA_MOD_STM;
    }
    return mod;
}

static int sja1000_program_hardware(sja1000_dev_t *dev, bool enter_operating)
{
    /* 1. Enter Reset Mode */
    uint8_t mod_rm = SJA_MOD_RM | (dev->filter.single_mode ? SJA_MOD_AFM : 0u);
    hw_wr(dev, SJA_MOD, mod_rm);

    /* 2. Enable PeliCAN mode in Clock Divider Register */
    hw_wr(dev, SJA_CDR, dev->cdr);

    /* 3. Disable interrupts during configuration */
    hw_wr(dev, SJA_IER, 0x00u);

    /* 4. Clear error counters & set error warning limit (96 default) */
    hw_wr(dev, SJA_EWLR, 96u);
    hw_wr(dev, SJA_RXERR, 0x00u);
    hw_wr(dev, SJA_TXERR, 0x00u);

    /* 5. Program Bus Timing and Output Control registers */
    hw_wr(dev, SJA_BTR0, dev->bitrate.btr0);
    hw_wr(dev, SJA_BTR1, dev->bitrate.btr1);
    hw_wr(dev, SJA_OCR, dev->ocr);

    /* 6. Program Acceptance Code (ACR0..3) and Acceptance Mask (AMR0..3) */
    for (uint8_t i = 0; i < 4u; i++) {
        hw_wr(dev, (uint8_t)(SJA_ACR0 + i), dev->filter.acr[i]);
        hw_wr(dev, (uint8_t)(SJA_AMR0 + i), dev->filter.amr[i]);
    }

    /* Clear any latched interrupts before enabling */
    (void)hw_rd(dev, SJA_IR);

    if (enter_operating) {
        hw_wr(dev, SJA_IER, dev->ier);
        hw_wr(dev, SJA_MOD, build_operating_mod(dev));
        /* Verify controller exited Reset Mode */
        uint8_t actual_mod = hw_rd(dev, SJA_MOD);
        if (actual_mod & SJA_MOD_RM) {
            return -EIO;
        }
    }

    return 0;
}

int sja1000_init(sja1000_dev_t *dev, const sja1000_hw_ops_t *ops, uint32_t bitrate)
{
    if (!dev || !ops || !ops->read_reg || !ops->write_reg) return -EINVAL;

    uint8_t btr0 = 0, btr1 = 0;
    int rc = sja1000_bitrate_to_btr(bitrate, &btr0, &btr1);
    if (rc != 0) return rc;

    memset(dev, 0, sizeof *dev);
    dev->ops = *ops;
    dev->bitrate.bitrate = bitrate;
    dev->bitrate.btr0 = btr0;
    dev->bitrate.btr1 = btr1;

    /* Default: Single Filter Mode, open (accept-all) */
    dev->filter.enabled = 0u;
    dev->filter.single_mode = 1u;
    dev->filter.extended = 0u;
    dev->filter.rtr_match = 0u;
    dev->filter.code = 0u;
    dev->filter.mask = 0u;
    (void)sja1000_encode_filter(&dev->filter);

    dev->mode = CAN_MODE_NORMAL;
    dev->state = CAN_STATE_ERROR_ACTIVE;
    dev->ocr = SJA_OCR_NORMAL;
    dev->cdr = SJA_CDR_PELICAN | SJA_CDR_CLK_OFF;
    dev->ier = SJA_IER_DEFAULT;

    rc = sja1000_program_hardware(dev, true);
    if (rc == 0) {
        dev->initialized = true;
    }
    return rc;
}

int sja1000_set_bitrate(sja1000_dev_t *dev, uint32_t bitrate)
{
    if (!dev || !dev->initialized) return -EINVAL;
    uint8_t btr0 = 0, btr1 = 0;
    int rc = sja1000_bitrate_to_btr(bitrate, &btr0, &btr1);
    if (rc != 0) return rc;

    dev->bitrate.bitrate = bitrate;
    dev->bitrate.btr0 = btr0;
    dev->bitrate.btr1 = btr1;
    return sja1000_program_hardware(dev, dev->state != CAN_STATE_BUS_OFF);
}

int sja1000_set_filter(sja1000_dev_t *dev, const struct can_filter_cfg *cfg)
{
    if (!dev || !dev->initialized || !cfg) return -EINVAL;
    struct can_filter_cfg next = *cfg;
    int rc = sja1000_encode_filter(&next);
    if (rc != 0) return rc;

    dev->filter = next;
    return sja1000_program_hardware(dev, dev->state != CAN_STATE_BUS_OFF);
}

int sja1000_set_mode(sja1000_dev_t *dev, uint32_t mode)
{
    if (!dev || !dev->initialized) return -EINVAL;
    if (mode != CAN_MODE_NORMAL && mode != CAN_MODE_LISTEN_ONLY && mode != CAN_MODE_SELF_TEST) {
        return -EINVAL;
    }
    dev->mode = mode;
    return sja1000_program_hardware(dev, dev->state != CAN_STATE_BUS_OFF);
}

int sja1000_tx_frame(sja1000_dev_t *dev, const struct can_frame_qnx *frame)
{
    if (!dev || !dev->initialized || !frame) return -EINVAL;

    int vrc = can_validate_tx_frame(frame);
    if (vrc != 0) return vrc;

    if (dev->state == CAN_STATE_BUS_OFF) return -ENETDOWN;
    if (dev->mode == CAN_MODE_LISTEN_ONLY) return -EPERM;

    uint8_t sr = hw_rd(dev, SJA_SR);
    if (sr & SJA_SR_BS) {
        dev->state = CAN_STATE_BUS_OFF;
        return -ENETDOWN;
    }
    if ((sr & SJA_SR_TBS) == 0u) {
        return -EAGAIN;
    }

    uint8_t fi = (uint8_t)(frame->dlc & SJA_FRM_DLC_MASK);
    if (frame->flags & CAN_FLAG_RTR) fi |= SJA_FRM_RTR;

    if (frame->flags & CAN_FLAG_EFF) {
        fi |= SJA_FRM_EFF;
        hw_wr(dev, SJA_FRM, fi);
        hw_wr(dev, SJA_ID0, (uint8_t)((frame->id >> 21) & 0xFFu));
        hw_wr(dev, SJA_ID1, (uint8_t)((frame->id >> 13) & 0xFFu));
        hw_wr(dev, SJA_ID2, (uint8_t)((frame->id >> 5) & 0xFFu));
        hw_wr(dev, SJA_ID3, (uint8_t)((frame->id & 0x1Fu) << 3));
        if (!(frame->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < frame->dlc; i++) {
                hw_wr(dev, (uint8_t)(SJA_DATE + i), frame->data[i]);
            }
        }
    } else {
        hw_wr(dev, SJA_FRM, fi);
        hw_wr(dev, SJA_ID0, (uint8_t)((frame->id >> 3) & 0xFFu));
        hw_wr(dev, SJA_ID1, (uint8_t)((frame->id & 0x07u) << 5));
        if (!(frame->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < frame->dlc; i++) {
                hw_wr(dev, (uint8_t)(SJA_DATS + i), frame->data[i]);
            }
        }
    }

    /* Issue Transmission Request (add SRR in self-test mode for real silicon) */
    uint8_t cmr = SJA_CMR_TR;
    if (dev->mode == CAN_MODE_SELF_TEST) {
        cmr |= SJA_CMR_SRR;
    }
    hw_wr(dev, SJA_CMR, cmr);
    return 0;
}

static void read_rx_fifo_head(const sja1000_dev_t *dev, struct can_frame_qnx *frame)
{
    memset(frame, 0, sizeof *frame);
    uint8_t fi = hw_rd(dev, SJA_FRM);
    uint8_t dlc = (uint8_t)(fi & SJA_FRM_DLC_MASK);
    if (dlc > CAN_MAX_DLC) dlc = CAN_MAX_DLC;
    frame->dlc = dlc;

    if (fi & SJA_FRM_RTR) {
        frame->flags |= CAN_FLAG_RTR;
    }

    if (fi & SJA_FRM_EFF) {
        frame->flags |= CAN_FLAG_EFF;
        uint32_t id0 = hw_rd(dev, SJA_ID0);
        uint32_t id1 = hw_rd(dev, SJA_ID1);
        uint32_t id2 = hw_rd(dev, SJA_ID2);
        uint32_t id3 = hw_rd(dev, SJA_ID3);
        frame->id = (id0 << 21) | (id1 << 13) | (id2 << 5) | (id3 >> 3);
        if (!(frame->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < dlc; i++) {
                frame->data[i] = hw_rd(dev, (uint8_t)(SJA_DATE + i));
            }
        }
    } else {
        uint32_t id0 = hw_rd(dev, SJA_ID0);
        uint32_t id1 = hw_rd(dev, SJA_ID1);
        frame->id = (id0 << 3) | (id1 >> 5);
        if (!(frame->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < dlc; i++) {
                frame->data[i] = hw_rd(dev, (uint8_t)(SJA_DATS + i));
            }
        }
    }
}

void sja1000_handle_irq(sja1000_dev_t *dev, sja1000_rx_cb_t on_rx, void *cb_ctx, sja1000_irq_result_t *out)
{
    sja1000_irq_result_t res;
    memset(&res, 0, sizeof res);
    if (!dev || !dev->initialized) {
        if (out) *out = res;
        return;
    }

    uint8_t ir = hw_rd(dev, SJA_IR);
    uint8_t sr = hw_rd(dev, SJA_SR);
    res.ir = ir;
    res.sr = sr;

    if (ir & SJA_IR_TI) {
        res.tx_complete = true;
    }

    /*
     * Drain all available RX frames using SR.RBS (Receive Buffer Status).
     * Note: We intentionally loop on SR.RBS rather than SJA_RMC because QEMU's
     * can_sja1000.c does not implement reads from SJA_RMC (returns 0xFF).
     * Cap at 64 iterations to prevent infinite loop on faulty hardware.
     */
    for (uint32_t guard = 0; guard < 64u; guard++) {
        sr = hw_rd(dev, SJA_SR);
        if ((sr & SJA_SR_RBS) == 0u) break;

        struct can_frame_qnx frame;
        read_rx_fifo_head(dev, &frame);
        hw_wr(dev, SJA_CMR, SJA_CMR_RRB);
        res.rx_drained++;
        if (on_rx) {
            on_rx(cb_ctx, &frame);
        }
    }

    sr = hw_rd(dev, SJA_SR);
    res.sr = sr;

    if ((ir & SJA_IR_DOI) || (sr & SJA_SR_DOS)) {
        hw_wr(dev, SJA_CMR, SJA_CMR_CDO);
        res.overrun = true;
    }

    if (ir & SJA_IR_BEI) {
        (void)hw_rd(dev, SJA_ECC); /* Reading ECC re-arms capture */
        res.bus_error = true;
    }

    if (ir & SJA_IR_EPI) {
        res.error_passive = true;
        if (dev->state < CAN_STATE_ERROR_PASSIVE) {
            dev->state = CAN_STATE_ERROR_PASSIVE;
        }
    }

    if (sr & SJA_SR_BS) {
        res.bus_off = true;
        dev->state = CAN_STATE_BUS_OFF;
    } else if (sr & SJA_SR_ES) {
        if (dev->state == CAN_STATE_ERROR_ACTIVE) {
            dev->state = CAN_STATE_ERROR_WARNING;
        }
    } else if (dev->state != CAN_STATE_BUS_OFF) {
        dev->state = CAN_STATE_ERROR_ACTIVE;
    }

    if (out) *out = res;
}

void sja1000_inject_bus_off(sja1000_dev_t *dev)
{
    if (!dev || !dev->initialized) return;
    /* Place hardware in Reset Mode with interrupts disabled, matching SJA1000 Bus-Off entry */
    hw_wr(dev, SJA_IER, 0x00u);
    hw_wr(dev, SJA_MOD, SJA_MOD_RM | (dev->filter.single_mode ? SJA_MOD_AFM : 0u));
    dev->state = CAN_STATE_BUS_OFF;
}

int sja1000_recover_bus_off(sja1000_dev_t *dev)
{
    if (!dev || !dev->initialized) return -EINVAL;
    int rc = sja1000_program_hardware(dev, true);
    if (rc != 0) return rc;
    uint8_t sr = hw_rd(dev, SJA_SR);
    if (sr & SJA_SR_BS) {
        return -EIO;
    }
    dev->state = CAN_STATE_ERROR_ACTIVE;
    return 0;
}

void sja1000_dump_regs(const sja1000_dev_t *dev, struct can_reg_dump *dump)
{
    if (!dev || !dump) return;
    memset(dump, 0, sizeof *dump);
    for (uint8_t r = 0; r < 32u; r++) {
        /* Avoid destructive read of SJA_IR (0x03) during diagnostic dump */
        if (r == SJA_IR) {
            dump->regs[r] = 0x00u;
        } else {
            dump->regs[r] = hw_rd(dev, r);
        }
    }
    memcpy(dump->acr, dev->filter.acr, 4);
    memcpy(dump->amr, dev->filter.amr, 4);
    dump->btr0 = dev->bitrate.btr0;
    dump->btr1 = dev->bitrate.btr1;
    dump->ocr = dev->ocr;
    dump->cdr = dev->cdr;
}

void sja1000_read_hw_status(const sja1000_dev_t *dev, uint8_t *sr, uint8_t *txerr, uint8_t *rxerr, uint8_t *ecc)
{
    if (!dev || !dev->initialized) return;
    if (sr)    *sr    = hw_rd(dev, SJA_SR);
    if (txerr) *txerr = hw_rd(dev, SJA_TXERR);
    if (rxerr) *rxerr = hw_rd(dev, SJA_RXERR);
    if (ecc)   *ecc   = hw_rd(dev, SJA_ECC);
}

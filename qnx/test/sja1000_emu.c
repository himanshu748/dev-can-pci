/*
 * IronBus (dev-can-pci): In-memory SJA1000 PeliCAN + Virtual CAN Bus emulator.
 * Implements QEMU's exact PeliCAN filter, FIFO, and IRQ semantics.
 */
#include "sja1000_emu.h"
#include <string.h>

typedef struct {
    uint32_t id;
    uint32_t mask;
} emu_filter_t;

static void update_irq(sja1000_emu_t *s)
{
    bool next = (s->ier & s->ir) != 0u;
    if (next && !s->irq_level) {
        s->hw_irq_raises++;
    }
    s->irq_level = next;
    if (s->irq_cb) {
        s->irq_cb(s->irq_ctx, next);
    }
}

void emu_bus_init(emu_can_bus_t *bus)
{
    memset(bus, 0, sizeof *bus);
}

void emu_sja_init(sja1000_emu_t *s, emu_can_bus_t *bus, bool qemu_quirk_mode)
{
    memset(s, 0, sizeof *s);
    s->mode = SJA_MOD_RM;
    s->status = 0x3Cu; /* TBS | TCS | ... matching QEMU can_sja_hardware_reset */
    s->ewlr = 96u;
    s->qemu_quirk_mode = qemu_quirk_mode;
    s->bus = bus;
    if (bus && bus->count < EMU_MAX_NODES) {
        bus->nodes[bus->count++] = s;
    }
}

void emu_sja_set_irq_cb(sja1000_emu_t *s, emu_irq_cb_t cb, void *ctx)
{
    s->irq_cb = cb;
    s->irq_ctx = ctx;
}

static bool filter_match(const emu_filter_t *f, uint32_t can_id)
{
    return (can_id & f->mask) == (f->id & f->mask);
}

/* Matches QEMU can_sja_single_filter() bit-for-bit */
static void single_filter(emu_filter_t *f, const uint8_t *acr, const uint8_t *amr, bool ext)
{
    if (ext) {
        f->id = ((uint32_t)acr[0] << 21) | ((uint32_t)acr[1] << 13) |
                ((uint32_t)acr[2] << 5)  | ((uint32_t)acr[3] >> 3);
        if (acr[3] & 0x04u) f->id |= 0x40000000u; /* RTR bit */

        uint32_t m = ((uint32_t)amr[0] << 21) | ((uint32_t)amr[1] << 13) |
                     ((uint32_t)amr[2] << 5)  | ((uint32_t)amr[3] >> 3);
        f->mask = (~m) & CAN_EFF_MAX_ID;
        if (!(amr[3] & 0x04u)) f->mask |= 0x40000000u;
    } else {
        f->id = ((uint32_t)acr[0] << 3) | ((uint32_t)acr[1] >> 5);
        if (acr[1] & 0x10u) f->id |= 0x40000000u;

        uint32_t m = ((uint32_t)amr[0] << 3) | ((uint32_t)amr[1] >> 5);
        f->mask = (~m) & CAN_SFF_MAX_ID;
        if (!(amr[1] & 0x10u)) f->mask |= 0x40000000u;
    }
}

/* Matches QEMU can_sja_dual_filter() bit-for-bit */
static void dual_filter(emu_filter_t *f, const uint8_t *acr, const uint8_t *amr, bool ext)
{
    if (ext) {
        f->id = ((uint32_t)acr[0] << 21) | ((uint32_t)acr[1] << 13);
        uint32_t m = ((uint32_t)amr[0] << 21) | ((uint32_t)amr[1] << 13);
        f->mask = (~m) & CAN_EFF_MAX_ID & ~0x1FFFu;
    } else {
        f->id = ((uint32_t)acr[0] << 3) | ((uint32_t)acr[1] >> 5);
        if (acr[1] & 0x10u) f->id |= 0x40000000u;

        uint32_t m = ((uint32_t)amr[0] << 3) | ((uint32_t)amr[1] >> 5);
        f->mask = (~m) & CAN_SFF_MAX_ID;
        if (!(amr[1] & 0x10u)) f->mask |= 0x40000000u;
    }
}

/* Matches QEMU can_sja_accept_filter() */
static bool accept_filter(const sja1000_emu_t *s, const struct can_frame_qnx *fr)
{
    if (!(s->clock & SJA_CDR_PELICAN)) return true;

    emu_filter_t f;
    uint32_t qid = fr->id | ((fr->flags & CAN_FLAG_RTR) ? 0x40000000u : 0u);
    bool ext = (fr->flags & CAN_FLAG_EFF) != 0u;

    if (s->mode & SJA_MOD_AFM) {
        /* Single filter */
        if (ext) {
            single_filter(&f, s->code_mask + 0, s->code_mask + 4, true);
            return filter_match(&f, qid);
        } else {
            single_filter(&f, s->code_mask + 0, s->code_mask + 4, false);
            if (!filter_match(&f, qid)) return false;
            if (fr->flags & CAN_FLAG_RTR) return true;
            if (fr->dlc == 0u) return true;
            if ((fr->data[0] & (uint8_t)~s->code_mask[6]) != (s->code_mask[2] & (uint8_t)~s->code_mask[6])) return false;
            if (fr->dlc < 2u) return true;
            return (fr->data[1] & (uint8_t)~s->code_mask[7]) == (s->code_mask[3] & (uint8_t)~s->code_mask[7]);
        }
    } else {
        /* Dual filter */
        if (ext) {
            dual_filter(&f, s->code_mask + 0, s->code_mask + 4, true);
            if (filter_match(&f, qid)) return true;
            dual_filter(&f, s->code_mask + 2, s->code_mask + 6, true);
            return filter_match(&f, qid);
        } else {
            dual_filter(&f, s->code_mask + 0, s->code_mask + 4, false);
            if (filter_match(&f, qid)) {
                uint8_t expect = (uint8_t)((s->code_mask[1] << 4) | (s->code_mask[3] & 0x0Fu));
                uint8_t mask = (uint8_t)~((s->code_mask[5] << 4) | (s->code_mask[7] & 0x0Fu));
                if ((fr->data[0] & mask) == (expect & mask)) return true;
            }
            dual_filter(&f, s->code_mask + 2, s->code_mask + 6, false);
            return filter_match(&f, qid);
        }
    }
}

static void buff2frame(const uint8_t *b, struct can_frame_qnx *fr)
{
    memset(fr, 0, sizeof *fr);
    fr->dlc = (uint8_t)(b[0] & 0x0Fu);
    if (fr->dlc > CAN_MAX_DLC) fr->dlc = CAN_MAX_DLC;
    if (b[0] & SJA_FRM_RTR) fr->flags |= CAN_FLAG_RTR;
    if (b[0] & SJA_FRM_EFF) {
        fr->flags |= CAN_FLAG_EFF;
        fr->id = ((uint32_t)b[1] << 21) | ((uint32_t)b[2] << 13) |
                 ((uint32_t)b[3] << 5)  | ((uint32_t)b[4] >> 3);
        if (!(fr->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < fr->dlc; i++) fr->data[i] = b[5 + i];
        }
    } else {
        fr->id = ((uint32_t)b[1] << 3) | ((uint32_t)b[2] >> 5);
        if (!(fr->flags & CAN_FLAG_RTR)) {
            for (uint8_t i = 0; i < fr->dlc; i++) fr->data[i] = b[3 + i];
        }
    }
}

static uint32_t frame2buff(const struct can_frame_qnx *fr, uint8_t *b)
{
    b[0] = (uint8_t)(fr->dlc & 0x0Fu);
    if (fr->flags & CAN_FLAG_RTR) b[0] |= SJA_FRM_RTR;
    if (fr->flags & CAN_FLAG_EFF) {
        b[0] |= SJA_FRM_EFF;
        b[1] = (uint8_t)((fr->id >> 21) & 0xFFu);
        b[2] = (uint8_t)((fr->id >> 13) & 0xFFu);
        b[3] = (uint8_t)((fr->id >> 5) & 0xFFu);
        b[4] = (uint8_t)((fr->id & 0x1Fu) << 3);
        if (fr->flags & CAN_FLAG_RTR) return 5u;
        for (uint8_t i = 0; i < fr->dlc; i++) b[5 + i] = fr->data[i];
        return 5u + fr->dlc;
    } else {
        b[1] = (uint8_t)((fr->id >> 3) & 0xFFu);
        b[2] = (uint8_t)((fr->id & 0x07u) << 5);
        if (fr->flags & CAN_FLAG_RTR) return 3u;
        for (uint8_t i = 0; i < fr->dlc; i++) b[3 + i] = fr->data[i];
        return 3u + fr->dlc;
    }
}

static void sja_receive_frame(sja1000_emu_t *s, const struct can_frame_qnx *fr)
{
    if (s->mode & SJA_MOD_RM) return;
    if (!accept_filter(s, fr)) {
        s->hw_filter_rejected++;
        return;
    }
    s->hw_filter_accepted++;

    uint8_t raw[13];
    uint32_t len = frame2buff(fr, raw);
    if (s->rx_cnt + len > EMU_RX_FIFO_BYTES) {
        s->status |= SJA_SR_DOS;
        s->ir |= SJA_IR_DOI;
        s->hw_overruns++;
        update_irq(s);
        return;
    }

    for (uint32_t i = 0; i < len; i++) {
        s->rx_buff[s->rx_ptr] = raw[i];
        s->rx_ptr = (s->rx_ptr + 1u) % EMU_RX_FIFO_BYTES;
    }
    s->rx_cnt += len;
    s->rxmsg_cnt++;
    s->status |= SJA_SR_RBS;
    s->ir |= SJA_IR_RI;
    update_irq(s);
}

static void bus_broadcast(sja1000_emu_t *sender, const struct can_frame_qnx *fr, bool self_rx)
{
    if (!sender->bus) {
        if (self_rx) sja_receive_frame(sender, fr);
        return;
    }
    sender->bus->frames_sent++;
    for (uint32_t i = 0; i < sender->bus->count; i++) {
        sja1000_emu_t *dst = sender->bus->nodes[i];
        if (dst == sender && !self_rx) continue;
        sja_receive_frame(dst, fr);
    }
}

uint8_t emu_sja_read(void *ctx, uint8_t reg)
{
    sja1000_emu_t *s = (sja1000_emu_t *)ctx;
    switch (reg) {
    case SJA_MOD: return s->mode;
    case SJA_CMR: return 0x00u;
    case SJA_SR:  return s->status;
    case SJA_IR: {
        uint8_t val = s->ir;
        s->ir = 0x00u;
        if (s->rxmsg_cnt > 0u) s->ir |= SJA_IR_RI;
        update_irq(s);
        return val;
    }
    case SJA_IER:   return s->ier;
    case SJA_BTR0:  return s->qemu_quirk_mode ? 0x00u : s->btr0;
    case SJA_BTR1:  return s->qemu_quirk_mode ? 0x00u : s->btr1;
    case SJA_OCR:   return s->qemu_quirk_mode ? 0x00u : s->ocr;
    case SJA_ECC:   return s->qemu_quirk_mode ? 0x00u : s->ecc;
    case SJA_EWLR:  return s->qemu_quirk_mode ? 0x00u : s->ewlr;
    case SJA_RXERR: return s->qemu_quirk_mode ? 0x00u : s->rxerr;
    case SJA_TXERR: return s->qemu_quirk_mode ? 0x00u : s->txerr;
    case SJA_RMC:   return s->qemu_quirk_mode ? 0xFFu : s->rxmsg_cnt;
    case SJA_RBSA:  return s->qemu_quirk_mode ? 0xFFu : s->rxbuf_start;
    case SJA_CDR:   return s->clock;
    default:
        if (reg >= 16u && reg <= 28u) {
            if (s->mode & SJA_MOD_RM) {
                return (reg < 24u) ? s->code_mask[reg - 16u] : 0x00u;
            }
            return s->rx_buff[(s->rxbuf_start + (reg - 16u)) % EMU_RX_FIFO_BYTES];
        }
        return 0xFFu;
    }
}

void emu_sja_write(void *ctx, uint8_t reg, uint8_t val)
{
    sja1000_emu_t *s = (sja1000_emu_t *)ctx;
    switch (reg) {
    case SJA_MOD: {
        uint8_t prev = s->mode;
        s->mode = val & 0x1Fu;
        if ((prev & SJA_MOD_RM) && !(s->mode & SJA_MOD_RM)) {
            /* Transition Reset -> Operating clears Bus-Off status & error counters if cleared */
            s->status &= (uint8_t)~(SJA_SR_BS | SJA_SR_ES);
            s->rxmsg_cnt = 0u;
            s->rx_cnt = 0u;
            s->rxbuf_start = 0u;
            s->rx_ptr = 0u;
            s->status &= (uint8_t)~SJA_SR_RBS;
            s->status |= (SJA_SR_TBS | SJA_SR_TCS);
        }
        break;
    }
    case SJA_CMR:
        if (val & SJA_CMR_TR) {
            struct can_frame_qnx fr;
            buff2frame(s->tx_buff, &fr);
            bool self_rx = !s->qemu_quirk_mode && ((val & SJA_CMR_SRR) != 0u) && ((s->mode & SJA_MOD_STM) != 0u);
            s->status &= (uint8_t)~(SJA_SR_TBS | SJA_SR_TCS);
            bus_broadcast(s, &fr, self_rx);
            s->status |= (SJA_SR_TBS | SJA_SR_TCS);
            s->status &= (uint8_t)~SJA_SR_TS;
            s->ir |= SJA_IR_TI;
            update_irq(s);
        }
        if (val & SJA_CMR_RRB) {
            if (s->rxmsg_cnt > 0u) {
                uint8_t fi = s->rx_buff[s->rxbuf_start];
                uint32_t cnt = 3u;
                if (fi & SJA_FRM_EFF) cnt += 2u;
                if (!(fi & SJA_FRM_RTR)) cnt += (fi & 0x0Fu);
                s->rxbuf_start = (uint8_t)((s->rxbuf_start + cnt) % EMU_RX_FIFO_BYTES);
                s->rx_cnt = (s->rx_cnt >= cnt) ? (s->rx_cnt - cnt) : 0u;
                s->rxmsg_cnt--;
                if (s->rxmsg_cnt == 0u) {
                    s->status &= (uint8_t)~SJA_SR_RBS;
                    s->ir &= (uint8_t)~SJA_IR_RI;
                    update_irq(s);
                }
            }
        }
        if (val & SJA_CMR_CDO) {
            s->status &= (uint8_t)~SJA_SR_DOS;
            s->ir &= (uint8_t)~SJA_IR_DOI;
            update_irq(s);
        }
        break;
    case SJA_IER:
        s->ier = val;
        update_irq(s);
        break;
    case SJA_BTR0:  if (s->mode & SJA_MOD_RM) s->btr0 = val; break;
    case SJA_BTR1:  if (s->mode & SJA_MOD_RM) s->btr1 = val; break;
    case SJA_OCR:   if (s->mode & SJA_MOD_RM) s->ocr = val; break;
    case SJA_EWLR:  if (s->mode & SJA_MOD_RM) s->ewlr = val; break;
    case SJA_RXERR: if (s->mode & SJA_MOD_RM) s->rxerr = val; break;
    case SJA_TXERR: if (s->mode & SJA_MOD_RM) s->txerr = val; break;
    case SJA_CDR:   s->clock = val; break;
    default:
        if (reg >= 16u && reg <= 28u) {
            if (s->mode & SJA_MOD_RM) {
                if (reg < 24u) s->code_mask[reg - 16u] = val;
            } else {
                if (reg == 16u) s->status |= SJA_SR_TS;
                s->tx_buff[reg - 16u] = val;
            }
        }
        break;
    }
}

void emu_sja_trigger_hw_busoff(sja1000_emu_t *s)
{
    s->txerr = 255u;
    s->status |= (SJA_SR_BS | SJA_SR_ES);
    s->mode |= SJA_MOD_RM;
    s->ir |= SJA_IR_EI;
    update_irq(s);
}

uint8_t emu_mioe3680_io_read(emu_mioe3680_bar_t *bar, uint16_t offset)
{
    if (!bar || !bar->chip || offset >= MIOE3680_BAR_BYTES) return 0x00u;
    return emu_sja_read(bar->chip, (uint8_t)(offset >> 2));
}

void emu_mioe3680_io_write(emu_mioe3680_bar_t *bar, uint16_t offset, uint8_t val)
{
    if (!bar || !bar->chip || offset >= MIOE3680_BAR_BYTES) return;
    emu_sja_write(bar->chip, (uint8_t)(offset >> 2), val);
}

static void kvaser_irq_router(void *ctx, bool asserted)
{
    emu_kvaser_card_t *c = (emu_kvaser_card_t *)ctx;
    c->sja_irq_level = asserted;
    bool next = asserted && ((c->s5920_intcsr & S5920_INTCSR_ADDON_INT_EN) != 0u);
    if (next && !c->pci_irq_level) {
        c->pci_irq_raises++;
    }
    c->pci_irq_level = next;
}

void emu_kvaser_init(emu_kvaser_card_t *card, emu_can_bus_t *bus)
{
    memset(card, 0, sizeof *card);
    emu_sja_init(&card->chip, bus, true);
    emu_sja_set_irq_cb(&card->chip, kvaser_irq_router, card);
}

uint32_t emu_kvaser_s5920_rd32(emu_kvaser_card_t *card, uint16_t offset)
{
    if (offset != S5920_REG_INTCSR) return 0u;
    uint32_t v = card->s5920_intcsr & ~S5920_INTCSR_INT_ASSERTED;
    if (card->sja_irq_level) v |= S5920_INTCSR_INT_ASSERTED;
    return v;
}

void emu_kvaser_s5920_wr32(emu_kvaser_card_t *card, uint16_t offset, uint32_t val)
{
    if (offset != S5920_REG_INTCSR) return;
    card->s5920_intcsr = val;
    kvaser_irq_router(card, card->sja_irq_level);
}

/*
 * IronBus (dev-can-pci): In-memory hardware-accurate SJA1000 PeliCAN + Virtual CAN Bus emulator
 * matching QEMU's hw/net/can/can_sja1000.c, can_mioe3680_pci.c, and can_kvaser_pci.c.
 */
#ifndef QNX_PCICAN_SJA1000_EMU_H
#define QNX_PCICAN_SJA1000_EMU_H

#include <stdint.h>
#include <stdbool.h>
#include "../sja1000.h"

#define EMU_RX_FIFO_BYTES 64u
#define EMU_MAX_NODES     4u

typedef struct sja1000_emu sja1000_emu_t;
typedef struct emu_can_bus emu_can_bus_t;

typedef void (*emu_irq_cb_t)(void *ctx, bool asserted);

struct sja1000_emu {
    uint8_t mode;
    uint8_t status;
    uint8_t ir;
    uint8_t ier;
    uint8_t btr0;
    uint8_t btr1;
    uint8_t ocr;
    uint8_t ewlr;
    uint8_t rxerr;
    uint8_t txerr;
    uint8_t ecc;
    uint8_t clock;
    uint8_t code_mask[8]; /* ACR0..3, AMR0..3 */
    uint8_t tx_buff[13];
    uint8_t rx_buff[EMU_RX_FIFO_BYTES];
    uint32_t rx_ptr;
    uint32_t rx_cnt;
    uint8_t rxbuf_start;
    uint8_t rxmsg_cnt;

    /* Diagnostics for test assertions */
    uint64_t hw_filter_accepted;
    uint64_t hw_filter_rejected;
    uint64_t hw_overruns;
    uint64_t hw_irq_raises;
    bool     irq_level;

    /* Optional QEMU strict mode: emulate QEMU stubs (BTR/ERR reads return 0, RMC returns 0xFF) */
    bool     qemu_quirk_mode;

    emu_can_bus_t *bus;
    emu_irq_cb_t   irq_cb;
    void          *irq_ctx;
};

struct emu_can_bus {
    sja1000_emu_t *nodes[EMU_MAX_NODES];
    uint32_t       count;
    uint64_t       frames_sent;
};

/* MIOe-3680 stride-4 PCI I/O adapter */
typedef struct emu_mioe3680_bar {
    sja1000_emu_t *chip;
} emu_mioe3680_bar_t;

/* Kvaser S5920 bridge + SJA1000 adapter */
typedef struct emu_kvaser_card {
    sja1000_emu_t chip;
    uint32_t      s5920_intcsr;
    bool          sja_irq_level;
    bool          pci_irq_level;
    uint64_t      pci_irq_raises;
} emu_kvaser_card_t;

void emu_bus_init(emu_can_bus_t *bus);
void emu_sja_init(sja1000_emu_t *s, emu_can_bus_t *bus, bool qemu_quirk_mode);
void emu_sja_set_irq_cb(sja1000_emu_t *s, emu_irq_cb_t cb, void *ctx);

uint8_t emu_sja_read(void *ctx, uint8_t reg);
void    emu_sja_write(void *ctx, uint8_t reg, uint8_t val);

/* Simulate hardware Bus-Off interrupt (TXERR=255, SR.BS=1, MOD.RM=1, IR.EI=1) */
void emu_sja_trigger_hw_busoff(sja1000_emu_t *s);

/* MIOe-3680 I/O port helpers (4-byte stride like QEMU can_mioe3680_pci.c) */
uint8_t emu_mioe3680_io_read(emu_mioe3680_bar_t *bar, uint16_t offset);
void    emu_mioe3680_io_write(emu_mioe3680_bar_t *bar, uint16_t offset, uint8_t val);

/* Kvaser PCI helpers (S5920 INTCSR gate on BAR0 + SJA1000 stride-1 on BAR1) */
void     emu_kvaser_init(emu_kvaser_card_t *card, emu_can_bus_t *bus);
uint32_t emu_kvaser_s5920_rd32(emu_kvaser_card_t *card, uint16_t offset);
void     emu_kvaser_s5920_wr32(emu_kvaser_card_t *card, uint16_t offset, uint32_t val);

#endif /* QNX_PCICAN_SJA1000_EMU_H */

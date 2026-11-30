/*
 * IronBus (dev-can-pci): Portable Philips/NXP SJA1000 PeliCAN register definitions and core driver API.
 * Hardware-independent: communicates with hardware strictly via sja1000_hw_ops_t callbacks.
 */
#ifndef QNX_PCICAN_SJA1000_H
#define QNX_PCICAN_SJA1000_H

#include <stdint.h>
#include <stdbool.h>
#include "can_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Supported QEMU PCI CAN cards (verified against upstream QEMU hw/net/can/) */
#define PCI_VID_MIOE3680          0x13FEu /* Advantech MIOe-3680 dual-port PCI CAN */
#define PCI_DID_MIOE3680          0xC302u
#define MIOE3680_SJA_COUNT        2u
#define MIOE3680_REG_STRIDE       4u      /* addr >> 2 in QEMU can_mioe3680_pci.c */
#define MIOE3680_BAR_BYTES        0x80u

#define PCI_VID_KVASER            0x10E8u /* Kvaser PCICANx single-port PCI CAN */
#define PCI_DID_KVASER            0x8406u
#define KVASER_SJA_COUNT          1u
#define KVASER_REG_STRIDE         1u      /* direct 1-byte stride in QEMU can_kvaser_pci.c */
#define KVASER_BAR_S5920          0u
#define KVASER_BAR_SJA            1u
#define KVASER_BAR_XILINX         2u
#define S5920_REG_INTCSR          0x38u
#define S5920_INTCSR_ADDON_INT_EN 0x00002000u
#define S5920_INTCSR_INT_ASSERTED 0x00800000u
#define KVASER_XILINX_VERINT      0x07u

/* SJA1000 PeliCAN register offsets */
#define SJA_MOD       0x00u /* Mode register */
#define SJA_CMR       0x01u /* Command register (write-only) */
#define SJA_SR        0x02u /* Status register (read-only) */
#define SJA_IR        0x03u /* Interrupt register (read-to-clear except RI) */
#define SJA_IER       0x04u /* Interrupt Enable register */
#define SJA_BTR0      0x06u /* Bus Timing 0 (reset mode) */
#define SJA_BTR1      0x07u /* Bus Timing 1 (reset mode) */
#define SJA_OCR       0x08u /* Output Control (reset mode) */
#define SJA_ALC       0x0Bu /* Arbitration Lost Capture */
#define SJA_ECC       0x0Cu /* Error Code Capture */
#define SJA_EWLR      0x0Du /* Error Warning Limit (reset mode) */
#define SJA_RXERR     0x0Eu /* RX Error Counter */
#define SJA_TXERR     0x0Fu /* TX Error Counter */
#define SJA_FRM       0x10u /* Frame Information (operating mode) */
#define SJA_ID0       0x11u /* ID byte 0 */
#define SJA_ID1       0x12u /* ID byte 1 */
#define SJA_ID2       0x13u /* ID byte 2 (EFF) / Data 0 (SFF) */
#define SJA_ID3       0x14u /* ID byte 3 (EFF) / Data 1 (SFF) */
#define SJA_DATS      0x13u /* Data start for SFF (0x13..0x1A) */
#define SJA_DATE      0x15u /* Data start for EFF (0x15..0x1C) */
#define SJA_ACR0      0x10u /* Acceptance Code 0..3 (reset mode: 0x10..0x13) */
#define SJA_AMR0      0x14u /* Acceptance Mask 0..3 (reset mode: 0x14..0x17) */
#define SJA_RMC       0x1Du /* RX Message Counter */
#define SJA_RBSA      0x1Eu /* RX Buffer Start Address */
#define SJA_CDR       0x1Fu /* Clock Divider register */

/* SJA_MOD bits */
#define SJA_MOD_RM    0x01u /* Reset Mode */
#define SJA_MOD_LOM   0x02u /* Listen Only Mode */
#define SJA_MOD_STM   0x04u /* Self Test Mode */
#define SJA_MOD_AFM   0x08u /* Acceptance Filter Mode (1 = single, 0 = dual) */
#define SJA_MOD_SM    0x10u /* Sleep Mode */

/* SJA_CMR bits */
#define SJA_CMR_TR    0x01u /* Transmission Request */
#define SJA_CMR_AT    0x02u /* Abort Transmission */
#define SJA_CMR_RRB   0x04u /* Release Receive Buffer */
#define SJA_CMR_CDO   0x08u /* Clear Data Overrun */
#define SJA_CMR_SRR   0x10u /* Self Reception Request */

/* SJA_SR bits */
#define SJA_SR_RBS    0x01u /* Receive Buffer Status (1 = >=1 message available) */
#define SJA_SR_DOS    0x02u /* Data Overrun Status */
#define SJA_SR_TBS    0x04u /* Transmit Buffer Status (1 = released/ready) */
#define SJA_SR_TCS    0x08u /* Transmission Complete Status */
#define SJA_SR_RS     0x10u /* Receive Status */
#define SJA_SR_TS     0x20u /* Transmit Status */
#define SJA_SR_ES     0x40u /* Error Status (RXERR or TXERR >= EWLR) */
#define SJA_SR_BS     0x80u /* Bus Status (1 = Bus-Off) */

/* SJA_IR and SJA_IER bits */
#define SJA_IR_RI     0x01u /* Receive Interrupt */
#define SJA_IR_TI     0x02u /* Transmit Interrupt */
#define SJA_IR_EI     0x04u /* Error Warning / Bus-Off Interrupt */
#define SJA_IR_DOI    0x08u /* Data Overrun Interrupt */
#define SJA_IR_WUI    0x10u /* Wake-Up Interrupt */
#define SJA_IR_EPI    0x20u /* Error Passive Interrupt */
#define SJA_IR_ALI    0x40u /* Arbitration Lost Interrupt */
#define SJA_IR_BEI    0x80u /* Bus Error Interrupt */

#define SJA_IER_DEFAULT (SJA_IR_RI | SJA_IR_TI | SJA_IR_EI | SJA_IR_DOI | SJA_IR_EPI | SJA_IR_BEI)

/* SJA_CDR bits */
#define SJA_CDR_PELICAN  0x80u /* Enable PeliCAN mode */
#define SJA_CDR_CLK_OFF  0x08u /* Disable CLKOUT pin */

/* SJA_OCR normal output mode */
#define SJA_OCR_NORMAL   0x1Au /* Normal push-pull TX0/TX1 */

/* SJA_FRM frame info byte bits */
#define SJA_FRM_EFF      0x80u
#define SJA_FRM_RTR      0x40u
#define SJA_FRM_DLC_MASK 0x0Fu

/* Hardware access abstraction (implemented by QNX in8/out8 or host emulator) */
typedef struct sja1000_hw_ops {
    uint8_t (*read_reg)(void *ctx, uint8_t reg);
    void    (*write_reg)(void *ctx, uint8_t reg, uint8_t val);
    void    *ctx;
} sja1000_hw_ops_t;

/* Core SJA1000 controller state */
typedef struct sja1000_dev {
    sja1000_hw_ops_t      ops;
    struct can_bitrate_cfg bitrate;
    struct can_filter_cfg  filter;
    uint32_t              mode;      /* enum can_mode */
    uint32_t              state;     /* enum can_ctrl_state */
    uint8_t               ocr;
    uint8_t               cdr;
    uint8_t               ier;
    bool                  initialized;
} sja1000_dev_t;

/* Result of draining one interrupt event from SJA1000 */
typedef struct sja1000_irq_result {
    uint8_t  ir;           /* Raw SJA_IR value read */
    uint8_t  sr;           /* Raw SJA_SR value read */
    uint32_t rx_drained;   /* Number of RX frames read from hardware FIFO */
    bool     tx_complete;  /* TI bit was set */
    bool     overrun;      /* DOI or DOS cleared */
    bool     bus_off;      /* Bus-Off detected (SR.BS set) */
    bool     error_passive;/* EPI bit set */
    bool     bus_error;    /* BEI bit set */
} sja1000_irq_result_t;

/* Callback invoked for each frame drained from the SJA1000 RX FIFO */
typedef void (*sja1000_rx_cb_t)(void *cb_ctx, const struct can_frame_qnx *frame);

/* Bitrate lookup (16 MHz XTAL -> BTR0/BTR1). Returns 0 on success, -EINVAL if unsupported. */
int sja1000_bitrate_to_btr(uint32_t bitrate, uint8_t *btr0, uint8_t *btr1);

/* Validate and encode acceptance filter into SJA1000 ACR[4]/AMR[4]. Returns 0 or -EINVAL. */
int sja1000_encode_filter(struct can_filter_cfg *cfg);

/* Initialize SJA1000 in PeliCAN mode, default open filter, given bitrate, normal mode. */
int sja1000_init(sja1000_dev_t *dev, const sja1000_hw_ops_t *ops, uint32_t bitrate);

/* Reconfigure bitrate, acceptance filter, or operating mode (safely enters/exits reset mode). */
int sja1000_set_bitrate(sja1000_dev_t *dev, uint32_t bitrate);
int sja1000_set_filter(sja1000_dev_t *dev, const struct can_filter_cfg *cfg);
int sja1000_set_mode(sja1000_dev_t *dev, uint32_t mode);

/* Transmit a validated CAN frame. Returns 0, -EINVAL, -EPERM (listen-only), -ENETDOWN (bus-off), -EAGAIN (TX busy). */
int sja1000_tx_frame(sja1000_dev_t *dev, const struct can_frame_qnx *frame);

/* Drain pending interrupt causes and all RX FIFO frames from hardware. */
void sja1000_handle_irq(sja1000_dev_t *dev, sja1000_rx_cb_t on_rx, void *cb_ctx, sja1000_irq_result_t *out);

/* Enter simulated/controlled Bus-Off state (places controller in Reset Mode with IRQs disabled). */
void sja1000_inject_bus_off(sja1000_dev_t *dev);

/* Perform deterministic SJA1000 Bus-Off recovery sequence back to Error-Active Operating Mode. */
int sja1000_recover_bus_off(sja1000_dev_t *dev);

/* Capture live SJA1000 register snapshot (0x00..0x1F) + shadow reset-mode parameters. */
void sja1000_dump_regs(const sja1000_dev_t *dev, struct can_reg_dump *dump);

/* Read current error counters & status register into stats fields. */
void sja1000_read_hw_status(const sja1000_dev_t *dev, uint8_t *sr, uint8_t *txerr, uint8_t *rxerr, uint8_t *ecc);

#ifdef __cplusplus
}
#endif

#endif /* QNX_PCICAN_SJA1000_H */

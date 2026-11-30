/*
 * IronBus (dev-can-pci): Comprehensive host unit & hardware-emulation test suite.
 * Exercises SJA1000 register sequencing, QEMU MIOe-3680 stride-4 & Kvaser S5920 IRQ bridge,
 * dual-controller CAN bus TX->IRQ->RX, 11-bit SFF & 29-bit EFF, RTR, hardware acceptance filters,
 * boundary EINVAL/EPERM/ENETDOWN rejections, ring overflow, latency percentiles, and Bus-Off recovery.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../can_abi.h"
#include "../can_ring.h"
#include "../sja1000.h"
#include "sja1000_emu.h"

static int g_passed = 0;

#define RUN_TEST(fn) do { \
    printf("  [RUN ] %s\n", #fn); \
    fn(); \
    g_passed++; \
    printf("  [PASS] %s\n", #fn); \
} while (0)

typedef struct {
    can_ring_t ring;
    uint64_t   rx_cb_count;
} rx_sink_t;

static void on_rx_push(void *ctx, const struct can_frame_qnx *fr)
{
    rx_sink_t *sink = (rx_sink_t *)ctx;
    sink->rx_cb_count++;
    (void)can_ring_push(&sink->ring, fr);
}

/* Wrapper using MIOe-3680 stride-4 I/O port offsets */
static uint8_t mioe_ops_rd(void *ctx, uint8_t reg)
{
    return emu_mioe3680_io_read((emu_mioe3680_bar_t *)ctx, (uint16_t)(reg * MIOE3680_REG_STRIDE));
}

static void mioe_ops_wr(void *ctx, uint8_t reg, uint8_t val)
{
    emu_mioe3680_io_write((emu_mioe3680_bar_t *)ctx, (uint16_t)(reg * MIOE3680_REG_STRIDE), val);
}

static void test_bitrate_table_and_validation(void)
{
    uint8_t b0 = 0, b1 = 0;
    assert(sja1000_bitrate_to_btr(125000, &b0, &b1) == 0 && b0 == 0x03 && b1 == 0x1C);
    assert(sja1000_bitrate_to_btr(250000, &b0, &b1) == 0 && b0 == 0x01 && b1 == 0x1C);
    assert(sja1000_bitrate_to_btr(500000, &b0, &b1) == 0 && b0 == 0x00 && b1 == 0x1C);
    assert(sja1000_bitrate_to_btr(1000000, &b0, &b1) == 0 && b0 == 0x00 && b1 == 0x14);
    assert(sja1000_bitrate_to_btr(33333, &b0, &b1) == -EINVAL);
    assert(sja1000_bitrate_to_btr(0, &b0, &b1) == -EINVAL);
}

static void test_boundary_frame_rejection(void)
{
    struct can_frame_qnx f;
    memset(&f, 0, sizeof f);
    f.id = 0x7FF;
    f.dlc = 8;
    assert(can_validate_tx_frame(&f) == 0);

    /* DLC > 8 -> EINVAL */
    f.dlc = 9;
    assert(can_validate_tx_frame(&f) == -EINVAL);
    f.dlc = 8;

    /* Standard ID > 0x7FF without EFF flag -> EINVAL */
    f.id = 0x800;
    assert(can_validate_tx_frame(&f) == -EINVAL);

    /* Extended ID up to 0x1FFFFFFF -> OK; > 0x1FFFFFFF -> EINVAL */
    f.flags = CAN_FLAG_EFF;
    f.id = 0x1FFFFFFFu;
    assert(can_validate_tx_frame(&f) == 0);
    f.id = 0x20000000u;
    assert(can_validate_tx_frame(&f) == -EINVAL);

    /* Invalid TX flag bits -> EINVAL */
    f.id = 0x123;
    f.flags = CAN_FLAG_ERR;
    assert(can_validate_tx_frame(&f) == -EINVAL);
    assert(can_validate_tx_frame(NULL) == -EINVAL);
}

static void test_dual_mioe3680_sff_eff_rtr_roundtrip(void)
{
    emu_can_bus_t bus;
    emu_bus_init(&bus);

    sja1000_emu_t hw0, hw1;
    emu_sja_init(&hw0, &bus, true); /* QEMU quirk mode enabled! */
    emu_sja_init(&hw1, &bus, true);

    emu_mioe3680_bar_t bar0 = { .chip = &hw0 };
    emu_mioe3680_bar_t bar1 = { .chip = &hw1 };
    sja1000_hw_ops_t ops0 = { .read_reg = mioe_ops_rd, .write_reg = mioe_ops_wr, .ctx = &bar0 };
    sja1000_hw_ops_t ops1 = { .read_reg = mioe_ops_rd, .write_reg = mioe_ops_wr, .ctx = &bar1 };

    sja1000_dev_t d0, d1;
    assert(sja1000_init(&d0, &ops0, CAN_BITRATE_500K) == 0);
    assert(sja1000_init(&d1, &ops1, CAN_BITRATE_500K) == 0);
    assert((hw0.clock & SJA_CDR_PELICAN) != 0);
    assert((hw0.mode & SJA_MOD_RM) == 0);
    assert((hw1.mode & SJA_MOD_AFM) != 0);

    rx_sink_t sink1;
    memset(&sink1, 0, sizeof sink1);
    can_ring_init(&sink1.ring);

    /* 1. 11-bit Standard Data Frame */
    struct can_frame_qnx tx = { .id = 0x123, .dlc = 8, .flags = 0, .data = {0xDE,0xAD,0xBE,0xEF,0x01,0x02,0x03,0x04} };
    assert(sja1000_tx_frame(&d0, &tx) == 0);
    assert(hw0.irq_level == true); /* TI IRQ raised on sender */
    assert(hw1.irq_level == true); /* RI IRQ raised on receiver */

    sja1000_irq_result_t r0, r1;
    sja1000_handle_irq(&d0, NULL, NULL, &r0);
    assert(r0.tx_complete == true && r0.rx_drained == 0);
    assert(hw0.irq_level == false); /* TI cleared */

    sja1000_handle_irq(&d1, on_rx_push, &sink1, &r1);
    assert(r1.rx_drained == 1);
    assert(hw1.irq_level == false); /* RI cleared after FIFO drained */

    struct can_frame_qnx rx;
    assert(can_ring_pop(&sink1.ring, &rx));
    assert(rx.id == 0x123 && rx.dlc == 8 && rx.flags == 0);
    assert(memcmp(rx.data, tx.data, 8) == 0);

    /* 2. 29-bit Extended Data Frame */
    struct can_frame_qnx tx_eff = { .id = 0x18DAF110u, .dlc = 5, .flags = CAN_FLAG_EFF, .data = {0x11,0x22,0x33,0x44,0x55} };
    assert(sja1000_tx_frame(&d0, &tx_eff) == 0);
    sja1000_handle_irq(&d0, NULL, NULL, &r0);
    sja1000_handle_irq(&d1, on_rx_push, &sink1, &r1);
    assert(r1.rx_drained == 1);
    assert(can_ring_pop(&sink1.ring, &rx));
    assert(rx.id == 0x18DAF110u && rx.dlc == 5 && (rx.flags & CAN_FLAG_EFF));
    assert(memcmp(rx.data, tx_eff.data, 5) == 0);

    /* 3. Remote Transmission Request (RTR) */
    struct can_frame_qnx tx_rtr = { .id = 0x3A5, .dlc = 4, .flags = CAN_FLAG_RTR };
    assert(sja1000_tx_frame(&d0, &tx_rtr) == 0);
    sja1000_handle_irq(&d0, NULL, NULL, &r0);
    sja1000_handle_irq(&d1, on_rx_push, &sink1, &r1);
    assert(r1.rx_drained == 1);
    assert(can_ring_pop(&sink1.ring, &rx));
    assert(rx.id == 0x3A5 && rx.dlc == 4 && (rx.flags & CAN_FLAG_RTR));
}

static void test_hardware_acceptance_filter_sff_and_eff(void)
{
    emu_can_bus_t bus;
    emu_bus_init(&bus);
    sja1000_emu_t hw0, hw1;
    emu_sja_init(&hw0, &bus, true);
    emu_sja_init(&hw1, &bus, true);

    sja1000_hw_ops_t ops0 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw0 };
    sja1000_hw_ops_t ops1 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw1 };
    sja1000_dev_t d0, d1;
    assert(sja1000_init(&d0, &ops0, CAN_BITRATE_500K) == 0);
    assert(sja1000_init(&d1, &ops1, CAN_BITRATE_500K) == 0);

    /* Program SFF Single Filter on d1: accept 0x120..0x12F (mask=0x7F0) */
    struct can_filter_cfg fcfg;
    memset(&fcfg, 0, sizeof fcfg);
    fcfg.enabled = 1;
    fcfg.single_mode = 1;
    fcfg.extended = 0;
    fcfg.code = 0x120;
    fcfg.mask = 0x7F0;
    assert(sja1000_set_filter(&d1, &fcfg) == 0);

    rx_sink_t sink1;
    memset(&sink1, 0, sizeof sink1);
    can_ring_init(&sink1.ring);

    const uint32_t test_ids[4] = { 0x123, 0x456, 0x12F, 0x700 };
    for (int i = 0; i < 4; i++) {
        struct can_frame_qnx tx = { .id = test_ids[i], .dlc = 2, .data = {0xAA, (uint8_t)i} };
        assert(sja1000_tx_frame(&d0, &tx) == 0);
        sja1000_handle_irq(&d0, NULL, NULL, NULL);
        sja1000_handle_irq(&d1, on_rx_push, &sink1, NULL);
    }

    assert(hw1.hw_filter_accepted == 2);
    assert(hw1.hw_filter_rejected == 2);
    assert(can_ring_count(&sink1.ring) == 2);
    struct can_frame_qnx rx;
    assert(can_ring_pop(&sink1.ring, &rx) && rx.id == 0x123);
    assert(can_ring_pop(&sink1.ring, &rx) && rx.id == 0x12F);

    /* Program EFF Single Filter on d1: accept 0x18DAF100..0x18DAF1FF (mask=0x1FFFFF00) */
    memset(&fcfg, 0, sizeof fcfg);
    fcfg.enabled = 1;
    fcfg.single_mode = 1;
    fcfg.extended = 1;
    fcfg.code = 0x18DAF100u;
    fcfg.mask = 0x1FFFFF00u;
    assert(sja1000_set_filter(&d1, &fcfg) == 0);

    struct can_frame_qnx e_pass = { .id = 0x18DAF142u, .dlc = 1, .flags = CAN_FLAG_EFF, .data = {0x99} };
    struct can_frame_qnx e_drop = { .id = 0x18DAF242u, .dlc = 1, .flags = CAN_FLAG_EFF, .data = {0x88} };
    assert(sja1000_tx_frame(&d0, &e_pass) == 0);
    assert(sja1000_tx_frame(&d0, &e_drop) == 0);
    sja1000_handle_irq(&d0, NULL, NULL, NULL);
    sja1000_handle_irq(&d1, on_rx_push, &sink1, NULL);
    assert(can_ring_count(&sink1.ring) == 1);
    assert(can_ring_pop(&sink1.ring, &rx) && rx.id == 0x18DAF142u);
}

static void test_kvaser_s5920_irq_gating(void)
{
    emu_can_bus_t bus;
    emu_bus_init(&bus);

    emu_kvaser_card_t kcard;
    emu_kvaser_init(&kcard, &bus);

    sja1000_emu_t peer;
    emu_sja_init(&peer, &bus, true);

    sja1000_hw_ops_t k_ops = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &kcard.chip };
    sja1000_hw_ops_t p_ops = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &peer };
    sja1000_dev_t dk, dp;
    assert(sja1000_init(&dk, &k_ops, CAN_BITRATE_500K) == 0);
    assert(sja1000_init(&dp, &p_ops, CAN_BITRATE_500K) == 0);

    /* Before S5920 INTCSR enables ADDON_INT_EN, PCI IRQ stays de-asserted even when SJA asserts IRQ */
    struct can_frame_qnx tx = { .id = 0x201, .dlc = 1, .data = {0x42} };
    assert(sja1000_tx_frame(&dp, &tx) == 0);
    assert(kcard.sja_irq_level == true);
    assert(kcard.pci_irq_level == false);

    /* Enabling S5920 INTCSR immediately propagates asserted IRQ onto PCI INTx */
    emu_kvaser_s5920_wr32(&kcard, S5920_REG_INTCSR, S5920_INTCSR_ADDON_INT_EN);
    assert((emu_kvaser_s5920_rd32(&kcard, S5920_REG_INTCSR) & S5920_INTCSR_INT_ASSERTED) != 0);
    assert(kcard.pci_irq_level == true);
    assert(kcard.pci_irq_raises == 1);

    /* Draining SJA1000 clears PCI IRQ */
    rx_sink_t sink;
    memset(&sink, 0, sizeof sink);
    can_ring_init(&sink.ring);
    sja1000_irq_result_t res;
    sja1000_handle_irq(&dk, on_rx_push, &sink, &res);
    assert(res.rx_drained == 1);
    assert(kcard.pci_irq_level == false);
}

static void test_listen_only_and_bus_off_recovery(void)
{
    emu_can_bus_t bus;
    emu_bus_init(&bus);
    sja1000_emu_t hw0, hw1;
    emu_sja_init(&hw0, &bus, false); /* Full silicon mode to test HW Bus-Off + error counters */
    emu_sja_init(&hw1, &bus, false);

    sja1000_hw_ops_t ops0 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw0 };
    sja1000_hw_ops_t ops1 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw1 };
    sja1000_dev_t d0, d1;
    assert(sja1000_init(&d0, &ops0, CAN_BITRATE_500K) == 0);
    assert(sja1000_init(&d1, &ops1, CAN_BITRATE_500K) == 0);

    /* Listen-Only mode refuses TX with -EPERM, still receives RX */
    assert(sja1000_set_mode(&d0, CAN_MODE_LISTEN_ONLY) == 0);
    struct can_frame_qnx tx = { .id = 0x100, .dlc = 2, .data = {0x01, 0x02} };
    assert(sja1000_tx_frame(&d0, &tx) == -EPERM);
    assert(sja1000_tx_frame(&d1, &tx) == 0);
    rx_sink_t sink0;
    memset(&sink0, 0, sizeof sink0);
    can_ring_init(&sink0.ring);
    sja1000_irq_result_t res;
    sja1000_handle_irq(&d0, on_rx_push, &sink0, &res);
    assert(res.rx_drained == 1);

    /* Return to Normal mode */
    assert(sja1000_set_mode(&d0, CAN_MODE_NORMAL) == 0);
    assert(sja1000_set_mode(&d0, 99u) == -EINVAL);

    /* Hardware-triggered Bus-Off detection */
    emu_sja_trigger_hw_busoff(&hw0);
    sja1000_handle_irq(&d0, NULL, NULL, &res);
    assert(res.bus_off == true);
    assert(d0.state == CAN_STATE_BUS_OFF);
    assert(sja1000_tx_frame(&d0, &tx) == -ENETDOWN);

    /* Deterministic Bus-Off recovery */
    assert(sja1000_recover_bus_off(&d0) == 0);
    assert(d0.state == CAN_STATE_ERROR_ACTIVE);
    assert(hw0.txerr == 0 && (hw0.status & SJA_SR_BS) == 0);
    assert(sja1000_tx_frame(&d0, &tx) == 0);

    /* Software-injected Bus-Off + recovery */
    sja1000_inject_bus_off(&d0);
    assert(d0.state == CAN_STATE_BUS_OFF);
    assert(sja1000_tx_frame(&d0, &tx) == -ENETDOWN);
    assert(sja1000_recover_bus_off(&d0) == 0);
    assert(d0.state == CAN_STATE_ERROR_ACTIVE);
    assert(sja1000_tx_frame(&d0, &tx) == 0);
}

static void test_ring_overflow_and_latency_percentiles(void)
{
    can_ring_t r;
    can_ring_init(&r);
    for (uint32_t i = 0; i < CAN_RX_RING_CAP + 10u; i++) {
        struct can_frame_qnx f = { .id = i & 0x7FFu, .dlc = 1, .seq = i };
        bool ok = can_ring_push(&r, &f);
        assert(ok == (i < CAN_RX_RING_CAP));
    }
    assert(r.count == CAN_RX_RING_CAP);
    assert(r.drops == 10u);

    /* Oldest 10 dropped -> first popped seq must be 10 */
    struct can_frame_qnx out;
    assert(can_ring_pop(&r, &out) && out.seq == 10u);

    /* Latency percentiles & histogram */
    can_lat_tracker_t lt;
    can_lat_init(&lt);
    for (uint64_t i = 1; i <= 100; i++) {
        can_lat_record_us(&lt, i * 10u); /* 10, 20, ..., 1000 us */
    }
    struct can_latency_stats st;
    can_lat_snapshot(&lt, &st);
    assert(st.samples == 100);
    assert(st.min_us == 10);
    assert(st.max_us == 1000);
    assert(st.last_us == 1000);
    assert(st.p50_us >= 490 && st.p50_us <= 510);
    assert(st.p95_us >= 940 && st.p95_us <= 960);
    assert(st.p99_us >= 980 && st.p99_us <= 1000);
    uint64_t bsum = 0;
    for (uint32_t i = 0; i < CAN_LAT_BUCKETS; i++) bsum += st.buckets[i];
    assert(bsum == 100);
}

static void test_register_dump_does_not_clear_ir(void)
{
    emu_can_bus_t bus;
    emu_bus_init(&bus);
    sja1000_emu_t hw0, hw1;
    emu_sja_init(&hw0, &bus, false);
    emu_sja_init(&hw1, &bus, false);

    sja1000_hw_ops_t ops0 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw0 };
    sja1000_hw_ops_t ops1 = { .read_reg = emu_sja_read, .write_reg = emu_sja_write, .ctx = &hw1 };
    sja1000_dev_t d0, d1;
    assert(sja1000_init(&d0, &ops0, CAN_BITRATE_500K) == 0);
    assert(sja1000_init(&d1, &ops1, CAN_BITRATE_500K) == 0);

    struct can_frame_qnx tx = { .id = 0x55, .dlc = 1, .data = {0x77} };
    assert(sja1000_tx_frame(&d0, &tx) == 0);
    assert((hw0.ir & SJA_IR_TI) != 0);

    struct can_reg_dump dump;
    sja1000_dump_regs(&d0, &dump);
    /* SJA_IR must NOT have been cleared by diagnostic dump */
    assert((hw0.ir & SJA_IR_TI) != 0);
    assert(dump.btr0 == 0x00u && dump.btr1 == 0x1Cu);
    assert(dump.cdr == (SJA_CDR_PELICAN | SJA_CDR_CLK_OFF));
}

int main(void)
{
    printf("IronBus (dev-can-pci) host unit & SJA1000 hardware-emulator test suite\n");
    RUN_TEST(test_bitrate_table_and_validation);
    RUN_TEST(test_boundary_frame_rejection);
    RUN_TEST(test_dual_mioe3680_sff_eff_rtr_roundtrip);
    RUN_TEST(test_hardware_acceptance_filter_sff_and_eff);
    RUN_TEST(test_kvaser_s5920_irq_gating);
    RUN_TEST(test_listen_only_and_bus_off_recovery);
    RUN_TEST(test_ring_overflow_and_latency_percentiles);
    RUN_TEST(test_register_dump_does_not_clear_ir);
    printf("ALL %d TESTS PASSED\n", g_passed);
    return 0;
}

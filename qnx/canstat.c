/*
 * canstat: Inspect PCI metadata, controller stats, ISR wake latency, filter, and SJA1000 registers
 * via QNX devctl() calls on /dev/can*.
 * Usage: canstat [/dev/can0] [-r]
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "can_abi.h"

static const char *mode_str(uint32_t m)
{
    switch (m) {
    case CAN_MODE_NORMAL:      return "normal";
    case CAN_MODE_LISTEN_ONLY: return "listen-only";
    case CAN_MODE_SELF_TEST:   return "self-test";
    default:                   return "reset";
    }
}

static const char *state_str(uint32_t s)
{
    switch (s) {
    case CAN_STATE_ERROR_ACTIVE:  return "ERROR_ACTIVE";
    case CAN_STATE_ERROR_WARNING: return "ERROR_WARNING";
    case CAN_STATE_ERROR_PASSIVE: return "ERROR_PASSIVE";
    case CAN_STATE_BUS_OFF:       return "BUS_OFF";
    default:                      return "UNKNOWN";
    }
}

int main(int argc, char **argv)
{
    const char *dev = "/dev/can0";
    int show_regs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-r") == 0) show_regs = 1;
        else if (argv[i][0] == '/') dev = argv[i];
    }

    int fd = open(dev, O_RDONLY);
    if (fd < 0) {
        perror(dev);
        return 1;
    }

    struct can_pci_info pci;
    struct can_stats st;
    struct can_filter_cfg flt;
    memset(&pci, 0, sizeof pci);
    memset(&st, 0, sizeof st);
    memset(&flt, 0, sizeof flt);

    int err = devctl(fd, DCMD_CAN_GET_PCI_INFO, &pci, sizeof pci, NULL);
    if (err != EOK) { fprintf(stderr, "DCMD_CAN_GET_PCI_INFO: %s\n", strerror(err)); close(fd); return 1; }
    err = devctl(fd, DCMD_CAN_GET_STATS, &st, sizeof st, NULL);
    if (err != EOK) { fprintf(stderr, "DCMD_CAN_GET_STATS: %s\n", strerror(err)); close(fd); return 1; }
    err = devctl(fd, DCMD_CAN_GET_FILTER, &flt, sizeof flt, NULL);
    if (err != EOK) { fprintf(stderr, "DCMD_CAN_GET_FILTER: %s\n", strerror(err)); close(fd); return 1; }

    printf("Device:  %s (%s ch%u)\n", pci.dev_path, pci.card_name, pci.channel);
    printf("PCI:     VID=0x%04X DID=0x%04X BDF=%02u:%02u.%u BAR%u(%s)=0x%llX[%lluB] stride=%u IRQ=%u\n",
           pci.vendor_id, pci.device_id, pci.bus, pci.dev, pci.func,
           pci.bar_index, pci.bar_is_io ? "IO" : "MEM",
           (unsigned long long)pci.bar_addr, (unsigned long long)pci.bar_size,
           pci.reg_stride, pci.irq);
    printf("State:   %s  Mode: %s  Bitrate: %u bps  SR=0x%02X TXERR=%u RXERR=%u\n",
           state_str(st.state), mode_str(st.mode), st.bitrate, st.hw_sr, st.hw_txerr, st.hw_rxerr);
    printf("Traffic: TX=%llu RX=%llu IRQs=%llu (RX=%llu TX=%llu) Overruns=%llu RingDrops=%llu\n",
           (unsigned long long)st.tx_frames, (unsigned long long)st.rx_frames,
           (unsigned long long)st.irq_count, (unsigned long long)st.rx_irqs,
           (unsigned long long)st.tx_irqs, (unsigned long long)st.rx_overruns,
           (unsigned long long)st.rx_ring_drops);
    printf("Guards:  InvalidRejected=%llu ListenOnlyRejected=%llu BusOffRejected=%llu BusOffEvents=%llu Recoveries=%llu\n",
           (unsigned long long)st.invalid_rejected, (unsigned long long)st.listen_only_rejected,
           (unsigned long long)st.bus_off_rejected, (unsigned long long)st.bus_off_events,
           (unsigned long long)st.bus_off_recoveries);
    printf("Filter:  %s (%s %s) code=0x%X mask=0x%X ACR=%02X%02X%02X%02X AMR=%02X%02X%02X%02X\n",
           flt.enabled ? "ACTIVE" : "OPEN",
           flt.single_mode ? "single" : "dual",
           flt.extended ? "EFF" : "SFF",
           flt.code, flt.mask,
           flt.acr[0], flt.acr[1], flt.acr[2], flt.acr[3],
           flt.amr[0], flt.amr[1], flt.amr[2], flt.amr[3]);
    printf("IRQ Lat: n=%llu min=%llu p50=%llu p95=%llu p99=%llu max=%llu us\n",
           (unsigned long long)st.isr_latency.samples,
           (unsigned long long)st.isr_latency.min_us,
           (unsigned long long)st.isr_latency.p50_us,
           (unsigned long long)st.isr_latency.p95_us,
           (unsigned long long)st.isr_latency.p99_us,
           (unsigned long long)st.isr_latency.max_us);

    if (show_regs) {
        struct can_reg_dump dump;
        memset(&dump, 0, sizeof dump);
        if (devctl(fd, DCMD_CAN_GET_REGS, &dump, sizeof dump, NULL) == EOK) {
            printf("SJA1000 Regs (0x00..0x1F):");
            for (int r = 0; r < 32; r++) {
                if ((r % 16) == 0) printf("\n  %02X:", r);
                printf(" %02X", dump.regs[r]);
            }
            printf("\n  Shadow: BTR0=%02X BTR1=%02X OCR=%02X CDR=%02X\n",
                   dump.btr0, dump.btr1, dump.ocr, dump.cdr);
        }
    }

    close(fd);
    return 0;
}

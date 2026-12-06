/*
 * can_gateway: Lightweight QNX 8.0 HTTP/1.0 JSON bridge for IronBus (dev-can-pci).
 *
 * Talks STRICTLY through /dev/can0 and /dev/can1 using standard POSIX open()/read()/write()/poll()
 * and QNX devctl() -- never accesses PCI registers or driver internals directly.
 */
#include <arpa/inet.h>
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "can_abi.h"

#define GW_MAX_CHANNELS 4
#define GW_FRAME_RING   256

typedef struct gw_frame_ev {
    uint64_t gw_seq;
    int      ch;
    bool     is_tx;
    struct can_frame_qnx frame;
} gw_frame_ev_t;

static int            g_ch_fds[GW_MAX_CHANNELS];
static int            g_ch_count = 0;
static uint64_t       g_boot_ns = 0;

static pthread_mutex_t g_ring_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ring_cv = PTHREAD_COND_INITIALIZER;
static gw_frame_ev_t   g_ring[GW_FRAME_RING];
static uint64_t        g_ring_seq = 0;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void ring_push(int ch, bool is_tx, const struct can_frame_qnx *fr)
{
    pthread_mutex_lock(&g_ring_mu);
    uint64_t seq = ++g_ring_seq;
    gw_frame_ev_t *e = &g_ring[(seq - 1ULL) % GW_FRAME_RING];
    e->gw_seq = seq;
    e->ch = ch;
    e->is_tx = is_tx;
    e->frame = *fr;
    pthread_cond_broadcast(&g_ring_cv);
    pthread_mutex_unlock(&g_ring_mu);
}

static void *rx_pump_thread(void *arg)
{
    (void)arg;
    struct pollfd pfds[GW_MAX_CHANNELS];
    for (;;) {
        for (int i = 0; i < g_ch_count; i++) {
            pfds[i].fd = g_ch_fds[i];
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int prc = poll(pfds, (nfds_t)g_ch_count, 500);
        if (prc <= 0) continue;

        for (int i = 0; i < g_ch_count; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct can_frame_qnx batch[16];
            for (;;) {
                ssize_t n = read(g_ch_fds[i], batch, sizeof batch);
                if (n <= 0) break;
                size_t cnt = (size_t)n / sizeof(struct can_frame_qnx);
                for (size_t k = 0; k < cnt; k++) {
                    ring_push(i, false, &batch[k]);
                }
                if (cnt < 16u) break;
            }
        }
    }
    return NULL;
}

/* Wait until at least `want` RX frames arrive on channel `rx_ch` with gw_seq > after_seq */
static int wait_rx_frames(int rx_ch, uint64_t after_seq, int want, int timeout_ms,
                          gw_frame_ev_t *out, int out_cap)
{
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += timeout_ms / 1000;
    dl.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec++;
        dl.tv_nsec -= 1000000000L;
    }

    int found = 0;
    pthread_mutex_lock(&g_ring_mu);
    for (;;) {
        found = 0;
        uint64_t end = g_ring_seq;
        uint64_t start = (end > GW_FRAME_RING) ? (end - GW_FRAME_RING + 1ULL) : 1ULL;
        if (start <= after_seq) start = after_seq + 1ULL;

        for (uint64_t s = start; s <= end; s++) {
            const gw_frame_ev_t *e = &g_ring[(s - 1ULL) % GW_FRAME_RING];
            if (e->gw_seq == s && !e->is_tx && e->ch == rx_ch) {
                if (out && found < out_cap) out[found] = *e;
                found++;
            }
        }
        if (found >= want) break;
        if (pthread_cond_timedwait(&g_ring_cv, &g_ring_mu, &dl) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_ring_mu);
    return found;
}

static const char *mode_name(uint32_t m)
{
    switch (m) {
    case CAN_MODE_NORMAL:      return "normal";
    case CAN_MODE_LISTEN_ONLY: return "listen_only";
    case CAN_MODE_SELF_TEST:   return "self_test";
    default:                   return "reset";
    }
}

static const char *state_name(uint32_t s)
{
    switch (s) {
    case CAN_STATE_ERROR_ACTIVE:  return "error_active";
    case CAN_STATE_ERROR_WARNING: return "error_warning";
    case CAN_STATE_ERROR_PASSIVE: return "error_passive";
    case CAN_STATE_BUS_OFF:       return "bus_off";
    default:                      return "unknown";
    }
}

static const char *qparam(const char *q, const char *key, char *out, size_t n)
{
    if (!q) return NULL;
    size_t kl = strlen(key);
    for (const char *p = q; p && *p; ) {
        const char *amp = strchr(p, '&');
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t len = amp ? (size_t)(amp - v) : strlen(v);
            if (len >= n) return NULL;
            memcpy(out, v, len);
            out[len] = '\0';
            return out;
        }
        p = amp ? amp + 1 : NULL;
    }
    return NULL;
}

static int parse_ch(const char *q, int def_ch)
{
    char buf[16];
    if (!qparam(q, "ch", buf, sizeof buf)) return def_ch;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (!end || *end != '\0' || v < 0 || v >= g_ch_count) return -1;
    return (int)v;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void sleep_us(unsigned int us)
{
    struct timespec ts;
    ts.tv_sec = (time_t)(us / 1000000u);
    ts.tv_nsec = (long)((us % 1000000u) * 1000u);
    (void)nanosleep(&ts, NULL);
}

static void reply_http(int fd, int code, const char *body)
{
    const char *status = (code == 200) ? "OK" :
                         (code == 204) ? "No Content" :
                         (code == 404) ? "Not Found" : "Bad Request";
    char hdr[320];
    size_t blen = body ? strlen(body) : 0u;
    int hn = snprintf(hdr, sizeof hdr,
                      "HTTP/1.0 %d %s\r\n"
                      "Content-Type: application/json\r\n"
                      "Access-Control-Allow-Origin: *\r\n"
                      "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                      "Access-Control-Allow-Headers: Content-Type\r\n"
                      "Cache-Control: no-store\r\n"
                      "Content-Length: %zu\r\n\r\n",
                      code, status, blen);
    if (hn > 0) {
        if (write(fd, hdr, (size_t)hn) < 0) return;
    }
    if (blen > 0) {
        if (write(fd, body, blen) < 0) return;
    }
}

static void reply_err(int fd, int http_code, int errnum, const char *detail)
{
    char buf[512];
    snprintf(buf, sizeof buf,
             "{\"ok\":false,\"errno\":%d,\"error\":\"%.128s\",\"detail\":\"%.160s\"}",
             errnum, strerror(errnum), detail ? detail : "");
    reply_http(fd, http_code, buf);
}

static size_t append_latency_json(char *b, size_t cap, size_t off, const struct can_latency_stats *l)
{
    off += (size_t)snprintf(b + off, cap - off,
        "{\"samples\":%llu,\"min_us\":%llu,\"p50_us\":%llu,\"p95_us\":%llu,"
        "\"p99_us\":%llu,\"max_us\":%llu,\"last_us\":%llu,\"buckets\":[%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu]}",
        (unsigned long long)l->samples, (unsigned long long)l->min_us,
        (unsigned long long)l->p50_us,  (unsigned long long)l->p95_us,
        (unsigned long long)l->p99_us,  (unsigned long long)l->max_us,
        (unsigned long long)l->last_us,
        (unsigned long long)l->buckets[0], (unsigned long long)l->buckets[1],
        (unsigned long long)l->buckets[2], (unsigned long long)l->buckets[3],
        (unsigned long long)l->buckets[4], (unsigned long long)l->buckets[5],
        (unsigned long long)l->buckets[6], (unsigned long long)l->buckets[7]);
    return off < cap ? off : cap - 1;
}

static size_t append_channel_json(char *b, size_t cap, size_t off, int idx)
{
    int fd = g_ch_fds[idx];
    struct can_pci_info pci;
    struct can_stats st;
    struct can_filter_cfg flt;
    struct can_bitrate_cfg br;
    memset(&pci, 0, sizeof pci);
    memset(&st, 0, sizeof st);
    memset(&flt, 0, sizeof flt);
    memset(&br, 0, sizeof br);

    (void)devctl(fd, DCMD_CAN_GET_PCI_INFO, &pci, sizeof pci, NULL);
    (void)devctl(fd, DCMD_CAN_GET_STATS, &st, sizeof st, NULL);
    (void)devctl(fd, DCMD_CAN_GET_FILTER, &flt, sizeof flt, NULL);
    (void)devctl(fd, DCMD_CAN_GET_BITRATE, &br, sizeof br, NULL);

    off += (size_t)snprintf(b + off, cap - off,
        "{\"index\":%d,\"path\":\"%s\",\"card\":\"%s\","
        "\"pci\":{\"vid\":\"0x%04X\",\"did\":\"0x%04X\",\"bdf\":\"%02u:%02u.%u\","
        "\"bus\":%u,\"dev\":%u,\"func\":%u,\"channel\":%u,\"bar_index\":%u,"
        "\"bar_type\":\"%s\",\"bar_addr\":\"0x%llX\",\"bar_size\":%llu,"
        "\"reg_stride\":%u,\"irq\":%u,\"has_s5920\":%s,\"s5920_intcsr\":\"0x%08X\"},"
        "\"config\":{\"bitrate\":%u,\"btr0\":\"0x%02X\",\"btr1\":\"0x%02X\",\"mode\":\"%s\","
        "\"filter\":{\"enabled\":%s,\"extended\":%s,\"single_mode\":%s,\"rtr_match\":%u,"
        "\"code\":\"0x%X\",\"mask\":\"0x%X\","
        "\"acr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"],"
        "\"amr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"]}},"
        "\"stats\":{\"state\":\"%s\",\"tx_frames\":%llu,\"rx_frames\":%llu,"
        "\"tx_errors\":%llu,\"rx_errors\":%llu,\"rx_overruns\":%llu,\"rx_ring_drops\":%llu,"
        "\"invalid_rejected\":%llu,\"listen_only_rejected\":%llu,\"bus_off_rejected\":%llu,"
        "\"irq_count\":%llu,\"rx_irqs\":%llu,\"tx_irqs\":%llu,"
        "\"bus_off_events\":%llu,\"bus_off_recoveries\":%llu,\"rx_queue_depth\":%u,"
        "\"hw_sr\":\"0x%02X\",\"hw_txerr\":%u,\"hw_rxerr\":%u,\"hw_ecc\":\"0x%02X\",\"isr_latency\":",
        idx, pci.dev_path, pci.card_name,
        pci.vendor_id, pci.device_id, pci.bus, pci.dev, pci.func,
        pci.bus, pci.dev, pci.func, pci.channel, pci.bar_index,
        pci.bar_is_io ? "IO" : "MEM", (unsigned long long)pci.bar_addr,
        (unsigned long long)pci.bar_size, pci.reg_stride, pci.irq,
        pci.has_s5920 ? "true" : "false", pci.s5920_intcsr,
        br.bitrate, br.btr0, br.btr1, mode_name(st.mode),
        flt.enabled ? "true" : "false", flt.extended ? "true" : "false",
        flt.single_mode ? "true" : "false", flt.rtr_match,
        flt.code, flt.mask,
        flt.acr[0], flt.acr[1], flt.acr[2], flt.acr[3],
        flt.amr[0], flt.amr[1], flt.amr[2], flt.amr[3],
        state_name(st.state),
        (unsigned long long)st.tx_frames, (unsigned long long)st.rx_frames,
        (unsigned long long)st.tx_errors, (unsigned long long)st.rx_errors,
        (unsigned long long)st.rx_overruns, (unsigned long long)st.rx_ring_drops,
        (unsigned long long)st.invalid_rejected, (unsigned long long)st.listen_only_rejected,
        (unsigned long long)st.bus_off_rejected, (unsigned long long)st.irq_count,
        (unsigned long long)st.rx_irqs, (unsigned long long)st.tx_irqs,
        (unsigned long long)st.bus_off_events, (unsigned long long)st.bus_off_recoveries,
        st.rx_queue_depth, st.hw_sr, st.hw_txerr, st.hw_rxerr, st.hw_ecc);
    if (off >= cap) return cap - 1;
    off = append_latency_json(b, cap, off, &st.isr_latency);
    off += (size_t)snprintf(b + off, cap - off, "}}");
    return off < cap ? off : cap - 1;
}

static void handle_status(int fd)
{
    static char b[32768];
    struct utsname u;
    memset(&u, 0, sizeof u);
    uname(&u);
    uint64_t up_ms = (now_ns() - g_boot_ns) / 1000000ULL;

    size_t off = (size_t)snprintf(b, sizeof b,
        "{\"ok\":true,\"uptime_ms\":%llu,"
        "\"os\":{\"sysname\":\"%s\",\"release\":\"%s\",\"version\":\"%s\",\"machine\":\"%s\",\"cpus\":%ld},"
        "\"channel_count\":%d,\"channels\":[",
        (unsigned long long)up_ms, u.sysname, u.release, u.version, u.machine,
        sysconf(_SC_NPROCESSORS_ONLN), g_ch_count);

    for (int i = 0; i < g_ch_count && off < sizeof b - 512; i++) {
        if (i > 0) b[off++] = ',';
        off = append_channel_json(b, sizeof b, off, i);
    }
    off += (size_t)snprintf(b + off, sizeof b - off, "]}");
    reply_http(fd, 200, b);
}

static void handle_frames(int fd, const char *q)
{
    static char b[32768];
    char tmp[32];
    uint64_t since = 0;
    int limit = 64;
    if (qparam(q, "since", tmp, sizeof tmp)) since = strtoull(tmp, NULL, 10);
    if (qparam(q, "limit", tmp, sizeof tmp)) {
        limit = atoi(tmp);
        if (limit < 1) limit = 1;
        if (limit > GW_FRAME_RING) limit = GW_FRAME_RING;
    }

    pthread_mutex_lock(&g_ring_mu);
    uint64_t end = g_ring_seq;
    uint64_t start = (end > GW_FRAME_RING) ? (end - GW_FRAME_RING + 1ULL) : 1ULL;
    if (since + 1ULL > start) start = since + 1ULL;
    if (end >= start && (end - start + 1ULL) > (uint64_t)limit) {
        start = end - (uint64_t)limit + 1ULL;
    }

    size_t off = (size_t)snprintf(b, sizeof b,
        "{\"ok\":true,\"latest_seq\":%llu,\"frames\":[", (unsigned long long)end);
    int emitted = 0;
    for (uint64_t s = start; s <= end && off < sizeof b - 256; s++) {
        const gw_frame_ev_t *e = &g_ring[(s - 1ULL) % GW_FRAME_RING];
        if (e->gw_seq != s) continue;
        char hex[20];
        size_t h = 0;
        for (uint8_t k = 0; k < e->frame.dlc && k < 8; k++) {
            h += (size_t)snprintf(hex + h, sizeof hex - h, "%02X", e->frame.data[k]);
        }
        hex[h] = '\0';
        off += (size_t)snprintf(b + off, sizeof b - off,
            "%s{\"gw_seq\":%llu,\"ch\":%d,\"dir\":\"%s\",\"id\":\"0x%X\",\"id_num\":%u,"
            "\"eff\":%s,\"rtr\":%s,\"dlc\":%u,\"data\":\"%s\",\"drv_seq\":%u,\"timestamp_ns\":%llu}",
            emitted++ ? "," : "",
            (unsigned long long)e->gw_seq, e->ch, e->is_tx ? "tx" : "rx",
            e->frame.id, e->frame.id,
            (e->frame.flags & CAN_FLAG_EFF) ? "true" : "false",
            (e->frame.flags & CAN_FLAG_RTR) ? "true" : "false",
            e->frame.dlc, hex, e->frame.seq, (unsigned long long)e->frame.timestamp_ns);
    }
    pthread_mutex_unlock(&g_ring_mu);

    off += (size_t)snprintf(b + off, sizeof b - off, "]}");
    reply_http(fd, 200, b);
}

static void handle_regs(int fd, const char *q)
{
    int ch = parse_ch(q, 0);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }

    struct can_reg_dump d;
    memset(&d, 0, sizeof d);
    int err = devctl(g_ch_fds[ch], DCMD_CAN_GET_REGS, &d, sizeof d, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "DCMD_CAN_GET_REGS failed"); return; }

    char b[2048];
    size_t off = (size_t)snprintf(b, sizeof b,
        "{\"ok\":true,\"ch\":%d,\"regs\":[", ch);
    for (int i = 0; i < 32; i++) {
        off += (size_t)snprintf(b + off, sizeof b - off, "%s%u", i ? "," : "", d.regs[i]);
    }
    off += (size_t)snprintf(b + off, sizeof b - off,
        "],\"named\":{\"MOD\":\"0x%02X\",\"SR\":\"0x%02X\",\"IER\":\"0x%02X\","
        "\"BTR0\":\"0x%02X\",\"BTR1\":\"0x%02X\",\"OCR\":\"0x%02X\",\"CDR\":\"0x%02X\","
        "\"RXERR\":%u,\"TXERR\":%u,\"ECC\":\"0x%02X\"},"
        "\"acr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"],"
        "\"amr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"]}",
        d.regs[0], d.regs[2], d.regs[4], d.btr0, d.btr1, d.ocr, d.cdr,
        d.regs[14], d.regs[15], d.regs[12],
        d.acr[0], d.acr[1], d.acr[2], d.acr[3],
        d.amr[0], d.amr[1], d.amr[2], d.amr[3]);
    reply_http(fd, 200, b);
}

static void handle_tx(int fd, const char *q)
{
    int ch = parse_ch(q, 0);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }

    char id_s[32], data_s[64], tmp[16];
    if (!qparam(q, "id", id_s, sizeof id_s)) { reply_err(fd, 400, EINVAL, "missing id"); return; }

    struct can_frame_qnx fr;
    memset(&fr, 0, sizeof fr);
    fr.id = (uint32_t)strtoul(id_s, NULL, 16);
    if (qparam(q, "eff", tmp, sizeof tmp) && atoi(tmp) != 0) fr.flags |= CAN_FLAG_EFF;
    if (qparam(q, "rtr", tmp, sizeof tmp) && atoi(tmp) != 0) fr.flags |= CAN_FLAG_RTR;

    if (qparam(q, "dlc", tmp, sizeof tmp)) {
        fr.dlc = (uint8_t)strtoul(tmp, NULL, 10);
    }
    if (qparam(q, "data", data_s, sizeof data_s) && data_s[0] != '\0') {
        size_t len = strlen(data_s);
        if ((len % 2) != 0) { reply_err(fd, 400, EINVAL, "odd hex data length"); return; }
        size_t nb = len / 2;
        if (!qparam(q, "dlc", tmp, sizeof tmp)) fr.dlc = (uint8_t)nb;
        for (size_t i = 0; i < nb && i < 8; i++) {
            int hi = hex_nibble(data_s[i * 2]);
            int lo = hex_nibble(data_s[i * 2 + 1]);
            if (hi < 0 || lo < 0) { reply_err(fd, 400, EINVAL, "invalid hex data"); return; }
            fr.data[i] = (uint8_t)((hi << 4) | lo);
        }
    }

    fr.timestamp_ns = now_ns();
    ssize_t w = write(g_ch_fds[ch], &fr, sizeof fr);
    if (w != (ssize_t)sizeof fr) {
        reply_err(fd, 400, errno, "driver write() rejected frame");
        return;
    }
    ring_push(ch, true, &fr);

    char b[256];
    snprintf(b, sizeof b, "{\"ok\":true,\"ch\":%d,\"id\":\"0x%X\",\"dlc\":%u,\"eff\":%s,\"rtr\":%s}",
             ch, fr.id, fr.dlc, (fr.flags & CAN_FLAG_EFF) ? "true" : "false",
             (fr.flags & CAN_FLAG_RTR) ? "true" : "false");
    reply_http(fd, 200, b);
}

static void handle_config_bitrate(int fd, const char *q)
{
    int ch = parse_ch(q, 0);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }
    char tmp[32];
    if (!qparam(q, "bitrate", tmp, sizeof tmp)) { reply_err(fd, 400, EINVAL, "missing bitrate"); return; }

    struct can_bitrate_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.bitrate = (uint32_t)strtoul(tmp, NULL, 10);
    int err = devctl(g_ch_fds[ch], DCMD_CAN_SET_BITRATE, &cfg, sizeof cfg, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "DCMD_CAN_SET_BITRATE rejected"); return; }
    (void)devctl(g_ch_fds[ch], DCMD_CAN_GET_BITRATE, &cfg, sizeof cfg, NULL);

    char b[160];
    snprintf(b, sizeof b, "{\"ok\":true,\"ch\":%d,\"bitrate\":%u,\"btr0\":\"0x%02X\",\"btr1\":\"0x%02X\"}",
             ch, cfg.bitrate, cfg.btr0, cfg.btr1);
    reply_http(fd, 200, b);
}

static void handle_config_filter(int fd, const char *q)
{
    int ch = parse_ch(q, 1);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }

    struct can_filter_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.single_mode = 1;
    char tmp[32];
    if (qparam(q, "enabled", tmp, sizeof tmp)) cfg.enabled = (uint8_t)atoi(tmp);
    if (qparam(q, "eff", tmp, sizeof tmp))     cfg.extended = (uint8_t)atoi(tmp);
    if (qparam(q, "single", tmp, sizeof tmp))  cfg.single_mode = (uint8_t)atoi(tmp);
    if (qparam(q, "rtr", tmp, sizeof tmp))     cfg.rtr_match = (uint8_t)atoi(tmp);
    if (qparam(q, "code", tmp, sizeof tmp))    cfg.code = (uint32_t)strtoul(tmp, NULL, 16);
    if (qparam(q, "mask", tmp, sizeof tmp))    cfg.mask = (uint32_t)strtoul(tmp, NULL, 16);

    int err = devctl(g_ch_fds[ch], DCMD_CAN_SET_FILTER, &cfg, sizeof cfg, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "DCMD_CAN_SET_FILTER rejected"); return; }
    (void)devctl(g_ch_fds[ch], DCMD_CAN_GET_FILTER, &cfg, sizeof cfg, NULL);

    char b[512];
    snprintf(b, sizeof b,
             "{\"ok\":true,\"ch\":%d,\"enabled\":%s,\"code\":\"0x%X\",\"mask\":\"0x%X\","
             "\"acr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"],"
             "\"amr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"]}",
             ch, cfg.enabled ? "true" : "false", cfg.code, cfg.mask,
             cfg.acr[0], cfg.acr[1], cfg.acr[2], cfg.acr[3],
             cfg.amr[0], cfg.amr[1], cfg.amr[2], cfg.amr[3]);
    reply_http(fd, 200, b);
}

static void handle_config_mode(int fd, const char *q)
{
    int ch = parse_ch(q, 0);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }
    char tmp[32];
    if (!qparam(q, "mode", tmp, sizeof tmp)) { reply_err(fd, 400, EINVAL, "missing mode"); return; }

    uint32_t mode = 99u;
    if (strcmp(tmp, "normal") == 0) mode = CAN_MODE_NORMAL;
    else if (strcmp(tmp, "listen_only") == 0) mode = CAN_MODE_LISTEN_ONLY;
    else if (strcmp(tmp, "self_test") == 0) mode = CAN_MODE_SELF_TEST;

    int err = devctl(g_ch_fds[ch], DCMD_CAN_SET_MODE, &mode, sizeof mode, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "DCMD_CAN_SET_MODE rejected"); return; }

    char b[128];
    snprintf(b, sizeof b, "{\"ok\":true,\"ch\":%d,\"mode\":\"%s\"}", ch, mode_name(mode));
    reply_http(fd, 200, b);
}

static void handle_busoff(int fd, const char *q)
{
    int ch = parse_ch(q, 0);
    if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }
    char tmp[32];
    if (!qparam(q, "action", tmp, sizeof tmp)) { reply_err(fd, 400, EINVAL, "missing action"); return; }

    struct can_busoff_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    if (strcmp(tmp, "inject") == 0) cmd.action = CAN_BUSOFF_INJECT;
    else if (strcmp(tmp, "recover") == 0) cmd.action = CAN_BUSOFF_RECOVER;
    else { reply_err(fd, 400, EINVAL, "action must be inject or recover"); return; }

    int err = devctl(g_ch_fds[ch], DCMD_CAN_BUSOFF_CTRL, &cmd, sizeof cmd, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "DCMD_CAN_BUSOFF_CTRL failed"); return; }

    struct can_stats st;
    memset(&st, 0, sizeof st);
    (void)devctl(g_ch_fds[ch], DCMD_CAN_GET_STATS, &st, sizeof st, NULL);

    char b[256];
    snprintf(b, sizeof b,
             "{\"ok\":true,\"ch\":%d,\"action\":\"%s\",\"state\":\"%s\",\"recovery_us\":%u}",
             ch, tmp, state_name(st.state), cmd.recovery_us);
    reply_http(fd, 200, b);
}

/* Automated E2E burst test: TX count frames on /dev/can0 -> hardware CAN bus -> PCI IRQ -> RX on /dev/can1 */
static void handle_test_burst(int fd, const char *q)
{
    if (g_ch_count < 2) { reply_err(fd, 400, ENODEV, "burst loopback requires 2 CAN channels"); return; }
    char tmp[32];
    int count = 50;
    uint32_t base_id = 0x200u;
    if (qparam(q, "count", tmp, sizeof tmp)) count = atoi(tmp);
    if (qparam(q, "id", tmp, sizeof tmp)) base_id = (uint32_t)strtoul(tmp, NULL, 16) & CAN_SFF_MAX_ID;
    if (count < 1) count = 1;
    if (count > 200) count = 200;

    pthread_mutex_lock(&g_ring_mu);
    uint64_t before_seq = g_ring_seq;
    pthread_mutex_unlock(&g_ring_mu);

    uint64_t t0 = now_ns();
    int sent = 0;
    for (int i = 0; i < count; i++) {
        struct can_frame_qnx fr;
        memset(&fr, 0, sizeof fr);
        fr.id = (base_id + (uint32_t)(i & 0x3F)) & CAN_SFF_MAX_ID;
        fr.dlc = 8;
        fr.data[0] = (uint8_t)(i & 0xFF);
        fr.data[1] = (uint8_t)((i >> 8) & 0xFF);
        fr.data[2] = 0xCA;
        fr.data[3] = 0xFE;
        fr.data[4] = 0x51;
        fr.data[5] = 0x4E;
        fr.data[6] = 0x58;
        fr.data[7] = 0x08;
        if (write(g_ch_fds[0], &fr, sizeof fr) == (ssize_t)sizeof fr) {
            sent++;
        }
        /* QEMU delivers each frame synchronously, without CAN bit-time pacing.
         * Give the guest IST time to drain the 64-byte SJA1000 RX FIFO; 2 ms
         * is still several times the wire time of one 500 kbit/s frame. */
        sleep_us(2000u);
    }

    int received = wait_rx_frames(1, before_seq, sent, 2000, NULL, 0);
    uint64_t elapsed_us = (now_ns() - t0) / 1000ULL;

    struct can_stats st0, st1;
    memset(&st0, 0, sizeof st0);
    memset(&st1, 0, sizeof st1);
    (void)devctl(g_ch_fds[0], DCMD_CAN_GET_STATS, &st0, sizeof st0, NULL);
    (void)devctl(g_ch_fds[1], DCMD_CAN_GET_STATS, &st1, sizeof st1, NULL);

    char b[1536];
    size_t off = (size_t)snprintf(b, sizeof b,
        "{\"ok\":%s,\"sent\":%d,\"received\":%d,\"lost\":%d,\"elapsed_us\":%llu,"
        "\"rx_irq_count\":%llu,\"rx_isr_latency\":",
        (sent == count && received == sent) ? "true" : "false",
        sent, received, (sent > received) ? (sent - received) : 0,
        (unsigned long long)elapsed_us, (unsigned long long)st1.irq_count);
    off = append_latency_json(b, sizeof b, off, &st1.isr_latency);
    snprintf(b + off, sizeof b - off, "}");
    reply_http(fd, 200, b);
}

/* Automated hardware acceptance filter test: program /dev/can1 ACR/AMR, verify pass & drop, restore */
static void handle_test_filter(int fd)
{
    if (g_ch_count < 2) { reply_err(fd, 400, ENODEV, "filter test requires 2 CAN channels"); return; }

    struct can_filter_cfg prev_flt;
    memset(&prev_flt, 0, sizeof prev_flt);
    (void)devctl(g_ch_fds[1], DCMD_CAN_GET_FILTER, &prev_flt, sizeof prev_flt, NULL);

    struct can_filter_cfg flt;
    memset(&flt, 0, sizeof flt);
    flt.enabled = 1;
    flt.single_mode = 1;
    flt.extended = 0;
    flt.code = 0x120;
    flt.mask = 0x7F0; /* Accepts 0x120..0x12F only */
    int err = devctl(g_ch_fds[1], DCMD_CAN_SET_FILTER, &flt, sizeof flt, NULL);
    if (err != EOK) { reply_err(fd, 400, err, "failed to program acceptance filter"); return; }
    (void)devctl(g_ch_fds[1], DCMD_CAN_GET_FILTER, &flt, sizeof flt, NULL);

    pthread_mutex_lock(&g_ring_mu);
    uint64_t before_seq = g_ring_seq;
    pthread_mutex_unlock(&g_ring_mu);

    const uint32_t ids[4] = { 0x123, 0x456, 0x12A, 0x700 };
    for (int i = 0; i < 4; i++) {
        struct can_frame_qnx fr;
        memset(&fr, 0, sizeof fr);
        fr.id = ids[i];
        fr.dlc = 4;
        fr.data[0] = 0xF1;
        fr.data[1] = (uint8_t)i;
        fr.data[2] = (uint8_t)(ids[i] >> 8);
        fr.data[3] = (uint8_t)(ids[i] & 0xFF);
        if (write(g_ch_fds[0], &fr, sizeof fr) == (ssize_t)sizeof fr) {
            ring_push(0, true, &fr);
        }
        sleep_us(2000u);
    }

    gw_frame_ev_t matched[8];
    int rx_cnt = wait_rx_frames(1, before_seq, 2, 500, matched, 8);
    /* Wait briefly to confirm no stray filtered frames arrive */
    sleep_us(50000u);
    rx_cnt = wait_rx_frames(1, before_seq, 4, 10, matched, 8);

    /* Restore previous filter */
    (void)devctl(g_ch_fds[1], DCMD_CAN_SET_FILTER, &prev_flt, sizeof prev_flt, NULL);

    bool pass = (rx_cnt == 2 && matched[0].frame.id == 0x123 && matched[1].frame.id == 0x12A);
    char rx_ids_json[256];
    size_t roff = 0;
    rx_ids_json[0] = '\0';
    int capped = rx_cnt < 8 ? rx_cnt : 8;
    for (int i = 0; i < capped && roff < sizeof rx_ids_json - 20; i++) {
        roff += (size_t)snprintf(rx_ids_json + roff, sizeof rx_ids_json - roff,
                                 "%s\"0x%X\"", i ? "," : "", matched[i].frame.id);
    }
    char b[1024];
    snprintf(b, sizeof b,
        "{\"ok\":%s,\"filter_code\":\"0x%X\",\"filter_mask\":\"0x%X\","
        "\"acr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"],"
        "\"amr\":[\"%02X\",\"%02X\",\"%02X\",\"%02X\"],"
        "\"sent_ids\":[\"0x123\",\"0x456\",\"0x12A\",\"0x700\"],"
        "\"received_count\":%d,\"hw_filtered_dropped\":%d,"
        "\"received_ids\":[%s]}",
        pass ? "true" : "false", flt.code, flt.mask,
        flt.acr[0], flt.acr[1], flt.acr[2], flt.acr[3],
        flt.amr[0], flt.amr[1], flt.amr[2], flt.amr[3],
        rx_cnt, (rx_cnt <= 4) ? (4 - rx_cnt) : 0,
        rx_ids_json);
    reply_http(fd, 200, b);
}

/* Automated invalid-input refusal test against /dev/can0 driver boundary */
static void handle_test_invalid(int fd)
{
    struct can_stats before, after;
    memset(&before, 0, sizeof before);
    memset(&after, 0, sizeof after);
    (void)devctl(g_ch_fds[0], DCMD_CAN_GET_STATS, &before, sizeof before, NULL);

    struct can_frame_qnx bad_dlc = { .id = 0x100, .dlc = 9 };
    errno = 0;
    ssize_t r1 = write(g_ch_fds[0], &bad_dlc, sizeof bad_dlc);
    int e1 = (r1 < 0) ? errno : 0;

    struct can_frame_qnx bad_sff = { .id = 0x800, .dlc = 1 };
    errno = 0;
    ssize_t r2 = write(g_ch_fds[0], &bad_sff, sizeof bad_sff);
    int e2 = (r2 < 0) ? errno : 0;

    struct can_frame_qnx bad_eff = { .id = 0x20000000u, .dlc = 1, .flags = CAN_FLAG_EFF };
    errno = 0;
    ssize_t r3 = write(g_ch_fds[0], &bad_eff, sizeof bad_eff);
    int e3 = (r3 < 0) ? errno : 0;

    struct can_bitrate_cfg bad_br = { .bitrate = 33333 };
    int e4 = devctl(g_ch_fds[0], DCMD_CAN_SET_BITRATE, &bad_br, sizeof bad_br, NULL);

    (void)devctl(g_ch_fds[0], DCMD_CAN_GET_STATS, &after, sizeof after, NULL);

    bool ok = (e1 == EINVAL && e2 == EINVAL && e3 == EINVAL && e4 == EINVAL &&
               (after.invalid_rejected - before.invalid_rejected) >= 4u);
    char b[1024];
    snprintf(b, sizeof b,
        "{\"ok\":%s,\"cases\":["
        "{\"name\":\"dlc_gt_8\",\"errno\":%d,\"rejected\":%s},"
        "{\"name\":\"sff_id_gt_7ff\",\"errno\":%d,\"rejected\":%s},"
        "{\"name\":\"eff_id_gt_1fffffff\",\"errno\":%d,\"rejected\":%s},"
        "{\"name\":\"invalid_bitrate_33333\",\"errno\":%d,\"rejected\":%s}],"
        "\"invalid_rejected_delta\":%llu}",
        ok ? "true" : "false",
        e1, (e1 == EINVAL) ? "true" : "false",
        e2, (e2 == EINVAL) ? "true" : "false",
        e3, (e3 == EINVAL) ? "true" : "false",
        e4, (e4 == EINVAL) ? "true" : "false",
        (unsigned long long)(after.invalid_rejected - before.invalid_rejected));
    reply_http(fd, 200, b);
}

/* Automated Bus-Off inject -> TX ENETDOWN refusal -> deterministic recovery -> post-recovery TX/RX proof */
static void handle_test_busoff(int fd)
{
    if (g_ch_count < 1) { reply_err(fd, 400, ENODEV, "no CAN channels"); return; }

    struct can_busoff_cmd cmd = { .action = CAN_BUSOFF_INJECT, .recovery_us = 0 };
    int e_inj = devctl(g_ch_fds[0], DCMD_CAN_BUSOFF_CTRL, &cmd, sizeof cmd, NULL);

    struct can_frame_qnx probe = { .id = 0x333, .dlc = 2, .data = {0xB0, 0xFF} };
    errno = 0;
    ssize_t wr_blocked = write(g_ch_fds[0], &probe, sizeof probe);
    int e_tx_blocked = (wr_blocked < 0) ? errno : 0;

    cmd.action = CAN_BUSOFF_RECOVER;
    cmd.recovery_us = 0;
    int e_rec = devctl(g_ch_fds[0], DCMD_CAN_BUSOFF_CTRL, &cmd, sizeof cmd, NULL);

    pthread_mutex_lock(&g_ring_mu);
    uint64_t before_seq = g_ring_seq;
    pthread_mutex_unlock(&g_ring_mu);

    probe.id = 0x334;
    probe.data[0] = 0x0C;
    probe.data[1] = 0x0A;
    ssize_t wr_after = write(g_ch_fds[0], &probe, sizeof probe);
    int rx_after = (g_ch_count >= 2 && wr_after == (ssize_t)sizeof probe)
                   ? wait_rx_frames(1, before_seq, 1, 500, NULL, 0) : 0;

    struct can_stats st;
    memset(&st, 0, sizeof st);
    (void)devctl(g_ch_fds[0], DCMD_CAN_GET_STATS, &st, sizeof st, NULL);

    bool ok = (e_inj == EOK && e_tx_blocked == ENETDOWN && e_rec == EOK &&
               wr_after == (ssize_t)sizeof probe && (g_ch_count < 2 || rx_after >= 1));
    char b[1024];
    snprintf(b, sizeof b,
        "{\"ok\":%s,\"tx_during_busoff_errno\":%d,\"tx_during_busoff_refused\":%s,"
        "\"recovery_us\":%u,\"post_recovery_tx_ok\":%s,\"post_recovery_rx_count\":%d,"
        "\"state\":\"%s\",\"bus_off_events\":%llu,\"bus_off_recoveries\":%llu}",
        ok ? "true" : "false", e_tx_blocked, (e_tx_blocked == ENETDOWN) ? "true" : "false",
        cmd.recovery_us, (wr_after == (ssize_t)sizeof probe) ? "true" : "false",
        rx_after, state_name(st.state),
        (unsigned long long)st.bus_off_events, (unsigned long long)st.bus_off_recoveries);
    reply_http(fd, 200, b);
}

static void handle_reset_stats(int fd, const char *q)
{
    char tmp[16];
    if (!qparam(q, "ch", tmp, sizeof tmp) || strcmp(tmp, "all") == 0) {
        for (int i = 0; i < g_ch_count; i++) {
            (void)devctl(g_ch_fds[i], DCMD_CAN_RESET_STATS, NULL, 0, NULL);
        }
        pthread_mutex_lock(&g_ring_mu);
        memset(g_ring, 0, sizeof g_ring);
        g_ring_seq = 0;
        pthread_mutex_unlock(&g_ring_mu);
    } else {
        int ch = parse_ch(q, 0);
        if (ch < 0) { reply_err(fd, 400, EINVAL, "invalid channel"); return; }
        (void)devctl(g_ch_fds[ch], DCMD_CAN_RESET_STATS, NULL, 0, NULL);
    }
    reply_http(fd, 200, "{\"ok\":true}");
}

static void handle_client(int fd)
{
    char req[2048];
    ssize_t n = read(fd, req, sizeof req - 1);
    if (n <= 0) return;
    req[n] = '\0';

    char method[12], target[1024];
    if (sscanf(req, "%11s %1023s", method, target) != 2) return;

    if (strcmp(method, "OPTIONS") == 0) {
        reply_http(fd, 204, "");
        return;
    }

    char *q = strchr(target, '?');
    if (q) *q++ = '\0';
    bool is_post = (strcmp(method, "POST") == 0);

    if (strcmp(target, "/api/status") == 0) {
        handle_status(fd);
    } else if (strcmp(target, "/api/frames") == 0) {
        handle_frames(fd, q);
    } else if (strcmp(target, "/api/regs") == 0) {
        handle_regs(fd, q);
    } else if (is_post && strcmp(target, "/api/tx") == 0) {
        handle_tx(fd, q);
    } else if (is_post && strcmp(target, "/api/config/bitrate") == 0) {
        handle_config_bitrate(fd, q);
    } else if (is_post && strcmp(target, "/api/config/filter") == 0) {
        handle_config_filter(fd, q);
    } else if (is_post && strcmp(target, "/api/config/mode") == 0) {
        handle_config_mode(fd, q);
    } else if (is_post && strcmp(target, "/api/busoff") == 0) {
        handle_busoff(fd, q);
    } else if (is_post && strcmp(target, "/api/reset-stats") == 0) {
        handle_reset_stats(fd, q);
    } else if (is_post && strcmp(target, "/api/test/burst") == 0) {
        handle_test_burst(fd, q);
    } else if (is_post && strcmp(target, "/api/test/filter") == 0) {
        handle_test_filter(fd);
    } else if (is_post && strcmp(target, "/api/test/invalid") == 0) {
        handle_test_invalid(fd);
    } else if (is_post && strcmp(target, "/api/test/busoff") == 0) {
        handle_test_busoff(fd);
    } else {
        reply_http(fd, 404, "{\"ok\":false,\"error\":\"not found\"}");
    }
}

int main(int argc, char **argv)
{
    int port = (argc > 1) ? atoi(argv[1]) : 8080;
    g_boot_ns = now_ns();
    signal(SIGPIPE, SIG_IGN);

    /* Wait briefly for /dev/can0 to appear if started concurrently at boot */
    for (int attempt = 0; attempt < 20; attempt++) {
        int fd = open("/dev/can0", O_RDWR | O_NONBLOCK);
        if (fd >= 0) {
            g_ch_fds[0] = fd;
            g_ch_count = 1;
            break;
        }
        sleep_us(250000u);
    }
    if (g_ch_count == 0) {
        fprintf(stderr, "can_gateway: /dev/can0 unavailable\n");
        return 1;
    }

    for (int i = 1; i < GW_MAX_CHANNELS; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/can%d", i);
        int fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd < 0) break;
        g_ch_fds[g_ch_count++] = fd;
    }
    fprintf(stderr, "[can_gateway] attached to %d CAN device(s), listening on :%d\n", g_ch_count, port);

    pthread_t rx_tid;
    if (pthread_create(&rx_tid, NULL, rx_pump_thread, NULL) != 0) {
        perror("pthread_create");
        return 1;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(srv, 16) != 0) {
        perror("can_gateway bind/listen");
        return 1;
    }

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) continue;
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        handle_client(c);
        close(c);
    }
}

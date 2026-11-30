/*
 * IronBus (dev-can-pci): Portable CAN frame ring buffer, ISR wake latency tracker, and boundary validation.
 */
#include "can_ring.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

int can_validate_tx_frame(const struct can_frame_qnx *frame)
{
    if (!frame) return -EINVAL;
    if (frame->dlc > CAN_MAX_DLC) return -EINVAL;
    if ((frame->flags & ~CAN_FLAG_VALID_TX_MASK) != 0u) return -EINVAL;

    if (frame->flags & CAN_FLAG_EFF) {
        if (frame->id > CAN_EFF_MAX_ID) return -EINVAL;
    } else {
        if (frame->id > CAN_SFF_MAX_ID) return -EINVAL;
    }
    return 0;
}

void can_ring_init(can_ring_t *r)
{
    if (!r) return;
    memset(r, 0, sizeof *r);
}

void can_ring_clear(can_ring_t *r)
{
    if (!r) return;
    r->head = 0;
    r->tail = 0;
    r->count = 0;
}

bool can_ring_push(can_ring_t *r, const struct can_frame_qnx *frame)
{
    if (!r || !frame) return false;
    if (r->count >= CAN_RX_RING_CAP) {
        /* Overwrite oldest frame so newest telemetry is preserved, count drop */
        r->tail = (r->tail + 1u) % CAN_RX_RING_CAP;
        r->count--;
        r->drops++;
        r->buf[r->head] = *frame;
        r->head = (r->head + 1u) % CAN_RX_RING_CAP;
        r->count++;
        return false;
    }
    r->buf[r->head] = *frame;
    r->head = (r->head + 1u) % CAN_RX_RING_CAP;
    r->count++;
    return true;
}

bool can_ring_pop(can_ring_t *r, struct can_frame_qnx *out)
{
    if (!r || !out || r->count == 0u) return false;
    *out = r->buf[r->tail];
    r->tail = (r->tail + 1u) % CAN_RX_RING_CAP;
    r->count--;
    return true;
}

uint32_t can_ring_count(const can_ring_t *r)
{
    return r ? r->count : 0u;
}

void can_lat_init(can_lat_tracker_t *t)
{
    if (!t) return;
    memset(t, 0, sizeof *t);
}

static uint32_t lat_bucket_idx(uint64_t us)
{
    if (us < 10u)   return 0u;
    if (us < 25u)   return 1u;
    if (us < 50u)   return 2u;
    if (us < 100u)  return 3u;
    if (us < 250u)  return 4u;
    if (us < 500u)  return 5u;
    if (us < 1000u) return 6u;
    return 7u;
}

void can_lat_record_us(can_lat_tracker_t *t, uint64_t us)
{
    if (!t) return;
    if (t->samples == 0u || us < t->min_us) t->min_us = us;
    if (us > t->max_us) t->max_us = us;
    t->last_us = us;
    t->samples++;
    t->buckets[lat_bucket_idx(us)]++;

    t->window[t->win_pos] = us;
    t->win_pos = (t->win_pos + 1u) % CAN_LAT_WINDOW_CAP;
    if (t->win_len < CAN_LAT_WINDOW_CAP) {
        t->win_len++;
    }
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static uint64_t pct_from_sorted(const uint64_t *arr, uint32_t n, uint32_t num, uint32_t den)
{
    if (n == 0u) return 0u;
    uint32_t idx = (uint32_t)(((uint64_t)(n - 1u) * num + (den - 1u)) / den);
    if (idx >= n) idx = n - 1u;
    return arr[idx];
}

void can_lat_snapshot(const can_lat_tracker_t *t, struct can_latency_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!t || t->samples == 0u) return;

    out->samples = t->samples;
    out->min_us  = t->min_us;
    out->max_us  = t->max_us;
    out->last_us = t->last_us;
    memcpy(out->buckets, t->buckets, sizeof out->buckets);

    uint64_t sorted[CAN_LAT_WINDOW_CAP];
    uint32_t n = t->win_len;
    if (n > CAN_LAT_WINDOW_CAP) n = CAN_LAT_WINDOW_CAP;
    memcpy(sorted, t->window, (size_t)n * sizeof(uint64_t));
    qsort(sorted, n, sizeof(uint64_t), cmp_u64);

    out->p50_us = pct_from_sorted(sorted, n, 50u, 100u);
    out->p95_us = pct_from_sorted(sorted, n, 95u, 100u);
    out->p99_us = pct_from_sorted(sorted, n, 99u, 100u);
}

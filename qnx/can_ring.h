/*
 * IronBus (dev-can-pci): Portable CAN frame ring buffer, ISR wake latency tracker, and boundary validation.
 */
#ifndef QNX_PCICAN_RING_H
#define QNX_PCICAN_RING_H

#include <stdint.h>
#include <stdbool.h>
#include "can_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAN_RX_RING_CAP      512u
#define CAN_LAT_WINDOW_CAP  1024u

/* Fixed-capacity lock-external FIFO ring buffer for CAN frames */
typedef struct can_ring {
    struct can_frame_qnx buf[CAN_RX_RING_CAP];
    uint32_t head;
    uint32_t tail;
    uint32_t count;
    uint64_t drops;
} can_ring_t;

/* Rolling window + histogram ISR-to-thread wake latency tracker */
typedef struct can_lat_tracker {
    uint64_t window[CAN_LAT_WINDOW_CAP];
    uint32_t win_pos;
    uint32_t win_len;
    uint64_t samples;
    uint64_t min_us;
    uint64_t max_us;
    uint64_t last_us;
    uint64_t buckets[CAN_LAT_BUCKETS];
} can_lat_tracker_t;

/* Strict driver-boundary validation for user-supplied TX frames. Returns 0 or -EINVAL. */
int can_validate_tx_frame(const struct can_frame_qnx *frame);

/* Ring buffer operations */
void     can_ring_init(can_ring_t *r);
void     can_ring_clear(can_ring_t *r);
bool     can_ring_push(can_ring_t *r, const struct can_frame_qnx *frame);
bool     can_ring_pop(can_ring_t *r, struct can_frame_qnx *out);
uint32_t can_ring_count(const can_ring_t *r);

/* Latency tracker operations */
void can_lat_init(can_lat_tracker_t *t);
void can_lat_record_us(can_lat_tracker_t *t, uint64_t us);
void can_lat_snapshot(const can_lat_tracker_t *t, struct can_latency_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* QNX_PCICAN_RING_H */

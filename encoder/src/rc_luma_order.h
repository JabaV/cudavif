#pragma once

#include <stdint.h>
#include "av1g/hd.h"

inline constexpr int rc_luma_task_chunk = 32;
inline constexpr int rc_luma_logical_warps = 4;

// rc_luma keeps the first equal score in each of four logical warps,
// then takes the lowest logical warp on a tie. The slot restarts each pass.
AV1G_HD uint64_t rc_luma_order(unsigned slot, unsigned submission) {
    return (uint64_t(slot % rc_luma_logical_warps) << 32) | submission;
}

AV1G_HD bool rc_luma_precedes(float cost, uint64_t order, float best_cost, uint64_t best_order) {
    return cost < best_cost || (cost == best_cost && order < best_order);
}

AV1G_HD int rc_luma_half_tasks(int w, int h, int total) {
    if (w > 8 || h > 8) return 0;
    const int tail = total % rc_luma_task_chunk;
    return total - (tail <= rc_luma_logical_warps ? tail : 0);
}

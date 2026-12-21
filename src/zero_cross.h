#pragma once
#include <stdint.h>

/* A cut at i joins the samples on either side of i. Dry SAM PCM is
 * unsigned, with silence at 128. Keep both directions for loop matching. */
enum { ZC_RADIUS = 64, ZC_BLOCK = ZC_RADIUS * 2 + 2 };
typedef struct {
    uint32_t target, lo, hi;  /* PCM range [lo, hi), including the left neighbour */
    uint8_t pcm[ZC_BLOCK];
} zc_edge_t;

static inline void zc_prepare(zc_edge_t *edge, uint32_t target, uint32_t size, unsigned radius) {
    edge->target = target;
    edge->lo = edge->hi = 0;
    if (!target || target >= size) return; /* Preserve the full phrase edges. */
    edge->lo = target > radius ? target - radius - 1 : 0;
    edge->hi = target + radius < size ? target + radius + 1 : size;
}

static inline void zc_resolve(const zc_edge_t edges[2], uint32_t cuts[2]) {
    enum { NONE = ZC_RADIUS + 1 };
    unsigned distance[2][2] = {{NONE, NONE}, {NONE, NONE}};
    uint32_t candidate[2][2];
    for (unsigned e = 0; e < 2; ++e) {
        const zc_edge_t *edge = &edges[e];
        candidate[e][0] = candidate[e][1] = edge->target;
        for (uint32_t i = edge->lo + 1; i < edge->hi; ++i) {
            unsigned a = edge->pcm[i-edge->lo-1], b = edge->pcm[i-edge->lo];
            unsigned d = i < edge->target ? edge->target-i : i-edge->target;
            if (a <= 128 && b >= 128 && d < distance[e][0]) {
                candidate[e][0] = i;
                distance[e][0] = d;
            }
            if (a >= 128 && b <= 128 && d < distance[e][1]) {
                candidate[e][1] = i;
                distance[e][1] = d;
            }
        }
        cuts[e] = candidate[e][distance[e][1] < distance[e][0]];
    }
    /* Prefer a pair on the same slope with the least combined movement.
     * If no such pair exists, retain each nearest independent cut. */
    unsigned best = 2 * NONE;
    for (unsigned dir = 0; dir < 2; ++dir) {
        unsigned cost = distance[0][dir] + distance[1][dir];
        if (distance[0][dir] < NONE && distance[1][dir] < NONE && cost < best) {
            cuts[0] = candidate[0][dir];
            cuts[1] = candidate[1][dir];
            best = cost;
        }
    }
}

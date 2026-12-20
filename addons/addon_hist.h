/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * addon_hist.h - the log-linear latency histogram the add-ons share (gptps_stats'
 * per-row histograms, gptps_tui's percentile columns). Internal: never installed, and
 * tools/amalgamate.sh inlines it into each add-on that includes it, as it does
 * addon_compat.h, so a shipped add-on stays one .c and one .h.
 *
 * THE LAYOUT. A value v (ms) goes to one of nb buckets, with 2^sb sub-buckets in every
 * power of two (an HDR-style log-linear layout, sb the sub-bucket bits):
 *   - v < 2 * 2^sb                   bucket v: these values are exact;
 *   - else, with k = floor(log2 v)    bucket 2*2^sb + (k - sb - 1)*2^sb + the next sb
 *                                     bits of v below its leading one;
 *   - past the last bucket            the last one, which is open-ended.
 * sb = 0 is the plain log2 histogram (bucket b >= 1 holds [2^(b-1), 2^b)). A bucket
 * [lo, hi) past the exact range is lo / 2^sb wide, so any value in it is within a factor
 * (1 + 2^-sb) of hi - 1: reporting the bucket's largest value never under-states a
 * quantile and over-states it by less than 100 / 2^sb percent (25% at sb = 2).
 *
 * WHY THIS SHAPE. A latency spans six orders of magnitude, and what matters about it is
 * its relative error: 3 ms vs 4 ms is news, 30 000 ms vs 30 001 ms is not. Fixed memory
 * with a bounded relative error is exactly what a log-linear histogram gives, and no
 * fixed-size structure does better for arbitrary quantiles (an exact quantile needs the
 * samples themselves). Recording is O(1): one count-leading-zeros (or at most 63 shifts
 * where the compiler has none) and one increment; a quantile is one pass over nb counts.
 * Two histograms of the same layout merge by adding counts, so shards fold exactly.
 */
#ifndef GPTPS_ADDON_HIST_H
#define GPTPS_ADDON_HIST_H

#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#  define AHIST_UNUSED __attribute__((unused))
#else
#  define AHIST_UNUSED
#endif

/* floor(log2 v) for v > 0. */
static AHIST_UNUSED unsigned ahist_log2(uint64_t v)
{
#if defined(__GNUC__) || defined(__clang__)
    return 63u - (unsigned)__builtin_clzll((unsigned long long)v);
#else
    unsigned k = 0;
    while (v >>= 1) ++k;
    return k;
#endif
}

/* The bucket of v, in a layout of nb (>= 2 * 2^sb) buckets with sb sub-bucket bits. */
static AHIST_UNUSED size_t ahist_index(uint64_t v, unsigned sb, size_t nb)
{
    uint64_t sub = (uint64_t)1 << sb, idx;
    unsigned k;
    if (v < 2 * sub) idx = v;
    else {
        k = ahist_log2(v);
        idx = 2 * sub + (uint64_t)(k - sb - 1) * sub + ((v >> (k - sb)) - sub);
    }
    return idx < (uint64_t)nb ? (size_t)idx : nb - 1;
}

/* The smallest value bucket i holds. */
static AHIST_UNUSED uint64_t ahist_lo(size_t i, unsigned sb)
{
    uint64_t sub = (uint64_t)1 << sb, j;
    unsigned k;
    if ((uint64_t)i < 2 * sub) return (uint64_t)i;
    j = (uint64_t)i - 2 * sub;
    k = (unsigned)(j >> sb) + sb + 1;
    return (sub + (j & (sub - 1))) << (k - sb);
}

/* The largest value bucket i holds: UINT64_MAX for the last, open-ended one. */
static AHIST_UNUSED uint64_t ahist_hi(size_t i, unsigned sb, size_t nb)
{
    if (i + 1 >= nb) return UINT64_MAX;
    return ahist_lo(i + 1, sb) - 1;
}

/* The bucket holding the r-th smallest sample (r >= 1), counting up through b; the last
 * bucket when the counts add up to less than r. */
static AHIST_UNUSED size_t ahist_rank(const uint64_t *b, size_t nb, uint64_t r)
{
    uint64_t c = 0;
    size_t i;
    for (i = 0; i + 1 < nb; ++i) { c += b[i]; if (c >= r) break; }
    return i;
}

#endif /* GPTPS_ADDON_HIST_H */

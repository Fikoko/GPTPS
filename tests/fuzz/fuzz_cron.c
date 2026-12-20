/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * fuzz_cron.c - addons/gptps_timer's cron parser and next-match search under a fuzzer.
 *
 * The input is 8 bytes of a start time, 2 of a UTC offset, then the spec. A spec may be
 * refused - that is the parser's job - but never crash, read past its bound or loop,
 * and what it accepts must hold to what the timer assumes of it:
 *   - the next match is strictly after the start, on a whole minute of the offset;
 *   - it is the FIRST match: searching again from a millisecond before it finds it;
 *   - searching from it finds a later one (a valid spec matches forever).
 */
#include "gptps_timer.h"
#include "fuzz_common.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char     spec[1024];
    int64_t  after = 0, out = 0, again = 0, later = 0;
    int      off, i;
    size_t   n;
    if (size < 10 || size > FZ_MAX_INPUT) return 0;
    for (i = 0; i < 8; ++i) after = (int64_t)(((uint64_t)after << 8) | data[i]);
    after %= (int64_t)1 << 50;                    /* inside the documented range */
    off = (int)(((unsigned)data[8] << 8 | data[9]) % 2881u) - 1440;
    n = size - 10 < sizeof spec - 1 ? size - 10 : sizeof spec - 1;
    memcpy(spec, data + 10, n);
    spec[n] = '\0';
    if (gptps_timer_cron_next(spec, off, after, &out) != GPTPS_OK) return 0;
    FZ_ASSERT(out > after, "the next match is not after the start");
    FZ_ASSERT((((out + (int64_t)off * 60000) % 60000) + 60000) % 60000 == 0,
              "a match is not on a whole minute");
    FZ_ASSERT(gptps_timer_cron_next(spec, off, out - 1, &again) == GPTPS_OK && again == out,
              "the next match is not the first one");
    FZ_ASSERT(gptps_timer_cron_next(spec, off, out, &later) == GPTPS_OK && later > out,
              "an accepted spec stops matching");
    return 0;
}

/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ring.h - wait-free intake from an interrupt handler or a real-time thread
 * (add-on).
 *
 * gptps_submit takes the engine's mutex and may allocate, so it must not be called
 * from an interrupt handler, and a real-time thread that calls it can block behind
 * whichever thread holds the lock. This add-on puts a pre-sized ring of fixed-size
 * submit records in front of the engine:
 *
 *   static unsigned char mem[...];                 // gptps_ring_bytes(&cfg) bytes
 *   gptps_ring_init(mem, sizeof mem, &cfg, &r);    // or gptps_ring_create(&cfg, &r)
 *
 *   void uart_isr(void) {                          // producer: no lock, no allocation
 *       gptps_ring_push(r, 0, TASK_RX, rx_buf, n); // GPTPS_E_FULL: dropped and counted
 *   }
 *
 *   for (;;) {                                     // consumer: the host's loop
 *       gptps_ring_drain(r, e, 0, NULL);           // records -> gptps_submit_ex
 *       gptps_step(e, &ran);                       // MANUAL; THREADED needs no step
 *       ...sleep until gptps_next_wake_ms(e) or the next interrupt...
 *   }
 *
 * WHAT "WAIT-FREE" MEANS HERE
 *   gptps_ring_push finishes in a bounded number of its own steps whatever any other
 *   thread does: one acquire load, a copy of at most GPTPS_RING_PAYLOAD bytes, one
 *   release store, and the host's notify hook if it set one. It never loops, never
 *   takes a lock, never allocates and never calls the engine. When the lane is full
 *   it does not wait for room: it drops the record, counts it, and returns
 *   GPTPS_E_FULL. That is the overflow policy, and it is the only one a producer that
 *   must not wait can have.
 *
 * LANES: SPSC, NOT MPSC, AND WHY
 *   The only atomics this file assumes are a 32-bit acquire load and a 32-bit release
 *   store - the two the HAL already asks every port for (gptps_hal.h). A ring that
 *   several producers share needs a read-modify-write (a compare-and-swap or a
 *   fetch-add) to claim a slot, and not every target has one: a Cortex-M0 has no
 *   LDREX/STREX, and the HAL does not ask for it. So each LANE is a single-producer,
 *   single-consumer ring, and a ring has as many lanes as it has producers: one per
 *   interrupt source or real-time thread. The consumer drains every lane. Records of
 *   one lane are submitted in the order they were pushed; between lanes there is no
 *   order, and the consumer starts each drain at the lane after the one it started at
 *   last time, so no lane can starve another.
 *
 *   A lane must have ONE producer at a time. Two threads on one lane, or an interrupt
 *   that can preempt another push to the same lane (a higher-priority ISR, a nested
 *   one), corrupt it: give each its own lane.
 *
 * THE CONSUMER SIDE
 *   gptps_ring_drain, gptps_ring_consume and gptps_ring_get_stats are the consumer, and
 *   only one thread may be the consumer at a time - the MANUAL loop before each
 *   gptps_step, or one host thread in THREADED mode. A drain never waits either: it
 *   takes what each lane held when it looked, so one call is bounded by the ring's
 *   size even while producers keep pushing.
 *
 *   A record the engine refuses for a reason that will not pass (an unknown task, a
 *   payload over the task's max_payload_bytes, a declared cost that can never fit:
 *   any status other than the four below) is consumed, counted as rejected, and
 *   handed to the on_reject hook if there is one. A refusal that may pass -
 *   GPTPS_E_FULL (max_intake_depth, a type's max_queued, a bounded engine with every
 *   item in use), GPTPS_E_NOMEM, GPTPS_E_SHUTDOWN, GPTPS_E_BUSY - leaves the record at
 *   the head of its lane and stops draining that lane, so the engine's backpressure
 *   reaches the ring: the lane fills, and the producer's pushes are then dropped and
 *   counted. Such a record holds up the records behind it on its lane until it is
 *   taken; the other lanes go on.
 *
 * THREADED HOSTS
 *   An interrupt cannot signal a condition variable, so nothing here wakes a host
 *   thread by itself. A host thread drains on whatever wakes it: a timer, a poll of
 *   gptps_ring_pending, or the notify hook, which push calls after every record it
 *   stores, from the producer's context. On an RTOS that is a semaphore give from
 *   the ISR; between threads, a condition variable signal. It is called on every push
 *   rather than only on the push that makes a lane non-empty, because the producer
 *   cannot tell that push apart from one racing the consumer without a full fence,
 *   and a wake-up missed there is a record nobody drains until the next one arrives.
 *
 * ATOMICS
 *   GCC and Clang: __atomic_load_n / __atomic_store_n with acquire / release, as
 *   src/hal_posix.c does. MSVC: the Interlocked full barriers, as src/hal_win.c does.
 *   Any other compiler, or a build that defines GPTPS_RING_USE_HAL: the HAL's own
 *   gptps_hal_load_acquire_u32 / gptps_hal_store_release_u32, which a port links
 *   with the core (the freestanding build in freestanding/build.sh does this). Both
 *   are symbols of the core library, not of the public API, so that last choice
 *   needs the core linked statically or the HAL compiled beside it.
 *
 * MEMORY
 *   One block, sized by gptps_ring_bytes and fixed at init: the ring never grows and
 *   allocates nothing after init - or at all, with gptps_ring_init on memory the host
 *   owns (a static array on a target with no heap). Each lane keeps its producer's
 *   index and its consumer's index on separate GPTPS_RING_CACHELINE-byte lines, so a
 *   producer and the consumer on two cores do not write the same cache line.
 *
 * Portable C99: no lock, no thread, no platform call. Builds in the freestanding
 * port (define GPTPS_RING_NO_HEAP there to leave out create/destroy and malloc).
 */
#ifndef GPTPS_RING_H
#define GPTPS_RING_H

#include "gptps.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Inline payload bytes per record, at most 255 (a record stores its length in one
 * byte). A larger payload belongs in a buffer the host owns, with its index or
 * address in the payload. Build-time; the ring records the value it was built with,
 * so a header compiled with a different one cannot overrun a record. */
#ifndef GPTPS_RING_PAYLOAD
#define GPTPS_RING_PAYLOAD 48u
#endif

/* Bytes that keep a lane's producer index and consumer index apart. 64 suits most
 * cores; a target with no data cache can set it to 4 and save the padding. */
#ifndef GPTPS_RING_CACHELINE
#define GPTPS_RING_CACHELINE 64u
#endif

/* gptps_ring_push_ex flags: which of priority and tag the record carries. Without
 * them the item gets its task's default priority and a tag of 0. */
#define GPTPS_RING_PRIORITY 0x1u   /* submit with GPTPS_SUBMIT_PRIORITY */
#define GPTPS_RING_TAG      0x2u   /* submit with GPTPS_SUBMIT_TAG (ABI 2.12) */

typedef struct gptps_ring gptps_ring;

/* A record as the consumer sees it. `payload` is valid only during the call it is
 * passed to. */
typedef struct gptps_ring_msg {
    uint32_t    lane;
    uint16_t    task;       /* index into gptps_ring_config.tasks */
    uint16_t    flags;      /* GPTPS_RING_PRIORITY | GPTPS_RING_TAG */
    int32_t     priority;
    uint64_t    tag;
    const void *payload;
    size_t      len;
} gptps_ring_msg;

typedef struct gptps_ring_config {
    size_t             struct_size;  /* = sizeof(gptps_ring_config) */
    uint32_t           lanes;        /* producers, one lane each; 0 means 1 */
    uint32_t           capacity;     /* records per lane, rounded up to a power of two;
                                      * 0 means 64; at most 2^30 */
    /* Task names, by the index a push gives. The ring keeps the pointers, not copies:
     * the strings must outlive it (string literals usually do). */
    const char *const *tasks;
    uint32_t           task_count;   /* 1..65535 */
    /* Consumer side, optional: a record the engine refused for good (see above). */
    void             (*on_reject)(void *user, const gptps_ring_msg *m, gptps_status why);
    /* Producer side, optional: called after every record a push stores, on the
     * producer's thread or in its interrupt, so it must be safe there. */
    void             (*notify)(void *user, uint32_t lane);
    void              *user;         /* passed to on_reject and notify */
} gptps_ring_config;

/* Counters, as the consumer last saw them. */
typedef struct gptps_ring_stats {
    size_t   struct_size;   /* = sizeof(gptps_ring_stats) */
    uint64_t pushed;        /* records stored by push */
    uint64_t dropped;       /* pushes refused because their lane was full */
    uint64_t invalid;       /* pushes refused for a bad task index or length */
    uint64_t submitted;     /* records the engine (or a consume sink) took */
    uint64_t rejected;      /* records consumed because the engine refused them for good */
    uint64_t queued;        /* records in the ring now */
} gptps_ring_stats;

/* Bytes gptps_ring_init needs for `cfg`; 0 if cfg is invalid. */
size_t gptps_ring_bytes(const gptps_ring_config *cfg);

/* Lay a ring out in `mem` (at least gptps_ring_bytes(cfg) bytes, aligned for a
 * uint64_t). Allocates nothing; the ring lives as long as `mem`, and needs no
 * teardown. GPTPS_E_INVAL for a bad config, too little memory or a misaligned
 * block. */
gptps_status gptps_ring_init(void *mem, size_t len, const gptps_ring_config *cfg,
                             gptps_ring **out);

#ifndef GPTPS_RING_NO_HEAP
/* The same, in a block from malloc; gptps_ring_destroy frees it. */
gptps_status gptps_ring_create(const gptps_ring_config *cfg, gptps_ring **out);
void         gptps_ring_destroy(gptps_ring *r);
#endif

/* PRODUCER. Store one record on `lane`, wait-free. GPTPS_OK; GPTPS_E_FULL when the
 * lane is full (the record is dropped and counted); GPTPS_E_INVAL for a NULL ring, a
 * lane out of range, a task index out of range, len over GPTPS_RING_PAYLOAD, or a
 * NULL payload with len > 0 (counted as invalid when the lane is valid). */
gptps_status gptps_ring_push(gptps_ring *r, uint32_t lane, uint16_t task,
                             const void *payload, size_t len);
gptps_status gptps_ring_push_ex(gptps_ring *r, uint32_t lane, uint16_t task,
                                const void *payload, size_t len,
                                unsigned flags, int32_t priority, uint64_t tag);

/* CONSUMER. Submit up to `max` records (0: every record each lane held when the
 * drain reached it) to `e` with gptps_submit_ex. *out_n (may be NULL) is how many
 * were submitted. GPTPS_OK when every lane was drained as far as it looked; otherwise
 * the first transient refusal (GPTPS_E_FULL, _NOMEM, _SHUTDOWN, _BUSY), whose record
 * stays in the ring. Never from an interrupt: it calls the engine. */
gptps_status gptps_ring_drain(gptps_ring *r, gptps *e, size_t max, size_t *out_n);

/* CONSUMER. As gptps_ring_drain, with the host's own sink in place of
 * gptps_submit_ex - to route records somewhere else, or inspect them. The sink's
 * return value is read as a submit status: GPTPS_OK takes the record, a transient
 * status above leaves it and stops its lane, anything else rejects it. */
typedef gptps_status (*gptps_ring_sink)(void *user, const gptps_ring_msg *m);
gptps_status gptps_ring_consume(gptps_ring *r, gptps_ring_sink sink, void *user,
                                size_t max, size_t *out_n);

/* Records in the ring now, over every lane. Any thread; while producers push, a
 * snapshot that is already stale when it returns. Use it to decide whether to drain,
 * not to count. */
size_t gptps_ring_pending(const gptps_ring *r);

/* CONSUMER. The counters. A producer's counters are 32-bit and wrap; the consumer
 * folds them into these 64-bit sums on every drain and every call here, which is
 * exact as long as one lane does not see 2^32 pushes between two of those calls. */
gptps_status gptps_ring_get_stats(gptps_ring *r, gptps_ring_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* GPTPS_RING_H */

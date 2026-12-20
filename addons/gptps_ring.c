/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * gptps_ring.c - lock-free single-producer lanes of submit records, drained into
 * gptps_submit_ex by one consumer. See gptps_ring.h for the contract; the notes
 * here are about why the code is shaped the way it is.
 *
 * One lane is the classic two-index ring: the producer owns `tail`, the consumer
 * owns `head`, both run freely over the whole uint32_t range and are reduced by a
 * mask only to address a slot. Free-running indices are what let "full" and "empty"
 * be told apart without a spare slot or a shared count (which would need a
 * read-modify-write): empty is tail == head, full is tail - head == capacity, and
 * because capacity is a power of two at most 2^30 it divides 2^32, so the mask stays
 * right across the wrap.
 *
 * The orderings, which are all the synchronization there is:
 *   producer: write the slot, THEN release-store tail - so a consumer that
 *             acquire-loads the new tail sees the whole record;
 *   consumer: read the slot, THEN release-store head - so a producer that
 *             acquire-loads the new head knows the slot is free to overwrite.
 * Each index has one writer, and its writer reads it back with a plain load (only it
 * can have changed it); every load of the OTHER side's index is an acquire.
 */
#include "gptps_ring.h"

#include <string.h>
#include <stdint.h>
#ifndef GPTPS_RING_NO_HEAP
#include <stdlib.h>
#endif

#if GPTPS_RING_PAYLOAD > 255u
#error "GPTPS_RING_PAYLOAD must be at most 255: a record stores its length in one byte"
#endif
#if GPTPS_RING_CACHELINE < 1u
#error "GPTPS_RING_CACHELINE must be at least 1"
#endif

/* --- the two atomics ------------------------------------------------------ *
 * The same choice of primitive as the bundled HALs, so the ring is exactly as
 * portable as the core: GCC/Clang builtins (which ThreadSanitizer understands, so
 * the stress test checks the orderings and not just the outcome), MSVC's
 * Interlocked full barriers (MSVC's volatile is not acquire/release on ARM64), and
 * otherwise the port's own HAL pair. */
#if defined(GPTPS_RING_USE_HAL) || (!defined(__GNUC__) && !defined(_MSC_VER))
/* Declared here rather than by including gptps_hal.h: that header is internal to the
 * core and never installed. The signatures are the HAL contract's. */
uint32_t gptps_hal_load_acquire_u32(const uint32_t *p);
void     gptps_hal_store_release_u32(uint32_t *p, uint32_t v);
#  define RING_LOAD(p)     gptps_hal_load_acquire_u32(p)
#  define RING_STORE(p, v) gptps_hal_store_release_u32((p), (v))
#elif defined(__GNUC__)
#  define RING_LOAD(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#  define RING_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#else
#  include <intrin.h>
/* long is 32 bits on every Windows target, so the cast is to the same width. */
#  define RING_LOAD(p)     ((uint32_t)_InterlockedCompareExchange((volatile long *)(p), 0, 0))
#  define RING_STORE(p, v) ((void)_InterlockedExchange((volatile long *)(p), (long)(v)))
#endif

#define RING_MAX_CAP   (1u << 30)
#define RING_KNOWN     (GPTPS_RING_PRIORITY | GPTPS_RING_TAG)

/* One record. tag first, so the 64-bit field is aligned wherever the slot is. */
typedef struct ring_rec {
    uint64_t      tag;
    int32_t       priority;
    uint16_t      task;
    uint8_t       flags;
    uint8_t       len;
    unsigned char payload[GPTPS_RING_PAYLOAD];
} ring_rec;

/* Written only by the lane's producer. */
typedef struct ring_prod {
    uint32_t tail;       /* records ever stored */
    uint32_t dropped;    /* pushes refused: lane full */
    uint32_t invalid;    /* pushes refused: bad arguments */
} ring_prod;

/* Written only by the consumer. The seen_* fields remember the producer's counters
 * as last folded, so the 64-bit sums grow by the 32-bit difference - right across
 * the producer's wrap. */
typedef struct ring_cons {
    uint32_t head;       /* records ever taken (submitted or rejected) */
    uint32_t seen_tail;
    uint32_t seen_drop;
    uint32_t seen_inv;
    uint64_t pushed;
    uint64_t dropped;
    uint64_t invalid;
} ring_cons;

struct gptps_ring {
    uint32_t            lanes;
    uint32_t            cap;
    uint32_t            mask;
    uint32_t            payload_max;   /* GPTPS_RING_PAYLOAD as this file was built */
    uint32_t            task_count;
    uint32_t            next_lane;     /* consumer: where the next drain starts */
    const char *const  *tasks;
    void              (*on_reject)(void *user, const gptps_ring_msg *m, gptps_status why);
    void              (*notify)(void *user, uint32_t lane);
    void               *user;
    unsigned char      *base;          /* lane 0 */
    size_t              stride;        /* bytes per lane */
    size_t              cons_off;      /* ring_cons within a lane */
    size_t              slots_off;     /* slot 0 within a lane */
    uint64_t            submitted;     /* consumer */
    uint64_t            rejected;      /* consumer */
    int                 heap;          /* made by gptps_ring_create */
};

static size_t round8(size_t n) { return (n + 7u) & ~(size_t)7u; }

/* The lane layout. The consumer's line starts a full GPTPS_RING_CACHELINE past the
 * END of the producer's fields, not at the next multiple of it: the block is only
 * guaranteed 8-byte alignment, so "the next multiple" could still share a line. */
static void lane_layout(size_t *cons_off, size_t *slots_off)
{
    *cons_off  = round8(sizeof(ring_prod) + GPTPS_RING_CACHELINE);
    *slots_off = round8(*cons_off + sizeof(ring_cons) + GPTPS_RING_CACHELINE);
}

/* 0 for an invalid config; else the capacity it asks for, as a power of two. */
static uint32_t cfg_cap(const gptps_ring_config *cfg)
{
    uint32_t want, cap = 1;
    if (!cfg || cfg->struct_size < sizeof(gptps_ring_config)) return 0;
    if (!cfg->tasks || cfg->task_count == 0 || cfg->task_count > 65535u) return 0;
    want = cfg->capacity ? cfg->capacity : 64u;
    if (want > RING_MAX_CAP) return 0;
    while (cap < want) cap <<= 1;
    return cap;
}

/* Bytes for the whole block, or 0 if it does not fit a size_t. */
static size_t ring_size(const gptps_ring_config *cfg, uint32_t cap, size_t *stride_out)
{
    size_t cons_off, slots_off, slots, stride, head, lanes;
    lanes = cfg->lanes ? cfg->lanes : 1u;
    lane_layout(&cons_off, &slots_off);
    if ((size_t)cap > ((size_t)-1 - slots_off) / sizeof(ring_rec)) return 0;
    slots  = (size_t)cap * sizeof(ring_rec);
    stride = round8(slots_off + slots);
    head   = round8(sizeof(gptps_ring) + GPTPS_RING_CACHELINE);
    if (lanes > ((size_t)-1 - head) / stride) return 0;
    if (stride_out) *stride_out = stride;
    return head + lanes * stride;
}

size_t gptps_ring_bytes(const gptps_ring_config *cfg)
{
    uint32_t cap = cfg_cap(cfg);
    size_t i;
    if (!cap) return 0;
    for (i = 0; i < cfg->task_count; ++i) if (!cfg->tasks[i]) return 0;
    return ring_size(cfg, cap, NULL);
}

static ring_prod *lane_prod(const gptps_ring *r, uint32_t lane)
{ return (ring_prod *)(void *)(r->base + (size_t)lane * r->stride); }
static ring_cons *lane_cons(const gptps_ring *r, uint32_t lane)
{ return (ring_cons *)(void *)(r->base + (size_t)lane * r->stride + r->cons_off); }
static ring_rec  *lane_slot(const gptps_ring *r, uint32_t lane, uint32_t idx)
{ return (ring_rec *)(void *)(r->base + (size_t)lane * r->stride + r->slots_off + (size_t)(idx & r->mask) * sizeof(ring_rec)); }

gptps_status gptps_ring_init(void *mem, size_t len, const gptps_ring_config *cfg,
                             gptps_ring **out)
{
    gptps_ring *r;
    size_t need, stride = 0;
    uint32_t cap;
    if (out) *out = NULL;
    if (!mem || !out) return GPTPS_E_INVAL;
    need = gptps_ring_bytes(cfg);
    if (!need || len < need) return GPTPS_E_INVAL;
    /* The block holds uint64_t counters and tags: a misaligned one is a bus fault on
     * the very targets this add-on is for, so it is refused rather than used. */
    if (((uintptr_t)mem & 7u) != 0) return GPTPS_E_INVAL;
    cap = cfg_cap(cfg);
    (void)ring_size(cfg, cap, &stride);

    /* Zeroed once, here: every index and counter starts at 0, and nothing on the
     * push or drain path ever has to initialize a slot. */
    memset(mem, 0, need);
    r = (gptps_ring *)mem;
    r->lanes       = cfg->lanes ? cfg->lanes : 1u;
    r->cap         = cap;
    r->mask        = cap - 1u;
    r->payload_max = GPTPS_RING_PAYLOAD;
    r->task_count  = cfg->task_count;
    r->tasks       = cfg->tasks;
    r->on_reject   = cfg->on_reject;
    r->notify      = cfg->notify;
    r->user        = cfg->user;
    r->base        = (unsigned char *)mem + round8(sizeof(gptps_ring) + GPTPS_RING_CACHELINE);
    r->stride      = stride;
    lane_layout(&r->cons_off, &r->slots_off);
    *out = r;
    return GPTPS_OK;
}

#ifndef GPTPS_RING_NO_HEAP
gptps_status gptps_ring_create(const gptps_ring_config *cfg, gptps_ring **out)
{
    size_t need = gptps_ring_bytes(cfg);
    void *mem;
    gptps_status st;
    if (out) *out = NULL;
    if (!out || !need) return GPTPS_E_INVAL;
    mem = malloc(need);   /* malloc's alignment covers uint64_t */
    if (!mem) return GPTPS_E_NOMEM;
    st = gptps_ring_init(mem, need, cfg, out);
    if (st != GPTPS_OK) { free(mem); return st; }
    (*out)->heap = 1;
    return GPTPS_OK;
}

void gptps_ring_destroy(gptps_ring *r)
{
    /* A ring laid out by gptps_ring_init lives in the host's memory: not ours to free. */
    if (r && r->heap) free(r);
}
#endif

/* --- producer ------------------------------------------------------------- */

gptps_status gptps_ring_push_ex(gptps_ring *r, uint32_t lane, uint16_t task,
                                const void *payload, size_t len,
                                unsigned flags, int32_t priority, uint64_t tag)
{
    ring_prod *p;
    ring_rec  *rec;
    uint32_t   t, h;
    if (!r || lane >= r->lanes) return GPTPS_E_INVAL;
    p = lane_prod(r, lane);
    if (task >= r->task_count || len > r->payload_max || (len && !payload)
        || (flags & ~RING_KNOWN) != 0) {
        RING_STORE(&p->invalid, p->invalid + 1u);
        return GPTPS_E_INVAL;
    }
    t = p->tail;
    h = RING_LOAD(&lane_cons(r, lane)->head);
    if ((uint32_t)(t - h) >= r->cap) {
        /* Full. Waiting for room is what an interrupt cannot do, so the record is
         * dropped - the newest, not the oldest: the oldest belongs to the consumer
         * now, and taking a slot back would need the read-modify-write this ring is
         * built to do without. */
        RING_STORE(&p->dropped, p->dropped + 1u);
        return GPTPS_E_FULL;
    }
    rec = lane_slot(r, lane, t);
    rec->tag      = (flags & GPTPS_RING_TAG) ? tag : 0u;
    rec->priority = (flags & GPTPS_RING_PRIORITY) ? priority : 0;
    rec->task     = task;
    rec->flags    = (uint8_t)flags;
    rec->len      = (uint8_t)len;
    if (len) memcpy(rec->payload, payload, len);
    RING_STORE(&p->tail, t + 1u);              /* publishes the record */
    if (r->notify) r->notify(r->user, lane);
    return GPTPS_OK;
}

gptps_status gptps_ring_push(gptps_ring *r, uint32_t lane, uint16_t task,
                             const void *payload, size_t len)
{
    return gptps_ring_push_ex(r, lane, task, payload, len, 0u, 0, 0u);
}

/* --- consumer ------------------------------------------------------------- */

static void fold(gptps_ring *r)
{
    uint32_t i, v;
    for (i = 0; i < r->lanes; ++i) {
        ring_prod *p = lane_prod(r, i);
        ring_cons *c = lane_cons(r, i);
        v = RING_LOAD(&p->tail);    c->pushed  += (uint32_t)(v - c->seen_tail); c->seen_tail = v;
        v = RING_LOAD(&p->dropped); c->dropped += (uint32_t)(v - c->seen_drop); c->seen_drop = v;
        v = RING_LOAD(&p->invalid); c->invalid += (uint32_t)(v - c->seen_inv);  c->seen_inv  = v;
    }
}

/* The refusals that may pass by themselves, so the record waits in its lane. */
static int transient(gptps_status st)
{
    return st == GPTPS_E_FULL || st == GPTPS_E_NOMEM || st == GPTPS_E_SHUTDOWN || st == GPTPS_E_BUSY;
}

gptps_status gptps_ring_consume(gptps_ring *r, gptps_ring_sink sink, void *user,
                                size_t max, size_t *out_n)
{
    gptps_status rc = GPTPS_OK, st;
    gptps_ring_msg m;
    uint32_t k, lane, start, h, t;
    size_t n = 0;
    if (out_n) *out_n = 0;
    if (!r || !sink) return GPTPS_E_INVAL;
    start = r->next_lane;
    for (k = 0; k < r->lanes; ++k) {
        ring_cons *c;
        lane = (start + k) % r->lanes;
        c = lane_cons(r, lane);
        /* One look at the tail per lane per call: a producer pushing as fast as this
         * drains cannot keep one call going for ever. */
        t = RING_LOAD(&lane_prod(r, lane)->tail);
        h = c->head;
        while (h != t) {
            const ring_rec *rec;
            if (max && n >= max) goto done;
            rec = lane_slot(r, lane, h);
            m.lane     = lane;
            m.task     = rec->task;
            m.flags    = rec->flags;
            m.priority = rec->priority;
            m.tag      = rec->tag;
            m.payload  = rec->payload;
            m.len      = rec->len;
            st = sink(user, &m);
            if (st == GPTPS_OK) {
                ++r->submitted; ++n;
            } else if (transient(st)) {
                /* Left at the head of its lane for the next drain. A stopping engine
                 * refuses every lane alike, so there is no point asking the rest. */
                if (rc == GPTPS_OK) rc = st;
                if (st == GPTPS_E_SHUTDOWN) goto done;
                break;
            } else {
                ++r->rejected;
                if (r->on_reject) r->on_reject(r->user, &m, st);
            }
            ++h;
            RING_STORE(&c->head, h);           /* the slot may be overwritten from here */
        }
    }
done:
    /* Rotate the starting lane even after a partial drain, so a `max` smaller than
     * the traffic still serves every lane in turn. */
    r->next_lane = (start + 1u) % r->lanes;
    fold(r);
    if (out_n) *out_n = n;
    return rc;
}

typedef struct { gptps_ring *r; gptps *e; } drain_ctx;

static gptps_status submit_sink(void *user, const gptps_ring_msg *m)
{
    drain_ctx *d = (drain_ctx *)user;
    gptps_submit_ext x;
    gptps_handle h;
    memset(&x, 0, sizeof x);
    x.base.struct_size = sizeof x;
    if (m->flags & GPTPS_RING_PRIORITY) { x.base.flags |= GPTPS_SUBMIT_PRIORITY; x.base.priority = m->priority; }
    if (m->flags & GPTPS_RING_TAG)      { x.base.flags |= GPTPS_SUBMIT_TAG;      x.tag = m->tag; }
    return gptps_submit_ex(d->e, d->r->tasks[m->task], m->payload, m->len, &x.base, &h);
}

gptps_status gptps_ring_drain(gptps_ring *r, gptps *e, size_t max, size_t *out_n)
{
    drain_ctx d;
    if (out_n) *out_n = 0;
    if (!r || !e) return GPTPS_E_INVAL;
    d.r = r; d.e = e;
    return gptps_ring_consume(r, submit_sink, &d, max, out_n);
}

size_t gptps_ring_pending(const gptps_ring *r)
{
    size_t n = 0;
    uint32_t i;
    if (!r) return 0;
    for (i = 0; i < r->lanes; ++i) {
        /* head first: read the other way round, a drain between the two loads could
         * make head pass the tail already read, and the difference wrap to ~4e9. */
        uint32_t h = RING_LOAD(&lane_cons(r, i)->head);
        uint32_t t = RING_LOAD(&lane_prod(r, i)->tail);
        n += (size_t)(uint32_t)(t - h);
    }
    return n;
}

gptps_status gptps_ring_get_stats(gptps_ring *r, gptps_ring_stats *out)
{
    uint32_t i;
    if (!r || !out || out->struct_size < sizeof(gptps_ring_stats)) return GPTPS_E_INVAL;
    fold(r);
    out->pushed = out->dropped = out->invalid = out->queued = 0;
    for (i = 0; i < r->lanes; ++i) {
        ring_cons *c = lane_cons(r, i);
        out->pushed  += c->pushed;
        out->dropped += c->dropped;
        out->invalid += c->invalid;
        out->queued  += (uint32_t)(c->seen_tail - c->head);
    }
    out->submitted = r->submitted;
    out->rejected  = r->rejected;
    return GPTPS_OK;
}

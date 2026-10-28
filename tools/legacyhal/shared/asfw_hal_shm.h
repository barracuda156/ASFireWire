/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfw_hal_shm.h -- the shared-memory data plane between asfwaudiod (the
 * streaming daemon) and the per-OS CoreAudio HAL shims (BUILD_PLAN.md "M2.8
 * plan", decisions 6-8). One segment, owned by the daemon, handed to shims
 * as a Mach memory-entry send right over the control port (asfw_hal_proto.h).
 *
 * Written as C99 on purpose: the 10.6 shim is built with the system
 * toolchain (gcc 4.2) and loads into every audio client process, the 10.15
 * shim loads into coreaudiod, the daemon is C++23 -- all three include this
 * header unchanged. Rules that make the layout arch-invariant across a
 * ppc/ppc64 client pair of one daemon (and across x86_64):
 *
 *   - every field is a uint32_t; 64-bit values and doubles are split into
 *     lo/hi words (Darwin ppc32's "power" alignment would otherwise place
 *     64-bit members differently from ppc64/x86_64). Layout is pinned by
 *     the offset assertions at the bottom of this file.
 *   - no atomics beyond 32-bit loads/stores; the anchor is published under a
 *     seqlock (asfw_hal_anchor_*), with full barriers (__sync_synchronize,
 *     available on gcc 4.2, clang and gcc 16) -- PPC needs real sync/lwsync,
 *     a compiler barrier is not enough there.
 *   - rings are power-of-two frame counts indexed by sample time
 *     (frame & (ring_frames - 1)), decoupled from wire-ring geometry.
 *
 * Sample convention on both rings: 24-bit signed PCM right-justified in
 * int32 (-8388608..8388607), interleaved by frame -- the ISampleSource seam
 * (tools/legacyaudio/sample_source.hpp). Shims convert Float32 at the edge.
 *
 * Sample-time domain (decision 6, "pull clock"): sample S of the OUTPUT ring
 * is the frame the daemon's encoder pulls at host time H(S) given by the
 * anchor map, which is lead = (TX ring lap + transfer delay) BEFORE the
 * device plays it; out_latency reports that lead. The HAL writes frame S
 * at least out_safety frames before H(S). The INPUT ring is written by the
 * daemon at index (S(now) + in_lead) for the frame the device just sent;
 * the HAL reads frame S after H(S) - in_safety. Both rings must therefore
 * hold more than (io buffer + safety + lead) frames.
 */

#ifndef ASFW_HAL_SHM_H
#define ASFW_HAL_SHM_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASFW_HAL_SHM_MAGIC   0x41534657u /* 'ASFW' */
#define ASFW_HAL_SHM_VERSION 1u

/* Control-page byte layout (one 4 KiB page): control block at 0, anchor at
 * ASFW_HAL_ANCHOR_OFFSET (its own cache line), rings follow page-aligned at
 * the offsets the control block publishes. */
#define ASFW_HAL_PAGE_BYTES     4096u
#define ASFW_HAL_ANCHOR_OFFSET  1024u
#define ASFW_HAL_NAME_WORDS     16u /* 64-byte NUL-terminated UTF-8 */

/* Daemon state as the shims see it. */
enum {
    ASFW_HAL_STATE_NO_DEVICE     = 0, /* daemon up, no DICE audio candidate on the bus */
    ASFW_HAL_STATE_BRINGING_UP   = 1,
    ASFW_HAL_STATE_STREAMING     = 2, /* device enabled, anchors live */
    ASFW_HAL_STATE_RECOVERING    = 3, /* bus reset / unplug: waiting + re-arming */
    ASFW_HAL_STATE_RECONFIGURING = 4, /* rate change in progress */
    ASFW_HAL_STATE_STOPPED       = 5  /* session ended (daemon exiting or failed) */
};

/* rate_caps bit positions (the DICE rate table order, DICETypes.hpp
 * kDiceRateTable; 32 kHz has no isoch geometry in this stack and is never
 * published). */
enum {
    ASFW_HAL_RATE_32000  = 1u << 0,
    ASFW_HAL_RATE_44100  = 1u << 1,
    ASFW_HAL_RATE_48000  = 1u << 2,
    ASFW_HAL_RATE_88200  = 1u << 3,
    ASFW_HAL_RATE_96000  = 1u << 4,
    ASFW_HAL_RATE_176400 = 1u << 5,
    ASFW_HAL_RATE_192000 = 1u << 6
};

/* control flags */
enum {
    ASFW_HAL_FLAG_CAPTURE = 1u << 0 /* the input ring is being filled */
};

/* The clock anchor: a linear map sample time -> host time (mach_absolute_time
 * units), republished by the daemon every monitor iteration. seqlock'd:
 * readers retry while seq is odd or changed. `epoch` is the HAL seed: it
 * increments whenever the time line is new (segment start, recovery, rate
 * change, daemon restart) and the host must resynchronize. */
struct asfw_hal_anchor {
    uint32_t seq;          /* 0  even = stable */
    uint32_t epoch;        /* 1 */
    uint32_t valid;        /* 2  0 until a real map exists for this epoch */
    uint32_t rate_hz;      /* 3  nominal rate the map belongs to */
    uint32_t sample_lo;    /* 4  int64 S0 (frames) */
    uint32_t sample_hi;    /* 5 */
    uint32_t host_lo;      /* 6  uint64 H0 = mach_absolute_time at S0 */
    uint32_t host_hi;      /* 7 */
    uint32_t htpf_lo;      /* 8  double host ticks per frame (IEEE 754 bits) */
    uint32_t htpf_hi;      /* 9 */
    uint32_t published_lo; /* 10 uint64 mach_absolute_time of this publication */
    uint32_t published_hi; /* 11 */
    uint32_t ppm_x1000;    /* 12 int32: measured (device - nominal) rate, 1e-9 units */
    uint32_t reserved[3];  /* 13..15 */
};

/* Counters the daemon maintains (racy 32-bit reads; wrap-safe deltas). */
struct asfw_hal_counters {
    uint32_t underrun_frames;  /* output frames pulled while a client had IO running but had not written them */
    uint32_t late_writes;      /* shim writes behind the pull cursor (shim-maintained) */
    uint32_t recoveries;
    uint32_t reconfigures;
    uint32_t replay_flips;     /* slot reshapes applied (decision 3) */
    uint32_t replay_late;      /* reshapes that missed the DMA (one wrong-length packet each) */
    uint32_t replay_fallback;  /* cycles planned from the ideal machine because the cache ran dry */
    uint32_t ir_packets;
    uint32_t ir_bad;
    uint32_t dll_resets;       /* clock DLL re-anchors (discontinuities) */
    uint32_t rt_overruns;
    uint32_t tx_refills;
    uint32_t io_starts;
    uint32_t reserved[3];
};

struct asfw_hal_control {
    uint32_t magic;            /* 0 */
    uint32_t version;          /* 1 */
    uint32_t total_bytes;      /* 2  whole segment, incl. rings */
    uint32_t daemon_epoch;     /* 3  per daemon instance (changes on restart) */
    uint32_t state;            /* 4  ASFW_HAL_STATE_* */
    uint32_t nominal_rate;     /* 5  current PCM rate (Hz) */
    uint32_t rate_caps;        /* 6  ASFW_HAL_RATE_* bitmask the device supports */
    uint32_t flags;            /* 7  ASFW_HAL_FLAG_* */
    uint32_t out_channels;     /* 8  host -> device PCM channels (0 = none yet) */
    uint32_t in_channels;      /* 9  device -> host PCM channels */
    uint32_t ring_frames;      /* 10 power of two, both rings */
    uint32_t zero_ts_period;   /* 11 frames between HAL zero timestamps */
    uint32_t out_safety;       /* 12 frames (kAudioDevicePropertySafetyOffset, output) */
    uint32_t in_safety;        /* 13 */
    uint32_t out_latency;      /* 14 frames (kAudioDevicePropertyLatency, output) */
    uint32_t in_latency;       /* 15 */
    uint32_t out_ring_offset;  /* 16 bytes from segment base */
    uint32_t in_ring_offset;   /* 17 */
    uint32_t io_active;        /* 18 1 while a client holds IO running */
    uint32_t io_generation;    /* 19 increments on every StartIO */
    uint32_t pull_lo;          /* 20 int64: the daemon's current output pull cursor (racy) */
    uint32_t pull_hi;          /* 21 */
    uint32_t heartbeat;        /* 22 increments every daemon monitor iteration */
    uint32_t guid_lo;          /* 23 */
    uint32_t guid_hi;          /* 24 */
    uint32_t client_write_lo;  /* 25 int64: the IO client's output write cursor (next
                                     sample time it will write), shim-maintained, racy */
    uint32_t client_write_hi;  /* 26 */
    uint32_t client_late;      /* 27 shim-maintained: writes dropped for being behind the pull */
    uint32_t reserved0[4];     /* 28..31 */
    uint32_t nickname[ASFW_HAL_NAME_WORDS]; /* 32..47  DICE nickname */
    uint32_t vendor[ASFW_HAL_NAME_WORDS];   /* 48..63  Config ROM vendor text */
    uint32_t model[ASFW_HAL_NAME_WORDS];    /* 64..79  Config ROM model text */
    struct asfw_hal_counters counters;      /* 80..95 */
    uint32_t reserved1[160];                /* 96..255 (1024 bytes total) */
    struct asfw_hal_anchor anchor;          /* 256..271 at byte 1024 */
};

/* ---- word packing helpers (no 64-bit loads cross the seqlock) ---- */

static inline uint64_t asfw_hal_u64(uint32_t lo, uint32_t hi) {
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void asfw_hal_split_u64(uint64_t v, uint32_t* lo, uint32_t* hi) {
    *lo = (uint32_t)(v & 0xFFFFFFFFu);
    *hi = (uint32_t)(v >> 32);
}

static inline double asfw_hal_double(uint32_t lo, uint32_t hi) {
    uint64_t bits = asfw_hal_u64(lo, hi);
    double d;
    memcpy(&d, &bits, sizeof(d));
    return d;
}

static inline void asfw_hal_split_double(double d, uint32_t* lo, uint32_t* hi) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    asfw_hal_split_u64(bits, lo, hi);
}

/* Full memory barrier. gcc 4.2 (10.6 system toolchain), clang and gcc 16
 * all provide __sync_synchronize; on PPC it is `sync`, on x86 `mfence`. */
static inline void asfw_hal_barrier(void) { __sync_synchronize(); }

/* ---- the anchor seqlock ---- */

struct asfw_hal_anchor_view {
    uint32_t epoch;
    uint32_t valid;
    uint32_t rate_hz;
    int64_t sample;      /* S0 */
    uint64_t host;       /* H0 */
    double htpf;         /* host ticks per frame */
    uint64_t published;
    int32_t ppm_x1000;
};

/* Reader: returns 1 with a consistent snapshot, 0 if the writer kept the
 * anchor busy for every retry (never spins unbounded on an RT thread). */
static inline int asfw_hal_anchor_read(const volatile struct asfw_hal_anchor* a,
                                       struct asfw_hal_anchor_view* out) {
    int tries;
    for (tries = 0; tries < 32; ++tries) {
        uint32_t s1 = a->seq;
        uint32_t s2;
        uint32_t sample_lo, sample_hi, host_lo, host_hi, htpf_lo, htpf_hi, pub_lo, pub_hi;
        asfw_hal_barrier();
        if ((s1 & 1u) != 0) {
            continue;
        }
        out->epoch = a->epoch;
        out->valid = a->valid;
        out->rate_hz = a->rate_hz;
        sample_lo = a->sample_lo;
        sample_hi = a->sample_hi;
        host_lo = a->host_lo;
        host_hi = a->host_hi;
        htpf_lo = a->htpf_lo;
        htpf_hi = a->htpf_hi;
        pub_lo = a->published_lo;
        pub_hi = a->published_hi;
        out->ppm_x1000 = (int32_t)a->ppm_x1000;
        asfw_hal_barrier();
        s2 = a->seq;
        if (s1 == s2) {
            out->sample = (int64_t)asfw_hal_u64(sample_lo, sample_hi);
            out->host = asfw_hal_u64(host_lo, host_hi);
            out->htpf = asfw_hal_double(htpf_lo, htpf_hi);
            out->published = asfw_hal_u64(pub_lo, pub_hi);
            return 1;
        }
    }
    return 0;
}

/* Writer (single writer: the daemon's run-loop thread). */
static inline void asfw_hal_anchor_write(volatile struct asfw_hal_anchor* a,
                                         const struct asfw_hal_anchor_view* in) {
    uint32_t lo, hi;
    a->seq = a->seq + 1u; /* odd: busy */
    asfw_hal_barrier();
    a->epoch = in->epoch;
    a->valid = in->valid;
    a->rate_hz = in->rate_hz;
    asfw_hal_split_u64((uint64_t)in->sample, &lo, &hi);
    a->sample_lo = lo;
    a->sample_hi = hi;
    asfw_hal_split_u64(in->host, &lo, &hi);
    a->host_lo = lo;
    a->host_hi = hi;
    asfw_hal_split_double(in->htpf, &lo, &hi);
    a->htpf_lo = lo;
    a->htpf_hi = hi;
    asfw_hal_split_u64(in->published, &lo, &hi);
    a->published_lo = lo;
    a->published_hi = hi;
    a->ppm_x1000 = (uint32_t)in->ppm_x1000;
    asfw_hal_barrier();
    a->seq = a->seq + 1u; /* even: stable */
}

/* Map a sample time to host time through the anchor (double math; the
 * result is rounded to the nearest host tick). */
static inline uint64_t asfw_hal_host_for_sample(const struct asfw_hal_anchor_view* v,
                                                int64_t sample) {
    /* Differences in double, the 64-bit base in integers: a full
     * mach_absolute_time does not survive a double round trip exactly. */
    double delta = (double)(sample - v->sample) * v->htpf;
    if (delta >= 0.0) {
        return v->host + (uint64_t)(delta + 0.5);
    } else {
        uint64_t back = (uint64_t)(-delta + 0.5);
        return back > v->host ? 0 : v->host - back;
    }
}

/* Map a host time to a (fractional) sample time through the anchor. */
static inline double asfw_hal_sample_for_host(const struct asfw_hal_anchor_view* v,
                                              uint64_t host) {
    double dh = (double)(int64_t)(host - v->host);
    return (double)v->sample + dh / v->htpf;
}

/* ---- ring addressing ---- */

static inline uint32_t asfw_hal_ring_index(uint32_t ring_frames, int64_t sample) {
    return (uint32_t)((uint64_t)sample & (uint64_t)(ring_frames - 1u));
}

static inline int32_t* asfw_hal_out_ring(void* base, const volatile struct asfw_hal_control* c) {
    return (int32_t*)((char*)base + c->out_ring_offset);
}

static inline int32_t* asfw_hal_in_ring(void* base, const volatile struct asfw_hal_control* c) {
    return (int32_t*)((char*)base + c->in_ring_offset);
}

/* Bytes a segment needs for the given geometry (control page + two rings,
 * each page-aligned). */
static inline uint32_t asfw_hal_segment_bytes(uint32_t ring_frames, uint32_t out_channels,
                                              uint32_t in_channels) {
    uint32_t out_bytes = ring_frames * out_channels * 4u;
    uint32_t in_bytes = ring_frames * in_channels * 4u;
    uint32_t round = ASFW_HAL_PAGE_BYTES - 1u;
    out_bytes = (out_bytes + round) & ~round;
    in_bytes = (in_bytes + round) & ~round;
    return ASFW_HAL_PAGE_BYTES + out_bytes + in_bytes;
}

/* ---- layout pins ---- */

#if defined(__cplusplus) && __cplusplus >= 201103L
#define ASFW_HAL_STATIC_ASSERT(cond, name) static_assert(cond, #name)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define ASFW_HAL_STATIC_ASSERT(cond, name) _Static_assert(cond, #name)
#else
/* gcc 4.2 / C99: the negative-array-size idiom (rt_thread.cpp precedent). */
#define ASFW_HAL_STATIC_ASSERT(cond, name) typedef char asfw_hal_assert_##name[(cond) ? 1 : -1]
#endif

ASFW_HAL_STATIC_ASSERT(sizeof(struct asfw_hal_anchor) == 64, anchor_is_64_bytes);
ASFW_HAL_STATIC_ASSERT(sizeof(struct asfw_hal_counters) == 64, counters_are_64_bytes);
ASFW_HAL_STATIC_ASSERT(offsetof(struct asfw_hal_control, nickname) == 128, nickname_at_128);
ASFW_HAL_STATIC_ASSERT(offsetof(struct asfw_hal_control, counters) == 320, counters_at_320);
ASFW_HAL_STATIC_ASSERT(offsetof(struct asfw_hal_control, anchor) == ASFW_HAL_ANCHOR_OFFSET,
                       anchor_at_1024);
ASFW_HAL_STATIC_ASSERT(sizeof(struct asfw_hal_control) == 1088, control_is_1088_bytes);
ASFW_HAL_STATIC_ASSERT(sizeof(struct asfw_hal_control) <= ASFW_HAL_PAGE_BYTES, control_fits_a_page);

#ifdef __cplusplus
}
#endif

#endif /* ASFW_HAL_SHM_H */

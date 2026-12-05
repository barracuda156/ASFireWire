/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfw_hal_client.c -- see asfw_hal_client.h.
 */

#include "asfw_hal_client.h"

#include "../shared/asfw_hal_proto.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <math.h>

struct asfw_hal_client {
    char service[128];
    uint32_t kind;
    pthread_mutex_t lock;
    mach_port_t session_port; /* receive right: our identity (dead-name watch) */
    mach_port_t reply_port;   /* receive right for replies */
    mach_port_t service_port; /* send right from bootstrap_look_up */
    mach_port_t entry_port;   /* the segment's memory entry */
    void* base;
    uint32_t bytes;
    int attached;
    uint32_t daemon_epoch;
    double host_per_second;
};

static const uint32_t kStaleAnchorSeconds = 2;

/* ---------------------------------------------------------------- helpers */

static double timebase_host_per_second(void) {
    mach_timebase_info_data_t tb;
    memset(&tb, 0, sizeof(tb));
    if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer == 0) {
        return 1e9;
    }
    return 1e9 * (double)tb.denom / (double)tb.numer;
}

static void unmap_segment(asfw_hal_client_t* c) {
    if (c->base != NULL) {
        (void)vm_deallocate(mach_task_self(), (vm_address_t)c->base, c->bytes);
        c->base = NULL;
        c->bytes = 0;
    }
    if (c->entry_port != MACH_PORT_NULL) {
        (void)mach_port_deallocate(mach_task_self(), c->entry_port);
        c->entry_port = MACH_PORT_NULL;
    }
    if (c->service_port != MACH_PORT_NULL) {
        (void)mach_port_deallocate(mach_task_self(), c->service_port);
        c->service_port = MACH_PORT_NULL;
    }
    c->attached = 0;
}

/* One request/reply round trip on the reply port. `buf` holds the request
 * on entry (header filled by the caller except bits/size/ports) and the
 * reply on success. Returns KERN_SUCCESS or the mach_msg error. */
static kern_return_t round_trip(asfw_hal_client_t* c, asfw_hal_rcv_buf_t* buf,
                                mach_msg_size_t send_size, int complex, uint32_t timeout_ms) {
    mach_msg_header_t* head = &buf->simple.head;
    head->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    if (complex) {
        head->msgh_bits |= MACH_MSGH_BITS_COMPLEX;
    }
    head->msgh_size = send_size;
    head->msgh_remote_port = c->service_port;
    head->msgh_local_port = c->reply_port;
    return mach_msg(head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, send_size,
                    (mach_msg_size_t)sizeof(*buf), c->reply_port, timeout_ms, MACH_PORT_NULL);
}

static void fill_request_words(asfw_hal_client_t* c, uint32_t* words, uint32_t arg) {
    memset(words, 0, ASFW_HAL_MSG_WORDS * sizeof(uint32_t));
    words[0] = ASFW_HAL_PROTO_VERSION;
    words[1] = (uint32_t)getpid();
    words[2] = c->kind;
    words[3] = arg;
}

/* A simple (portless) request. Returns the daemon's status word, or a
 * negative kern_return_t-ish value when the transport failed. */
static int simple_request(asfw_hal_client_t* c, int op, uint32_t arg, uint32_t timeout_ms) {
    asfw_hal_rcv_buf_t buf;
    kern_return_t kr;
    memset(&buf, 0, sizeof(buf));
    buf.simple.head.msgh_id = op;
    fill_request_words(c, buf.simple.words, arg);
    kr = round_trip(c, &buf, (mach_msg_size_t)sizeof(asfw_hal_msg_t), 0, timeout_ms);
    if (kr != KERN_SUCCESS) {
        if (kr == MACH_SEND_INVALID_DEST) {
            unmap_segment(c); /* the daemon is gone; re-attach later */
        }
        return -(int)kr;
    }
    if (buf.simple.head.msgh_id != op + ASFW_HAL_REPLY_ID_OFFSET) {
        return ASFW_HAL_ERR_INTERNAL;
    }
    return (int)buf.simple.words[0];
}

/* ------------------------------------------------------------- lifecycle */

asfw_hal_client_t* asfw_hal_client_create(const char* service_name, uint32_t kind) {
    asfw_hal_client_t* c = (asfw_hal_client_t*)calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    strncpy(c->service, service_name != NULL ? service_name : ASFW_HAL_SERVICE_NAME,
            sizeof(c->service) - 1);
    c->kind = kind;
    pthread_mutex_init(&c->lock, NULL);
    c->host_per_second = timebase_host_per_second();
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &c->session_port) !=
            KERN_SUCCESS ||
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &c->reply_port) !=
            KERN_SUCCESS) {
        asfw_hal_client_destroy(c);
        return NULL;
    }
    return c;
}

void asfw_hal_client_destroy(asfw_hal_client_t* c) {
    if (c == NULL) {
        return;
    }
    (void)asfw_hal_client_detach(c);
    if (c->session_port != MACH_PORT_NULL) {
        (void)mach_port_mod_refs(mach_task_self(), c->session_port, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    if (c->reply_port != MACH_PORT_NULL) {
        (void)mach_port_mod_refs(mach_task_self(), c->reply_port, MACH_PORT_RIGHT_RECEIVE, -1);
    }
    pthread_mutex_destroy(&c->lock);
    free(c);
}

static int attach_locked(asfw_hal_client_t* c) {
    kern_return_t kr;
    asfw_hal_rcv_buf_t buf;
    mach_vm_address_t address = 0;
    const volatile struct asfw_hal_control* ctl;

    if (c->attached) {
        return ASFW_HAL_OK;
    }
    unmap_segment(c);
    kr = bootstrap_look_up(bootstrap_port, c->service, &c->service_port);
    if (kr != KERN_SUCCESS) {
        c->service_port = MACH_PORT_NULL;
        return -(int)kr;
    }

    memset(&buf, 0, sizeof(buf));
    buf.with_port.head.msgh_id = ASFW_HAL_OP_ATTACH;
    buf.with_port.body.msgh_descriptor_count = 1;
    buf.with_port.port.name = c->session_port;
    buf.with_port.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
    buf.with_port.port.type = MACH_MSG_PORT_DESCRIPTOR;
    fill_request_words(c, buf.with_port.words, 0);
    kr = round_trip(c, &buf, (mach_msg_size_t)sizeof(asfw_hal_port_msg_t), 1,
                    ASFW_HAL_TIMEOUT_MS);
    if (kr != KERN_SUCCESS) {
        unmap_segment(c);
        return -(int)kr;
    }
    if (buf.with_port.head.msgh_id != ASFW_HAL_OP_ATTACH + ASFW_HAL_REPLY_ID_OFFSET ||
        (buf.with_port.head.msgh_bits & MACH_MSGH_BITS_COMPLEX) == 0 ||
        buf.with_port.body.msgh_descriptor_count != 1) {
        mach_msg_destroy(&buf.with_port.head);
        unmap_segment(c);
        return ASFW_HAL_ERR_INTERNAL;
    }
    if (buf.with_port.words[0] != ASFW_HAL_OK) {
        mach_msg_destroy(&buf.with_port.head);
        unmap_segment(c);
        return (int)buf.with_port.words[0];
    }
    c->entry_port = buf.with_port.port.name;
    c->bytes = buf.with_port.words[1];
    c->daemon_epoch = buf.with_port.words[2];
    if (c->entry_port == MACH_PORT_NULL || c->bytes < ASFW_HAL_PAGE_BYTES) {
        unmap_segment(c);
        return ASFW_HAL_ERR_INTERNAL;
    }
    kr = mach_vm_map(mach_task_self(), &address, c->bytes, 0, VM_FLAGS_ANYWHERE, c->entry_port, 0,
                     FALSE, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE,
                     VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        unmap_segment(c);
        return -(int)kr;
    }
    c->base = (void*)(uintptr_t)address;
    ctl = (const volatile struct asfw_hal_control*)c->base;
    if (ctl->magic != ASFW_HAL_SHM_MAGIC || ctl->version != ASFW_HAL_SHM_VERSION ||
        ctl->total_bytes > c->bytes || ctl->ring_frames == 0) {
        unmap_segment(c);
        return ASFW_HAL_ERR_VERSION;
    }
    c->attached = 1;
    return ASFW_HAL_OK;
}

int asfw_hal_client_attach(asfw_hal_client_t* c) {
    int r;
    if (c == NULL) {
        return ASFW_HAL_ERR_INVALID;
    }
    pthread_mutex_lock(&c->lock);
    r = attach_locked(c);
    pthread_mutex_unlock(&c->lock);
    return r;
}

int asfw_hal_client_attached(const asfw_hal_client_t* c) { return c != NULL && c->attached; }

int asfw_hal_client_detach(asfw_hal_client_t* c) {
    if (c == NULL) {
        return ASFW_HAL_ERR_INVALID;
    }
    pthread_mutex_lock(&c->lock);
    if (c->attached) {
        (void)simple_request(c, ASFW_HAL_OP_DETACH, 0, 1000);
    }
    unmap_segment(c);
    pthread_mutex_unlock(&c->lock);
    return ASFW_HAL_OK;
}

static int request_with_attach(asfw_hal_client_t* c, int op, uint32_t arg, uint32_t timeout_ms) {
    int r;
    if (c == NULL) {
        return ASFW_HAL_ERR_INVALID;
    }
    pthread_mutex_lock(&c->lock);
    r = attach_locked(c);
    if (r == ASFW_HAL_OK) {
        r = simple_request(c, op, arg, timeout_ms);
    }
    pthread_mutex_unlock(&c->lock);
    return r;
}

int asfw_hal_client_ping(asfw_hal_client_t* c) {
    return request_with_attach(c, ASFW_HAL_OP_PING, 0, ASFW_HAL_TIMEOUT_MS);
}

int asfw_hal_client_start_io(asfw_hal_client_t* c) {
    return request_with_attach(c, ASFW_HAL_OP_START_IO, 0, ASFW_HAL_TIMEOUT_MS);
}

int asfw_hal_client_stop_io(asfw_hal_client_t* c) {
    return request_with_attach(c, ASFW_HAL_OP_STOP_IO, 0, ASFW_HAL_TIMEOUT_MS);
}

int asfw_hal_client_set_rate(asfw_hal_client_t* c, uint32_t rate_hz) {
    return request_with_attach(c, ASFW_HAL_OP_SET_RATE, rate_hz, ASFW_HAL_SET_RATE_TIMEOUT_MS);
}

/* ---------------------------------------------------------------- plane */

const volatile struct asfw_hal_control* asfw_hal_client_control(const asfw_hal_client_t* c) {
    return (c != NULL && c->attached) ? (const volatile struct asfw_hal_control*)c->base : NULL;
}

uint32_t asfw_hal_client_daemon_epoch(const asfw_hal_client_t* c) {
    return c != NULL ? c->daemon_epoch : 0;
}

uint64_t asfw_hal_client_now(void) { return mach_absolute_time(); }

double asfw_hal_client_host_per_second(const asfw_hal_client_t* c) {
    return c != NULL ? c->host_per_second : 1e9;
}

int asfw_hal_client_live_map(const asfw_hal_client_t* c, uint64_t now,
                             struct asfw_hal_anchor_view* out) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    if (ctl == NULL) {
        return 0;
    }
    if (!asfw_hal_anchor_read(&ctl->anchor, out)) {
        /* The writer was caught mid-publication for every retry: on one
         * CPU a real-time reader that preempted it can never see it
         * finish. Not a statement about the daemon. */
        return -1;
    }
    if (!out->valid || out->htpf <= 0.0) {
        return 0;
    }
    if (now > out->published &&
        (double)(now - out->published) > c->host_per_second * (double)kStaleAnchorSeconds) {
        return 0; /* the daemon stopped publishing (gone, or no device) */
    }
    return 1;
}

/* ------------------------------------------------------------ zts latch */

void asfw_hal_zts_reset(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint32_t period,
                        uint32_t rate_hz) {
    memset(z, 0, sizeof(*z));
    z->period = period != 0 ? period : 8192;
    z->rate = rate_hz != 0 ? rate_hz : 48000;
    z->host_per_second = asfw_hal_client_host_per_second(c);
    z->seed = 1;
}

void asfw_hal_zts_map(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint64_t now,
                      struct asfw_hal_anchor_view* out) {
    struct asfw_hal_anchor_view v;
    int live = asfw_hal_client_live_map(c, now, &v);
    if (live < 0 && z->last_live) {
        *out = z->live; /* publication in flight: the previous map still holds */
        return;
    }
    if (live > 0) {
        if (!z->last_live || v.epoch != z->last_epoch) {
            /* A new time line (daemon epoch bump, or back from fallback):
             * the host resynchronizes on the seed change. */
            z->seed += 1;
            z->have_latched = 0;
            z->last_epoch = v.epoch;
        }
        z->last_live = 1;
        z->live = v;
        *out = v;
        return;
    }
    if (z->last_live || !z->fallback_valid) {
        /* Free-run on the host clock at the nominal rate until the daemon
         * publishes again, continuing the sample numbering in use: from
         * the last live map, else from the latched zero time stamp. */
        memset(&z->fallback, 0, sizeof(z->fallback));
        z->fallback.valid = 1;
        z->fallback.rate_hz = z->rate;
        if (z->last_live) {
            z->fallback.sample = z->live.sample;
            z->fallback.host = z->live.host;
        } else {
            z->fallback.sample = z->have_latched ? (int64_t)z->latched_sample : 0;
            z->fallback.host = z->have_latched ? z->latched_host : now;
        }
        z->fallback.htpf = z->host_per_second / (double)z->rate;
        z->fallback_valid = 1;
        z->seed += 1;
        z->have_latched = 0;
    }
    z->last_live = 0;
    *out = z->fallback;
}

void asfw_hal_zts_get(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint64_t now,
                      double* out_sample_time, uint64_t* out_host_time, uint64_t* out_seed) {
    struct asfw_hal_anchor_view map;
    double s;
    double candidate;
    asfw_hal_zts_map(z, c, now, &map);
    s = asfw_hal_sample_for_host(&map, now);
    candidate = floor(s / (double)z->period) * (double)z->period;
    if (!z->have_latched || candidate > z->latched_sample) {
        uint64_t h = asfw_hal_host_for_sample(&map, (int64_t)candidate);
        if (h > now) {
            h = now; /* never hand the host a time stamp from the future */
        }
        z->latched_sample = candidate;
        z->latched_host = h;
        z->have_latched = 1;
    }
    *out_sample_time = z->latched_sample;
    *out_host_time = z->latched_host;
    *out_seed = z->seed;
}

/* -------------------------------------------------------------- ring IO */

static int32_t f32_to_pcm24(float f) {
    float v = f * 8388607.0f;
    if (v > 8388607.0f) {
        v = 8388607.0f;
    } else if (v < -8388608.0f) {
        v = -8388608.0f;
    }
    return (int32_t)(v >= 0.0f ? v + 0.5f : v - 0.5f);
}

uint32_t asfw_hal_client_write_output_f32(asfw_hal_client_t* c, int64_t at, uint32_t frames,
                                          const float* interleaved) {
    volatile struct asfw_hal_control* ctl;
    int32_t* ring;
    uint32_t ch, rf, i, k;
    uint32_t pull_lo;
    int32_t behind;
    uint32_t lo, hi;
    if (c == NULL || !c->attached || frames == 0) {
        return 0;
    }
    ctl = (volatile struct asfw_hal_control*)c->base;
    ch = ctl->out_channels;
    rf = ctl->ring_frames;
    if (ch == 0 || rf == 0) {
        return 0;
    }
    ring = asfw_hal_out_ring(c->base, ctl);
    /* Behind the daemon's (slightly lagging) pull cursor: those frames are
     * gone, writing them would replay a ring lap later. */
    pull_lo = ctl->pull_lo;
    behind = (int32_t)(pull_lo - (uint32_t)at);
    if (behind > 0) {
        uint32_t skip = (uint32_t)behind < frames ? (uint32_t)behind : frames;
        ctl->client_late = ctl->client_late + skip;
        at += (int64_t)skip;
        interleaved += (size_t)skip * ch;
        frames -= skip;
        if (frames == 0) {
            return 0;
        }
    }
    for (i = 0; i < frames; ++i) {
        int32_t* dst = ring + (size_t)asfw_hal_ring_index(rf, at + (int64_t)i) * ch;
        for (k = 0; k < ch; ++k) {
            dst[k] = f32_to_pcm24(interleaved[(size_t)i * ch + k]);
        }
    }
    asfw_hal_split_u64((uint64_t)(at + (int64_t)frames), &lo, &hi);
    ctl->client_write_hi = hi;
    ctl->client_write_lo = lo;
    return frames;
}

uint32_t asfw_hal_client_read_input_f32(const asfw_hal_client_t* c, int64_t at, uint32_t frames,
                                        float* interleaved) {
    const volatile struct asfw_hal_control* ctl;
    const int32_t* ring;
    uint32_t ch, rf, i, k;
    const float scale = 1.0f / 8388608.0f;
    if (c == NULL || frames == 0 || interleaved == NULL) {
        return 0;
    }
    ctl = asfw_hal_client_control(c);
    ch = ctl != NULL ? ctl->in_channels : 0;
    rf = ctl != NULL ? ctl->ring_frames : 0;
    if (ctl == NULL || ch == 0 || rf == 0 || (ctl->flags & ASFW_HAL_FLAG_CAPTURE) == 0) {
        /* No capture: silence, in whatever width the caller expects (the
         * shim publishes in_channels from the control page, so ch is the
         * right width when attached; use 2 as the default otherwise). */
        uint32_t width = ch != 0 ? ch : 2;
        memset(interleaved, 0, (size_t)frames * width * sizeof(float));
        return frames;
    }
    ring = asfw_hal_in_ring(c->base, ctl);
    for (i = 0; i < frames; ++i) {
        const int32_t* src = ring + (size_t)asfw_hal_ring_index(rf, at + (int64_t)i) * ch;
        for (k = 0; k < ch; ++k) {
            interleaved[(size_t)i * ch + k] = (float)src[k] * scale;
        }
    }
    return frames;
}

/* ------------------------------------------------------------ metadata */

uint32_t asfw_hal_client_out_channels(const asfw_hal_client_t* c) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    return (ctl != NULL && ctl->out_channels != 0) ? ctl->out_channels : 2;
}

uint32_t asfw_hal_client_in_channels(const asfw_hal_client_t* c) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    return ctl != NULL ? ctl->in_channels : 2;
}

uint32_t asfw_hal_client_rate_caps(const asfw_hal_client_t* c) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    return (ctl != NULL && ctl->rate_caps != 0)
               ? ctl->rate_caps
               : (ASFW_HAL_RATE_44100 | ASFW_HAL_RATE_48000 | ASFW_HAL_RATE_88200 |
                  ASFW_HAL_RATE_96000 | ASFW_HAL_RATE_176400 | ASFW_HAL_RATE_192000);
}

uint32_t asfw_hal_client_nominal_rate(const asfw_hal_client_t* c) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    return (ctl != NULL && ctl->nominal_rate != 0) ? ctl->nominal_rate : 48000;
}

void asfw_hal_client_name(const asfw_hal_client_t* c, int which, char* buf, uint32_t buf_bytes) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    const volatile uint32_t* words = NULL;
    uint32_t i;
    char tmp[ASFW_HAL_NAME_WORDS * 4 + 1];
    if (buf == NULL || buf_bytes == 0) {
        return;
    }
    buf[0] = '\0';
    if (ctl != NULL) {
        words = which == ASFW_HAL_NAME_VENDOR ? ctl->vendor
                : which == ASFW_HAL_NAME_MODEL ? ctl->model
                                               : ctl->nickname;
    }
    if (words == NULL) {
        strncpy(buf, which == ASFW_HAL_NAME_VENDOR ? "ASFW" : "FireWire audio", buf_bytes - 1);
        buf[buf_bytes - 1] = '\0';
        return;
    }
    for (i = 0; i < ASFW_HAL_NAME_WORDS; ++i) {
        uint32_t w = words[i];
        memcpy(tmp + 4 * i, &w, 4);
    }
    tmp[ASFW_HAL_NAME_WORDS * 4] = '\0';
    strncpy(buf, tmp, buf_bytes - 1);
    buf[buf_bytes - 1] = '\0';
}

uint64_t asfw_hal_client_guid(const asfw_hal_client_t* c) {
    const volatile struct asfw_hal_control* ctl = asfw_hal_client_control(c);
    return ctl != NULL ? asfw_hal_u64(ctl->guid_lo, ctl->guid_hi) : 0;
}

uint32_t asfw_hal_rates_from_caps(uint32_t caps, uint32_t* out_hz, uint32_t max) {
    static const uint32_t table[7] = {32000, 44100, 48000, 88200, 96000, 176400, 192000};
    uint32_t n = 0, i;
    for (i = 0; i < 7 && n < max; ++i) {
        if ((caps & (1u << i)) != 0 && table[i] != 32000) {
            out_hz[n++] = table[i];
        }
    }
    return n;
}

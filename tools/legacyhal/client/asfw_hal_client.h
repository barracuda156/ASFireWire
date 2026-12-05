/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfw_hal_client.h -- the shim side of the daemon contract (BUILD_PLAN.md
 * "M2.8 plan", decisions 7-10): bootstrap lookup, the Mach request/reply
 * pairs of asfw_hal_proto.h, mapping the shared segment, and the IO helpers
 * both HAL shims use -- the zero-timestamp latch over the daemon's anchor
 * (with a nominal host-clock fallback while the daemon has no device or is
 * gone), and Float32 <-> 24-in-32 ring access.
 *
 * C99, system toolchain only: this file is compiled into the 10.6
 * AudioHardwarePlugIn (gcc 4.2, loaded into every audio client process) and
 * into the 10.15 AudioServerPlugIn (inside coreaudiod's sandbox, where only
 * Mach and the mapped segment are reachable -- no files, no sockets).
 * Thread safety: a client object is driven from the HAL's threads; calls
 * that talk to the daemon serialize on an internal mutex; the IO helpers
 * (zero timestamp, ring read/write) take no lock and allocate nothing.
 */

#ifndef ASFW_HAL_CLIENT_H
#define ASFW_HAL_CLIENT_H

#include "../shared/asfw_hal_shm.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct asfw_hal_client asfw_hal_client_t;

/* Zero-timestamp latch (NullAudio's "one anchor per period" contract,
 * AudioServerPlugIn.h:983-991) over whichever map is current. */
typedef struct {
    uint32_t period;          /* frames per zero timestamp */
    uint32_t rate;            /* nominal rate for the fallback map */
    double host_per_second;   /* mach_absolute_time units per second */
    int have_latched;
    double latched_sample;
    uint64_t latched_host;
    uint64_t seed;
    int last_live;
    uint32_t last_epoch;
    int fallback_valid;
    struct asfw_hal_anchor_view fallback;
    struct asfw_hal_anchor_view live; /* last live map (valid while last_live) */
} asfw_hal_zts_t;

/* ---- lifecycle ---- */

/* Allocates the client (session + reply ports); does not talk to the
 * daemon yet. kind = ASFW_HAL_CLIENT_*. NULL on failure. */
asfw_hal_client_t* asfw_hal_client_create(const char* service_name, uint32_t kind);
void asfw_hal_client_destroy(asfw_hal_client_t* c);

/* Looks the service up, attaches, maps the segment. Returns ASFW_HAL_OK,
 * or an ASFW_HAL_ERR_* / negative value when the daemon is unreachable.
 * Safe to call repeatedly (no-op while attached). */
int asfw_hal_client_attach(asfw_hal_client_t* c);
int asfw_hal_client_attached(const asfw_hal_client_t* c);
int asfw_hal_client_detach(asfw_hal_client_t* c);

/* ---- requests (serialized; each may detect a dead daemon and detach) ---- */
int asfw_hal_client_ping(asfw_hal_client_t* c);
int asfw_hal_client_start_io(asfw_hal_client_t* c);
int asfw_hal_client_stop_io(asfw_hal_client_t* c);
/* Synchronous: returns once the daemon reconfigured (or refused). */
int asfw_hal_client_set_rate(asfw_hal_client_t* c, uint32_t rate_hz);

/* ---- the mapped plane ---- */
const volatile struct asfw_hal_control* asfw_hal_client_control(const asfw_hal_client_t* c);
uint32_t asfw_hal_client_daemon_epoch(const asfw_hal_client_t* c);
uint64_t asfw_hal_client_now(void);
double asfw_hal_client_host_per_second(const asfw_hal_client_t* c);

/* 1 with the daemon's live anchor if attached, valid and published within
 * the last 2 s; 0 if there is none; -1 if a publication was in flight for
 * every retry (transient: keep using the previous map). */
int asfw_hal_client_live_map(const asfw_hal_client_t* c, uint64_t now,
                             struct asfw_hal_anchor_view* out);

/* ---- zero-timestamp latch ---- */
void asfw_hal_zts_reset(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint32_t period,
                        uint32_t rate_hz);
/* The map the latch is following right now (live or fallback). */
void asfw_hal_zts_map(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint64_t now,
                      struct asfw_hal_anchor_view* out);
/* The most recent zero timestamp at or before `now`. */
void asfw_hal_zts_get(asfw_hal_zts_t* z, const asfw_hal_client_t* c, uint64_t now,
                      double* out_sample_time, uint64_t* out_host_time, uint64_t* out_seed);

/* ---- ring IO (Float32 interleaved at the HAL edge) ---- */
/* Writes `frames` interleaved Float32 frames at sample time `at`; drops the
 * part that is already behind the daemon's pull (counted in the control
 * page). Returns frames written. */
uint32_t asfw_hal_client_write_output_f32(asfw_hal_client_t* c, int64_t at, uint32_t frames,
                                          const float* interleaved);
/* Reads `frames` interleaved Float32 frames at sample time `at` (zeros when
 * there is no input). Returns frames read. */
uint32_t asfw_hal_client_read_input_f32(const asfw_hal_client_t* c, int64_t at, uint32_t frames,
                                        float* interleaved);

/* Channel counts / rate caps straight from the control page, with the
 * stereo defaults when not attached. */
uint32_t asfw_hal_client_out_channels(const asfw_hal_client_t* c);
uint32_t asfw_hal_client_in_channels(const asfw_hal_client_t* c);
uint32_t asfw_hal_client_rate_caps(const asfw_hal_client_t* c);
uint32_t asfw_hal_client_nominal_rate(const asfw_hal_client_t* c);
/* Copies a NUL-terminated name (nickname / vendor / model) out of the
 * control page into buf (at most 64 bytes incl. NUL). */
void asfw_hal_client_name(const asfw_hal_client_t* c, int which, char* buf, uint32_t buf_bytes);
enum { ASFW_HAL_NAME_NICKNAME = 0, ASFW_HAL_NAME_VENDOR = 1, ASFW_HAL_NAME_MODEL = 2 };
/* GUID (0 when unknown). */
uint64_t asfw_hal_client_guid(const asfw_hal_client_t* c);

/* Rate-caps bitmask -> Hz list (at most 7 entries). Returns the count. */
uint32_t asfw_hal_rates_from_caps(uint32_t caps, uint32_t* out_hz, uint32_t max);

#ifdef __cplusplus
}
#endif

#endif /* ASFW_HAL_CLIENT_H */

/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * asfw_hal_proto.h -- the control plane between asfwaudiod and the HAL shims
 * (BUILD_PLAN.md "M2.8 plan", decision 8): raw Mach IPC on a bootstrap
 * service, no MIG, no XPC (absent on 10.6), no steady-state traffic. The
 * daemon's launchd plist registers ASFW_HAL_SERVICE_NAME under MachServices;
 * the 10.15 shim declares the same name under AudioServerPlugIn_MachServices
 * (the sanctioned sandbox hatch, AudioServerPlugIn.h:44-47); the 10.6 shim
 * just does bootstrap_look_up.
 *
 * Message set v1 (one request/reply pair each, msgh_id = op on the request,
 * op + ASFW_HAL_REPLY_ID_OFFSET on the reply):
 *
 *   PING      -> status
 *   ATTACH    (client session port, MAKE_SEND) -> status + shm memory entry
 *             (COPY_SEND) + segment size. The daemon requests a dead-name
 *             notification on the session port: a client that dies is
 *             detached (and its IO stopped) without any protocol.
 *   DETACH    -> status
 *   START_IO  -> status (ASFW_HAL_ERR_BUSY when another client holds IO:
 *             the 10.6 single-IO-client policy, decision 11)
 *   STOP_IO   -> status
 *   SET_RATE  (rate Hz) -> status, replied only once the daemon finished the
 *             reconfigure (decision 12) -- the caller waits with a long
 *             timeout
 *
 * All inline payload is uint32_t words so the layout is arch-invariant;
 * mach_msg_header_t / mach_msg_body_t / mach_msg_port_descriptor_t have the
 * same size on ppc, ppc64 and x86_64.
 */

#ifndef ASFW_HAL_PROTO_H
#define ASFW_HAL_PROTO_H

#include <mach/message.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASFW_HAL_SERVICE_NAME   "org.asfw.legacyhal.daemon"
#define ASFW_HAL_PROTO_VERSION  1u
#define ASFW_HAL_REPLY_ID_OFFSET 100

enum {
    ASFW_HAL_OP_PING     = 1,
    ASFW_HAL_OP_ATTACH   = 2,
    ASFW_HAL_OP_DETACH   = 3,
    ASFW_HAL_OP_START_IO = 4,
    ASFW_HAL_OP_STOP_IO  = 5,
    ASFW_HAL_OP_SET_RATE = 6
};

enum {
    ASFW_HAL_OK            = 0,
    ASFW_HAL_ERR_VERSION   = 1, /* protocol version mismatch */
    ASFW_HAL_ERR_BUSY      = 2, /* another client holds IO */
    ASFW_HAL_ERR_NO_DEVICE = 3, /* no device session (nothing to stream to) */
    ASFW_HAL_ERR_RATE      = 4, /* rate refused (caps / device readback) */
    ASFW_HAL_ERR_INVALID   = 5, /* malformed request / unknown client */
    ASFW_HAL_ERR_INTERNAL  = 6
};

/* Client kinds, informational (logged by the daemon). */
enum {
    ASFW_HAL_CLIENT_ASP = 1, /* 10.15 AudioServerPlugIn (coreaudiod) */
    ASFW_HAL_CLIENT_AHP = 2, /* 10.6 AudioHardwarePlugIn (per client process) */
    ASFW_HAL_CLIENT_TOOL = 3
};

#define ASFW_HAL_MSG_WORDS 8

/* Request/reply word usage:
 *   request:  w[0] = ASFW_HAL_PROTO_VERSION, w[1] = client pid,
 *             w[2] = client kind, w[3] = argument (SET_RATE: rate Hz)
 *   reply:    w[0] = status, w[1] = segment bytes (ATTACH), w[2] = daemon
 *             epoch, w[3] = nominal rate, w[4] = state */

/* Simple message (no port rights). */
typedef struct {
    mach_msg_header_t head;
    uint32_t words[ASFW_HAL_MSG_WORDS];
} asfw_hal_msg_t;

/* Message carrying one port right (ATTACH request: the client's session
 * port; ATTACH reply: the shm memory entry). */
typedef struct {
    mach_msg_header_t head;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
    uint32_t words[ASFW_HAL_MSG_WORDS];
} asfw_hal_port_msg_t;

/* Receive buffer: the larger message plus room for the trailer the kernel
 * appends (format 0 trailer with audit info is 32 bytes on 10.6; leave
 * generous slack). */
#define ASFW_HAL_RCV_SLOP 128
typedef union {
    asfw_hal_msg_t simple;
    asfw_hal_port_msg_t with_port;
    uint8_t raw[sizeof(asfw_hal_port_msg_t) + ASFW_HAL_RCV_SLOP];
} asfw_hal_rcv_buf_t;

/* Per-call timeouts (ms). SET_RATE spans a full device restart (stop, clock
 * select + notify wait, both layouts, re-arm two rings, sync lap). */
#define ASFW_HAL_TIMEOUT_MS       5000u
#define ASFW_HAL_SET_RATE_TIMEOUT_MS 30000u

#ifdef __cplusplus
}
#endif

#endif /* ASFW_HAL_PROTO_H */

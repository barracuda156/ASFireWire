/* SPDX-License-Identifier: Apache-2.0
 * Copyright (c) 2026 ASFireWire Project
 *
 * shm_layout_c_test.c -- the shared headers must be valid C99 (the 10.6 shim
 * is built by gcc 4.2 as C): compile this file with -std=c99 and run it to
 * pin the layout numbers the C++ side asserts too. Part of `make check`.
 */

#include "asfw_hal_shm.h"

#include <stdio.h>

int main(void) {
    struct asfw_hal_anchor a;
    struct asfw_hal_anchor_view in, out;
    int failures = 0;
    memset(&a, 0, sizeof(a));
    memset(&out, 0, sizeof(out));
    in.epoch = 3;
    in.valid = 1;
    in.rate_hz = 44100;
    in.sample = 4242;
    in.host = 123456789012345ull;
    in.htpf = 22.675736961451247;
    in.published = 1;
    in.ppm_x1000 = 12;
    asfw_hal_anchor_write(&a, &in);
    if (!asfw_hal_anchor_read(&a, &out)) {
        printf("FAIL: anchor read\n");
        ++failures;
    }
    if (out.sample != 4242 || out.host != 123456789012345ull || out.htpf != in.htpf ||
        out.ppm_x1000 != 12) {
        printf("FAIL: anchor round trip\n");
        ++failures;
    }
    if (sizeof(struct asfw_hal_control) != 1088 || offsetof(struct asfw_hal_control, anchor) != 1024) {
        printf("FAIL: layout\n");
        ++failures;
    }
    if (asfw_hal_ring_index(4096, -3) != 4093) {
        printf("FAIL: ring index\n");
        ++failures;
    }
    if (failures == 0) {
        printf("all checks passed\n");
        return 0;
    }
    return 1;
}

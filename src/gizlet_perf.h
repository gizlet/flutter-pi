// SPDX-License-Identifier: MIT
#ifndef _FLUTTERPI_SRC_GIZLET_PERF_H
#define _FLUTTERPI_SRC_GIZLET_PERF_H

#include <stdbool.h>
#include <stdint.h>

/**
 * Initialize lightweight performance telemetry from GIZLET_PERF_LOG.
 * - Unset / "0": disabled (zero-allocation fast path).
 * - "1": enabled with 1000 ms reporting interval.
 * - "<ms>" (>= 100): enabled with custom reporting interval in milliseconds.
 */
void gizlet_perf_init_from_env(void);

bool gizlet_perf_enabled(void);

uint64_t gizlet_perf_now_ns(void);

void gizlet_perf_mark_drm_ready(void);
void gizlet_perf_mark_egl_ready(void);
void gizlet_perf_mark_engine_ready(void);
void gizlet_perf_set_geometry(
    int view_w,
    int view_h,
    int disp_w,
    int disp_h,
    int dst_x,
    int dst_y,
    int dst_w,
    int dst_h
);

void gizlet_perf_record_swap(uint64_t swap_ns);
void gizlet_perf_record_present(uint64_t commit_ns);
void gizlet_perf_record_flip(uint64_t flip_latency_ns);
void gizlet_perf_record_dropped_frame(void);

void gizlet_perf_set_video_decoder(const char *decoder_name);
void gizlet_perf_set_video_caps(int width, int height, const char *format, bool dmabuf_caps);
void gizlet_perf_record_video_frame(uint64_t upload_ns, bool dmabuf_zero_copy, bool via_overlay);

#endif  // _FLUTTERPI_SRC_GIZLET_PERF_H

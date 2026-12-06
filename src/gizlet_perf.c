// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include "gizlet_perf.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PERF_MAX_SAMPLES 256

static atomic_bool g_perf_enabled = false;
static pthread_mutex_t g_perf_lock = PTHREAD_MUTEX_INITIALIZER;

struct gizlet_perf_state {
    uint64_t t0_ns;
    uint64_t t_drm_ns;
    uint64_t t_egl_ns;
    uint64_t t_engine_ns;
    bool logged_first_frame;

    int view_w, view_h;
    int disp_w, disp_h;
    int dst_x, dst_y, dst_w, dst_h;

    uint64_t interval_ns;
    uint64_t window_start_ns;
    uint64_t last_present_ns;

    uint32_t frames;
    uint32_t dropped;
    uint32_t frame_intervals;
    uint32_t sample_count;
    uint32_t frame_us[PERF_MAX_SAMPLES];
    uint64_t frame_ns_sum;
    uint64_t frame_ns_max;

    uint32_t swaps;
    uint64_t swap_ns_sum;
    uint64_t swap_ns_max;

    uint32_t commits;
    uint64_t commit_ns_sum;

    uint32_t flips;
    uint64_t flip_ns_sum;
    uint64_t flip_ns_max;

    char video_decoder[64];
    char video_format[32];
    int video_w, video_h;
    bool video_dmabuf_caps;
    uint32_t video_frames;
    uint32_t video_dmabuf_frames;
    uint32_t video_copy_frames;
    uint32_t video_overlay_frames;
    uint64_t video_upload_ns_sum;
};

static struct gizlet_perf_state g_perf;

uint64_t gizlet_perf_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

void gizlet_perf_init_from_env(void) {
    const char *env = getenv("GIZLET_PERF_LOG");
    if (env == NULL || env[0] == '\0' || strcmp(env, "0") == 0) {
        atomic_store_explicit(&g_perf_enabled, false, memory_order_release);
        return;
    }

    uint64_t interval_ms = 1000;
    char *end = NULL;
    long parsed = strtol(env, &end, 10);
    if (end != env && *end == '\0' && parsed >= 100 && parsed <= 60000) {
        interval_ms = (uint64_t) parsed;
    }

    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    memset(&g_perf, 0, sizeof g_perf);
    g_perf.t0_ns = now;
    g_perf.window_start_ns = now;
    g_perf.interval_ns = interval_ms * 1000000ull;
    snprintf(g_perf.video_decoder, sizeof g_perf.video_decoder, "none");
    snprintf(g_perf.video_format, sizeof g_perf.video_format, "none");
    pthread_mutex_unlock(&g_perf_lock);

    atomic_store_explicit(&g_perf_enabled, true, memory_order_release);
}

bool gizlet_perf_enabled(void) {
    return atomic_load_explicit(&g_perf_enabled, memory_order_acquire);
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *) a;
    uint32_t vb = *(const uint32_t *) b;
    return (va > vb) - (va < vb);
}

static double ns_to_ms(uint64_t ns) {
    return (double) ns / 1000000.0;
}

static void reset_window_locked(uint64_t now_ns) {
    g_perf.window_start_ns = now_ns;
    g_perf.frames = 0;
    g_perf.dropped = 0;
    g_perf.frame_intervals = 0;
    g_perf.sample_count = 0;
    g_perf.frame_ns_sum = 0;
    g_perf.frame_ns_max = 0;
    g_perf.swaps = 0;
    g_perf.swap_ns_sum = 0;
    g_perf.swap_ns_max = 0;
    g_perf.commits = 0;
    g_perf.commit_ns_sum = 0;
    g_perf.flips = 0;
    g_perf.flip_ns_sum = 0;
    g_perf.flip_ns_max = 0;
    g_perf.video_frames = 0;
    g_perf.video_dmabuf_frames = 0;
    g_perf.video_copy_frames = 0;
    g_perf.video_overlay_frames = 0;
    g_perf.video_upload_ns_sum = 0;
}

static void maybe_flush_locked(uint64_t now_ns) {
    if (g_perf.window_start_ns == 0 || now_ns <= g_perf.window_start_ns) {
        return;
    }

    uint64_t elapsed_ns = now_ns - g_perf.window_start_ns;
    if (elapsed_ns < g_perf.interval_ns) {
        return;
    }

    double elapsed_s = (double) elapsed_ns / 1000000000.0;
    double fps = elapsed_s > 0.0 ? (double) g_perf.frames / elapsed_s : 0.0;
    double frame_avg = g_perf.frame_intervals > 0 ? ns_to_ms(g_perf.frame_ns_sum / g_perf.frame_intervals) : 0.0;
    double frame_p95 = 0.0;
    if (g_perf.sample_count > 0) {
        uint32_t sorted[PERF_MAX_SAMPLES];
        memcpy(sorted, g_perf.frame_us, g_perf.sample_count * sizeof(uint32_t));
        qsort(sorted, g_perf.sample_count, sizeof(uint32_t), cmp_u32);
        uint32_t idx = (g_perf.sample_count * 95) / 100;
        if (idx >= g_perf.sample_count) {
            idx = g_perf.sample_count - 1;
        }
        frame_p95 = (double) sorted[idx] / 1000.0;
    }

    double swap_avg = g_perf.swaps > 0 ? ns_to_ms(g_perf.swap_ns_sum / g_perf.swaps) : 0.0;
    double commit_avg = g_perf.commits > 0 ? ns_to_ms(g_perf.commit_ns_sum / g_perf.commits) : 0.0;
    double flip_avg = g_perf.flips > 0 ? ns_to_ms(g_perf.flip_ns_sum / g_perf.flips) : 0.0;

    if (g_perf.video_frames > 0) {
        double gst_fps = elapsed_s > 0.0 ? (double) g_perf.video_frames / elapsed_s : 0.0;
        double upload_avg = ns_to_ms(g_perf.video_upload_ns_sum / g_perf.video_frames);
        fprintf(
            stderr,
            "[gizlet-perf] fps=%.1f frames=%u frame_avg=%.2fms frame_p95=%.2fms frame_max=%.2fms "
            "swap_avg=%.2fms swap_max=%.2fms commit_avg=%.2fms flip_avg=%.2fms flip_max=%.2fms dropped=%u "
            "video_dec=%s video=%dx%d/%s%s gst_fps=%.1f dmabuf=%u copy=%u overlay=%u upload_avg=%.2fms\n",
            fps,
            g_perf.frames,
            frame_avg,
            frame_p95,
            ns_to_ms(g_perf.frame_ns_max),
            swap_avg,
            ns_to_ms(g_perf.swap_ns_max),
            commit_avg,
            flip_avg,
            ns_to_ms(g_perf.flip_ns_max),
            g_perf.dropped,
            g_perf.video_decoder,
            g_perf.video_w,
            g_perf.video_h,
            g_perf.video_format,
            g_perf.video_dmabuf_caps ? "(DMABuf)" : "",
            gst_fps,
            g_perf.video_dmabuf_frames,
            g_perf.video_copy_frames,
            g_perf.video_overlay_frames,
            upload_avg
        );
    } else {
        fprintf(
            stderr,
            "[gizlet-perf] fps=%.1f frames=%u frame_avg=%.2fms frame_p95=%.2fms frame_max=%.2fms "
            "swap_avg=%.2fms swap_max=%.2fms commit_avg=%.2fms flip_avg=%.2fms flip_max=%.2fms dropped=%u\n",
            fps,
            g_perf.frames,
            frame_avg,
            frame_p95,
            ns_to_ms(g_perf.frame_ns_max),
            swap_avg,
            ns_to_ms(g_perf.swap_ns_max),
            commit_avg,
            flip_avg,
            ns_to_ms(g_perf.flip_ns_max),
            g_perf.dropped
        );
    }
    fflush(stderr);
    reset_window_locked(now_ns);
}

void gizlet_perf_mark_drm_ready(void) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    if (g_perf.t_drm_ns == 0) {
        g_perf.t_drm_ns = now;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_mark_egl_ready(void) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    if (g_perf.t_egl_ns == 0) {
        g_perf.t_egl_ns = now;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_mark_engine_ready(void) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    if (g_perf.t_engine_ns == 0) {
        g_perf.t_engine_ns = now;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_set_geometry(
    int view_w,
    int view_h,
    int disp_w,
    int disp_h,
    int dst_x,
    int dst_y,
    int dst_w,
    int dst_h
) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.view_w = view_w;
    g_perf.view_h = view_h;
    g_perf.disp_w = disp_w;
    g_perf.disp_h = disp_h;
    g_perf.dst_x = dst_x;
    g_perf.dst_y = dst_y;
    g_perf.dst_w = dst_w;
    g_perf.dst_h = dst_h;
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_record_swap(uint64_t swap_ns) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.swaps++;
    g_perf.swap_ns_sum += swap_ns;
    if (swap_ns > g_perf.swap_ns_max) {
        g_perf.swap_ns_max = swap_ns;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_record_present(uint64_t commit_ns) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    if (!g_perf.logged_first_frame) {
        g_perf.logged_first_frame = true;
        fprintf(
            stderr,
            "[gizlet-perf] startup drm=%.1fms egl=%.1fms engine=%.1fms first_frame=%.1fms "
            "view=%dx%d display=%dx%d dst=%d,%d+%dx%d\n",
            g_perf.t_drm_ns >= g_perf.t0_ns ? ns_to_ms(g_perf.t_drm_ns - g_perf.t0_ns) : 0.0,
            g_perf.t_egl_ns >= g_perf.t0_ns ? ns_to_ms(g_perf.t_egl_ns - g_perf.t0_ns) : 0.0,
            g_perf.t_engine_ns >= g_perf.t0_ns ? ns_to_ms(g_perf.t_engine_ns - g_perf.t0_ns) : 0.0,
            now >= g_perf.t0_ns ? ns_to_ms(now - g_perf.t0_ns) : 0.0,
            g_perf.view_w,
            g_perf.view_h,
            g_perf.disp_w,
            g_perf.disp_h,
            g_perf.dst_x,
            g_perf.dst_y,
            g_perf.dst_w,
            g_perf.dst_h
        );
        fflush(stderr);
        g_perf.window_start_ns = now;
    } else if (g_perf.last_present_ns > 0 && now >= g_perf.last_present_ns) {
        uint64_t dt = now - g_perf.last_present_ns;
        g_perf.frame_intervals++;
        g_perf.frame_ns_sum += dt;
        if (dt > g_perf.frame_ns_max) {
            g_perf.frame_ns_max = dt;
        }
        if (g_perf.sample_count < PERF_MAX_SAMPLES) {
            uint64_t us = dt / 1000ull;
            g_perf.frame_us[g_perf.sample_count++] = us > UINT32_MAX ? UINT32_MAX : (uint32_t) us;
        }
    }
    g_perf.last_present_ns = now;
    g_perf.frames++;
    g_perf.commits++;
    g_perf.commit_ns_sum += commit_ns;
    maybe_flush_locked(now);
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_record_flip(uint64_t flip_latency_ns) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.flips++;
    g_perf.flip_ns_sum += flip_latency_ns;
    if (flip_latency_ns > g_perf.flip_ns_max) {
        g_perf.flip_ns_max = flip_latency_ns;
    }
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_record_dropped_frame(void) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.dropped++;
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_set_video_decoder(const char *decoder_name) {
    if (!gizlet_perf_enabled() || decoder_name == NULL) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    snprintf(g_perf.video_decoder, sizeof g_perf.video_decoder, "%s", decoder_name);
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_set_video_caps(int width, int height, const char *format, bool dmabuf_caps) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    pthread_mutex_lock(&g_perf_lock);
    g_perf.video_w = width;
    g_perf.video_h = height;
    g_perf.video_dmabuf_caps = dmabuf_caps;
    snprintf(g_perf.video_format, sizeof g_perf.video_format, "%s", format != NULL ? format : "unknown");
    pthread_mutex_unlock(&g_perf_lock);
}

void gizlet_perf_record_video_frame(uint64_t upload_ns, bool dmabuf_zero_copy, bool via_overlay) {
    if (!gizlet_perf_enabled()) {
        return;
    }
    uint64_t now = gizlet_perf_now_ns();
    pthread_mutex_lock(&g_perf_lock);
    g_perf.video_frames++;
    if (dmabuf_zero_copy) {
        g_perf.video_dmabuf_frames++;
    } else {
        g_perf.video_copy_frames++;
    }
    if (via_overlay) {
        g_perf.video_overlay_frames++;
    }
    g_perf.video_upload_ns_sum += upload_ns;
    maybe_flush_locked(now);
    pthread_mutex_unlock(&g_perf_lock);
}

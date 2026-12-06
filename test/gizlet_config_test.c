// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <unity.h>

#include "compositor_ng.h"
#include "frame_scheduler.h"
#include "gizlet_config.h"
#include "tracer.h"
#include "window.h"

void setUp(void) {
}

void tearDown(void) {
}

static void test_parse_size_string(void) {
    struct vec2i sz = VEC2I(0, 0);

    TEST_ASSERT_TRUE(gizlet_parse_size_string("640x480", &sz));
    TEST_ASSERT_EQUAL_INT(640, sz.x);
    TEST_ASSERT_EQUAL_INT(480, sz.y);

    TEST_ASSERT_TRUE(gizlet_parse_size_string("  800X600 \n", &sz));
    TEST_ASSERT_EQUAL_INT(800, sz.x);
    TEST_ASSERT_EQUAL_INT(600, sz.y);

    TEST_ASSERT_TRUE(gizlet_parse_size_string("640,480", &sz));
    TEST_ASSERT_EQUAL_INT(640, sz.x);
    TEST_ASSERT_EQUAL_INT(480, sz.y);

    TEST_ASSERT_FALSE(gizlet_parse_size_string("", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("0x480", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("640x0", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("-640x480", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("640x-480", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("640x", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("640x480px", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("20000x480", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("native", &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string(NULL, &sz));
    TEST_ASSERT_FALSE(gizlet_parse_size_string("640x480", NULL));
}

static void test_load_and_resolve_logical_size(void) {
    char dir_tmpl[] = "/tmp/gizlet_cfg_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    TEST_ASSERT_NOT_NULL(dir);

    struct vec2i out = VEC2I(0, 0);
    // Missing flutter-pi.conf -> false
    TEST_ASSERT_FALSE(gizlet_load_logical_size_from_bundle(dir, &out));
    TEST_ASSERT_FALSE(gizlet_resolve_logical_size(false, VEC2I(0, 0), NULL, dir, &out));

    // Write valid flutter-pi.conf
    char conf_path[256];
    snprintf(conf_path, sizeof conf_path, "%s/flutter-pi.conf", dir);
    FILE *fp = fopen(conf_path, "w");
    TEST_ASSERT_NOT_NULL(fp);
    fprintf(fp, "# Gizlet bundle render config\n  logical_size = 640x480 # 4:3 handheld\n");
    fclose(fp);

    TEST_ASSERT_TRUE(gizlet_load_logical_size_from_bundle(dir, &out));
    TEST_ASSERT_EQUAL_INT(640, out.x);
    TEST_ASSERT_EQUAL_INT(480, out.y);

    // Bundle config used when CLI & env absent
    TEST_ASSERT_TRUE(gizlet_resolve_logical_size(false, VEC2I(0, 0), NULL, dir, &out));
    TEST_ASSERT_EQUAL_INT(640, out.x);
    TEST_ASSERT_EQUAL_INT(480, out.y);

    // Env overrides bundle config
    TEST_ASSERT_TRUE(gizlet_resolve_logical_size(false, VEC2I(0, 0), "800x600", dir, &out));
    TEST_ASSERT_EQUAL_INT(800, out.x);
    TEST_ASSERT_EQUAL_INT(600, out.y);

    // Env "native" / "off" / "0" disables bundle config
    TEST_ASSERT_FALSE(gizlet_resolve_logical_size(false, VEC2I(0, 0), "native", dir, &out));
    TEST_ASSERT_FALSE(gizlet_resolve_logical_size(false, VEC2I(0, 0), "OFF", dir, &out));
    TEST_ASSERT_FALSE(gizlet_resolve_logical_size(false, VEC2I(0, 0), "0", dir, &out));

    // CLI overrides env (even "native") and bundle config
    TEST_ASSERT_TRUE(gizlet_resolve_logical_size(true, VEC2I(512, 384), "native", dir, &out));
    TEST_ASSERT_EQUAL_INT(512, out.x);
    TEST_ASSERT_EQUAL_INT(384, out.y);

    // Malformed env falls back to bundle config
    TEST_ASSERT_TRUE(gizlet_resolve_logical_size(false, VEC2I(0, 0), "bogus", dir, &out));
    TEST_ASSERT_EQUAL_INT(640, out.x);
    TEST_ASSERT_EQUAL_INT(480, out.y);

    unlink(conf_path);
    rmdir(dir);
}

static void test_aspect_fit_rect(void) {
    // Exact 4:3 match: 640x480 -> 1024x768 (R36MAX2)
    struct aa_rect r = gizlet_compute_aspect_fit_rect(VEC2I(640, 480), VEC2I(1024, 768));
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(1024, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(768, (int) r.size.y);

    // 4:3 onto 1:1 display (720x720 -> letterboxed 720x540 at y=90)
    r = gizlet_compute_aspect_fit_rect(VEC2I(640, 480), VEC2I(720, 720));
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(90, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(720, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(540, (int) r.size.y);

    // 4:3 onto 16:9 display (1280x720 -> pillarboxed 960x720 at x=160)
    r = gizlet_compute_aspect_fit_rect(VEC2I(640, 480), VEC2I(1280, 720));
    TEST_ASSERT_EQUAL_INT(160, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(960, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(720, (int) r.size.y);

    // 16:9 onto 4:3 display (640x360 -> letterboxed 1024x576 at y=96)
    r = gizlet_compute_aspect_fit_rect(VEC2I(640, 360), VEC2I(1024, 768));
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(96, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(1024, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(576, (int) r.size.y);
}

static void test_map_layer_rect_to_display(void) {
    // Identity fast-path
    struct aa_rect r = gizlet_map_layer_rect_to_display(
        AA_RECT_FROM_COORDS(10, 20, 100, 50),
        VEC2F(1024, 768),
        AA_RECT_FROM_COORDS(0, 0, 1024, 768)
    );
    TEST_ASSERT_EQUAL_INT(10, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(20, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(100, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(50, (int) r.size.y);

    // Full backing store 640x480 -> 1024x768
    r = gizlet_map_layer_rect_to_display(
        AA_RECT_FROM_COORDS(0, 0, 640, 480),
        VEC2F(640, 480),
        AA_RECT_FROM_COORDS(0, 0, 1024, 768)
    );
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(0, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(1024, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(768, (int) r.size.y);

    // Sub-rect with letterbox offset
    r = gizlet_map_layer_rect_to_display(
        AA_RECT_FROM_COORDS(320, 240, 320, 240),
        VEC2F(640, 480),
        AA_RECT_FROM_COORDS(0, 90, 720, 540)
    );
    TEST_ASSERT_EQUAL_INT(360, (int) r.offset.x);
    TEST_ASSERT_EQUAL_INT(360, (int) r.offset.y);
    TEST_ASSERT_EQUAL_INT(360, (int) r.size.x);
    TEST_ASSERT_EQUAL_INT(270, (int) r.size.y);
}

static void test_cursor_bounds_and_transform_with_logical_size(void) {
    struct tracer *tracer = tracer_new_with_stubs();
    TEST_ASSERT_NOT_NULL(tracer);
    struct frame_scheduler *scheduler = frame_scheduler_new(false, kDoubleBufferedVsync_PresentMode, NULL, NULL);
    TEST_ASSERT_NOT_NULL(scheduler);

    struct window *win = dummy_window_new(
        tracer,
        scheduler,
        kOpenGL_RendererType,
        NULL,
        NULL,
        VEC2I(1024, 768),
        false,
        0,
        0,
        60.0
    );
    TEST_ASSERT_NOT_NULL(win);
    TEST_ASSERT_TRUE(window_configure_logical_size(win, VEC2I(640, 480)));

    struct view_geometry geo = window_get_view_geometry(win);
    TEST_ASSERT_EQUAL_INT(640, (int) geo.view_size.x);
    TEST_ASSERT_EQUAL_INT(480, (int) geo.view_size.y);
    TEST_ASSERT_EQUAL_INT(1024, (int) geo.display_size.x);
    TEST_ASSERT_EQUAL_INT(768, (int) geo.display_size.y);

    // Display coordinate (800, 600) maps to logical view coordinate (500, 375).
    struct vec2f view_pt = transform_point(geo.display_to_view_transform, VEC2F(800.0, 600.0));
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 500.0f, (float) view_pt.x);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, 375.0f, (float) view_pt.y);

    struct compositor *comp = compositor_new(tracer, win);
    TEST_ASSERT_NOT_NULL(comp);

    // Hardware cursor moves in display coordinates and must not be clamped to view_size (640x480).
    compositor_set_cursor(comp, true, true, false, POINTER_KIND_NONE, true, VEC2F(900.0, 700.0));
    struct vec2i pos = window_get_cursor_pos(win);
    TEST_ASSERT_EQUAL_INT(900, pos.x);
    TEST_ASSERT_EQUAL_INT(700, pos.y);

    // Overshoot clamps to display_size (1024x768), not view_size.
    compositor_set_cursor(comp, false, false, false, POINTER_KIND_NONE, true, VEC2F(500.0, 500.0));
    pos = window_get_cursor_pos(win);
    TEST_ASSERT_EQUAL_INT(1024, pos.x);
    TEST_ASSERT_EQUAL_INT(768, pos.y);

    // Undershoot clamps to (0, 0).
    compositor_set_cursor(comp, false, false, false, POINTER_KIND_NONE, true, VEC2F(-2000.0, -2000.0));
    pos = window_get_cursor_pos(win);
    TEST_ASSERT_EQUAL_INT(0, pos.x);
    TEST_ASSERT_EQUAL_INT(0, pos.y);

    compositor_unref(comp);
    window_unref(win);
    frame_scheduler_unref(scheduler);
    tracer_unref(tracer);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_size_string);
    RUN_TEST(test_load_and_resolve_logical_size);
    RUN_TEST(test_aspect_fit_rect);
    RUN_TEST(test_map_layer_rect_to_display);
    RUN_TEST(test_cursor_bounds_and_transform_with_logical_size);
    return UNITY_END();
}

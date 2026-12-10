// SPDX-License-Identifier: MIT
/*
 * window object
 *
 * - a window is something where flutter graphics can be presented on.
 *
 * Copyright (c) 2022, Hannes Winkler <hanneswinkler2000@web.de>
 */

#define _GNU_SOURCE
#include "window.h"

#include <errno.h>
#include <stdlib.h>

#include <pthread.h>

#include <flutter_embedder.h>

#include "compositor_ng.h"
#include "cursor.h"
#include "flutter-pi.h"
#include "frame_scheduler.h"
#include "gizlet_config.h"
#include "gizlet_perf.h"
#include "modesetting.h"
#include "render_surface.h"
#include "surface.h"
#include "tracer.h"
#include "util/collection.h"
#include "util/logging.h"
#include "util/refcounting.h"

#include "config.h"

#ifdef HAVE_EGL_GLES2
    #include "egl_gbm_render_surface.h"
    #include "gl_renderer.h"
#endif

#ifdef HAVE_VULKAN
    #include "vk_gbm_render_surface.h"
    #include "vk_renderer.h"
#endif

struct window {
    pthread_mutex_t lock;
    refcount_t n_refs;

    /**
     * @brief Event tracing interface.
     *
     * Used to report timing information to the dart observatory.
     *
     */
    struct tracer *tracer;

    /**
     * @brief Manages the frame scheduling for this window.
     *
     */
    struct frame_scheduler *frame_scheduler;

    /**
     * @brief Refresh rate of the selected video mode / display.
     *
     */
    double refresh_rate;

    /**
     * @brief Flutter device pixel ratio (in the horizontal axis). Number of physical pixels per logical pixel.
     *
     * There are always 38 logical pixels per cm, or 96 per inch. This is roughly equivalent to DPI / 100.
     * A device pixel ratio of 1.0 is roughly a dpi of 96, which is the most common dpi for full-hd desktop displays.
     * To calculate this, the physical dimensions of the display are required. If there are no physical dimensions,
     * this will default to 1.0.
     */
    double pixel_ratio;

    /**
     * @brief Whether we have physical screen dimensions and @ref width_mm and @ref height_mm contain usable values.
     *
     */
    bool has_dimensions;

    /**
     * @brief Width, height of the display in millimeters.
     *
     */
    int width_mm, height_mm;

    /**
     * @brief The size of the view, as reported to flutter, in pixels.
     *
     * If no rotation and scaling is applied, this probably equals the display size.
     * For example, if flutter-pi should render at 1/2 the resolution of a full-hd display, this would be
     * 960x540 and the display size 1920x1080.
     */
    struct vec2f view_size;

    /**
     * @brief The backing-store render surface size in display orientation (equals view_size when rotation is 0/180,
     * swapped for 90/270).
     */
    struct vec2f surface_size;

    /**
     * @brief The actual size of the view on the display, pixels.
     *
     */
    struct vec2f display_size;

    /**
     * @brief Destination rectangle on the physical display where the render surface is scanned out.
     */
    struct aa_rect presentation_rect;

    /**
     * @brief Rotation-only root surface transform passed to Flutter Engine (excludes KMS display scaling).
     */
    struct mat3f surface_transform;

    /**
     * @brief The rotation we should apply to the flutter layers to present them on screen.
     */
    drm_plane_transform_t rotation;

    /**
     * @brief The current device orientation and the original (startup) device orientation.
     *
     * @ref original_orientation is kLandscapeLeft for displays that are more wide than high, and kPortraitUp for displays that are
     * more high than wide. Though this can also be anything else theoretically, if the user specifies weird combinations of rotation
     * and orientation via cmdline arguments.
     *
     * @ref orientation should always equal to rotating @ref original_orientation clock-wise by the angle in the @ref rotation field.
     */
    enum device_orientation orientation, original_orientation;

    /**
     * @brief Matrix for transforming display coordinates to view coordinates.
     *
     * For example for transforming pointer events (which are in the display coordinate space) to flutter coordinates.
     * Useful if for example flutter has specified a custom device orientation (for example kPortraitDown), in that case we of course
     * also need to transform the touch coords.
     *
     */
    struct mat3f display_to_view_transform;

    /**
     * @brief Matrix for transforming view coordinates to display coordinates.
     *
     * Can be used as a root surface transform, for fitting the flutter view into the desired display frame.
     *
     * Useful if for example flutter has specified a custom device orientation (for example kPortraitDown),
     * because we need to rotate the flutter view in that case.
     */
    struct mat3f view_to_display_transform;

    /**
     * @brief True if we should use a specific pixel format.
     *
     */
    bool has_forced_pixel_format;

    /**
     * @brief The forced pixel format if @ref has_forced_pixel_format is true.
     *
     */
    enum pixfmt forced_pixel_format;

    /**
     * @brief The current flutter layer composition that should be output on screen.
     *
     */
    struct fl_layer_composition *composition;

    /**
     * @brief KMS-specific fields if this is a KMS window.
     *
     */
    struct {
        struct drmdev *drmdev;
        struct drm_connector *connector;
        struct drm_encoder *encoder;
        struct drm_crtc *crtc;
        drmModeModeInfo *mode;

        bool should_apply_mode;

        const struct pointer_icon *pointer_icon;
        struct cursor_buffer *cursor;

        bool logged_cursor_plane_allocation_failed;
        bool has_cursor_plane;

        void *video_overlay_owner;
        bool video_overlay_presenting;
        uint32_t video_overlay_format;
        struct vec2i video_overlay_src_size;
        bool video_overlay_has_color_encoding;
        enum drm_color_encoding video_overlay_color_encoding;
        bool video_overlay_has_color_range;
        enum drm_color_range video_overlay_color_range;
    } kms;

    /**
     * @brief The type of rendering that should be used. (gl, vk)
     *
     */
    enum renderer_type renderer_type;

    /**
     * @brief The OpenGL renderer if OpenGL rendering should be used.
     *
     */
    struct gl_renderer *gl_renderer;

    /**
     * @brief The Vulkan renderer if Vulkan rendering should be used.
     *
     */
    struct vk_renderer *vk_renderer;

    /**
     * @brief Our main render surface, if we have one yet.
     *
     * Otherwise a new one should be created using the render surface interface.
     *
     */
    struct render_surface *render_surface;

#ifdef HAVE_EGL_GLES2
    /**
     * @brief The EGLSurface of this window, if any.
     *
     * Should be EGL_NO_SURFACE if this window is not associated with any EGL surface.
     * This is really just a workaround because flutter doesn't support arbitrary EGL surfaces as render targets right now.
     * (Just one global EGLSurface)
     *
     */
    EGLSurface egl_surface;
#endif

    /**
     * @brief Whether this window currently shows a mouse cursor.
     *
     */
    bool cursor_enabled;

    /**
     * @brief The position of the mouse cursor.
     *
     */
    struct vec2i cursor_pos;

    int (*push_composition)(struct window *window, struct fl_layer_composition *composition);
    struct render_surface *(*get_render_surface)(struct window *window, struct vec2i size);

#ifdef HAVE_EGL_GLES2
    bool (*has_egl_surface)(struct window *window);
    EGLSurface (*get_egl_surface)(struct window *window);
#endif

    int (*set_cursor_locked)(
        struct window *window,
        bool has_enabled,
        bool enabled,
        bool has_kind,
        enum pointer_kind kind,
        bool has_pos,
        struct vec2i pos
    );
    void (*deinit)(struct window *window);
};

void window_destroy(struct window *window);

DEFINE_STATIC_LOCK_OPS(window, lock)
DEFINE_REF_OPS(window, n_refs)

static void fill_view_matrices(
    drm_plane_transform_t transform,
    int display_width,
    int display_height,
    struct mat3f *display_to_view_transform_out,
    struct mat3f *view_to_display_transform_out
) {
    assert(PLANE_TRANSFORM_IS_ONLY_ROTATION(transform));

    if (transform.rotate_0) {
        *view_to_display_transform_out = MAT3F_TRANSLATION(0, 0);

        *display_to_view_transform_out = MAT3F_TRANSLATION(0, 0);
    } else if (transform.rotate_90) {
        *view_to_display_transform_out = MAT3F_ROTZ(90);
        view_to_display_transform_out->transX = display_width;

        *display_to_view_transform_out = MAT3F_ROTZ(-90);
        display_to_view_transform_out->transY = display_width;
    } else if (transform.rotate_180) {
        *view_to_display_transform_out = MAT3F_ROTZ(180);
        view_to_display_transform_out->transX = display_width;
        view_to_display_transform_out->transY = display_height;

        *display_to_view_transform_out = MAT3F_ROTZ(-180);
        display_to_view_transform_out->transX = display_width;
        display_to_view_transform_out->transY = display_height;
    } else if (transform.rotate_270) {
        *view_to_display_transform_out = MAT3F_ROTZ(270);
        view_to_display_transform_out->transY = display_height;

        *display_to_view_transform_out = MAT3F_ROTZ(-270);
        display_to_view_transform_out->transX = display_height;
    }
}

static void window_deinit(struct window *window);

static int window_init(
    // clang-format off
    struct window *window,
    struct tracer *tracer,
    struct frame_scheduler *scheduler,
    bool has_rotation, drm_plane_transform_t rotation,
    bool has_orientation, enum device_orientation orientation,
    int width, int height,
    bool has_dimensions, int width_mm, int height_mm,
    double refresh_rate,
    bool has_forced_pixel_format, enum pixfmt forced_pixel_format
    // clang-format on
) {
    enum device_orientation original_orientation;
    double pixel_ratio;

    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(tracer);
    ASSERT_NOT_NULL(scheduler);
    assert(!has_rotation || PLANE_TRANSFORM_IS_ONLY_ROTATION(rotation));
    assert(!has_orientation || ORIENTATION_IS_VALID(orientation));
    assert(!has_dimensions || (width_mm > 0 && height_mm > 0));

    if (has_dimensions == false) {
        LOG_DEBUG(
            "WARNING: display didn't provide valid physical dimensions. The device-pixel ratio will default "
            "to 1.0, which may not be the fitting device-pixel ratio for your display. \n"
            "Use the `-d` commandline parameter to specify the physical dimensions of your display.\n"
        );
        pixel_ratio = 1.0;
    } else {
        pixel_ratio = (10.0 * width) / (width_mm * 38.0);

        int horizontal_dpi = (int) (width / (width_mm / 25.4));
        int vertical_dpi = (int) (height / (height_mm / 25.4));

        if (horizontal_dpi != vertical_dpi) {
            // See https://github.com/flutter/flutter/issues/71865 for current status of this issue.
            LOG_DEBUG("INFO: display has non-square pixels. Non-square-pixels are not supported by flutter.\n");
        }
    }

    assert(!has_rotation || PLANE_TRANSFORM_IS_ONLY_ROTATION(rotation));

    if (width > height) {
        original_orientation = kLandscapeLeft;
    } else {
        original_orientation = kPortraitUp;
    }

    if (!has_rotation && !has_orientation) {
        rotation = PLANE_TRANSFORM_ROTATE_0;
        orientation = original_orientation;
        has_rotation = true;
        has_orientation = true;
    } else if (!has_orientation) {
        drm_plane_transform_t r = rotation;
        orientation = original_orientation;
        while (r.u64 != PLANE_TRANSFORM_ROTATE_0.u64) {
            orientation = ORIENTATION_ROTATE_CW(orientation);
            r = PLANE_TRANSFORM_ROTATE_CCW(r);
        }
        has_orientation = true;
    } else if (!has_rotation) {
        enum device_orientation o = orientation;
        rotation = PLANE_TRANSFORM_ROTATE_0;
        while (o != original_orientation) {
            rotation = PLANE_TRANSFORM_ROTATE_CW(rotation);
            o = ORIENTATION_ROTATE_CCW(o);
        }
        has_rotation = true;
    } else {
        enum device_orientation o = orientation;
        drm_plane_transform_t r = rotation;
        while (r.u64 != PLANE_TRANSFORM_ROTATE_0.u64) {
            r = PLANE_TRANSFORM_ROTATE_CCW(r);
            o = ORIENTATION_ROTATE_CCW(o);
        }

        if (ORIENTATION_IS_LANDSCAPE(o) && !(width >= height)) {
            LOG_DEBUG(
                "Explicit orientation and rotation given, but orientation is inconsistent with orientation. (display "
                "is more high than wide, but de-rotated orientation is landscape)\n"
            );
        } else if (ORIENTATION_IS_PORTRAIT(o) && !(height >= width)) {
            LOG_DEBUG(
                "Explicit orientation and rotation given, but orientation is inconsistent with orientation. (display "
                "is more wide than high, but de-rotated orientation is portrait)\n"
            );
        }

        original_orientation = o;
    }

    assert(has_orientation && has_rotation);

    fill_view_matrices(rotation, width, height, &window->display_to_view_transform, &window->view_to_display_transform);

    pthread_mutex_init(&window->lock, NULL);
    window->n_refs = REFCOUNT_INIT_1;
    window->tracer = tracer_ref(tracer);
    window->frame_scheduler = frame_scheduler_ref(scheduler);
    window->refresh_rate = refresh_rate;
    window->pixel_ratio = pixel_ratio;
    window->has_dimensions = has_dimensions;
    window->width_mm = width_mm;
    window->height_mm = height_mm;
    window->view_size = rotation.rotate_90 || rotation.rotate_270 ? VEC2F(height, width) : VEC2F(width, height);
    window->surface_size = VEC2F(width, height);
    window->display_size = VEC2F(width, height);
    window->presentation_rect = AA_RECT_FROM_COORDS(0, 0, width, height);
    window->surface_transform = window->view_to_display_transform;
    window->rotation = rotation;
    window->orientation = orientation;
    window->original_orientation = original_orientation;
    window->has_forced_pixel_format = has_forced_pixel_format;
    window->forced_pixel_format = forced_pixel_format;
    window->composition = NULL;
    memset(&window->kms, 0, sizeof window->kms);
    window->renderer_type = kOpenGL_RendererType;
    window->gl_renderer = NULL;
    window->vk_renderer = NULL;
    window->render_surface = NULL;
    window->cursor_enabled = false;
    window->cursor_pos = VEC2I(0, 0);
    window->push_composition = NULL;
    window->get_render_surface = NULL;
#ifdef HAVE_EGL_GLES2
    window->has_egl_surface = NULL;
    window->get_egl_surface = NULL;
#endif
    window->set_cursor_locked = NULL;
    window->deinit = window_deinit;
    return 0;
}

static void window_deinit(struct window *window) {
    // It's possible we're destroying the window before any frame was presented.
    if (window->composition != NULL) {
        fl_layer_composition_unref(window->composition);
    }

    frame_scheduler_unref(window->frame_scheduler);
    tracer_unref(window->tracer);
    pthread_mutex_destroy(&window->lock);
}

void window_destroy(struct window *window) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(window->deinit);

    window->deinit(window);
    free(window);
}

int window_push_composition(struct window *window, struct fl_layer_composition *composition) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(composition);
    ASSERT_NOT_NULL(window->push_composition);
    return window->push_composition(window, composition);
}

static void noop_fb_release(void *userdata) {
    (void) userdata;
}

static int probe_kms_plane_scaling(struct window *window, struct vec2i src_size, struct aa_rect dst_rect) {
    struct drmdev *drmdev = window->kms.drmdev;
    uint32_t gem_handle = 0;
    uint32_t pitch = 0;
    size_t buf_size = 0;
    uint32_t fb_id = 0;
    enum pixfmt fb_format = PIXFMT_XRGB8888;
    int ok;

    if (drmdev == NULL) {
        return 0;
    }
    if (!drmdev_supports_dumb_buffers(drmdev)) {
        return ENOTSUP;
    }

    ok = drmdev_create_dumb_buffer(drmdev, src_size.x, src_size.y, 32, &gem_handle, &pitch, &buf_size);
    if (ok != 0) {
        return ok;
    }

    fb_id = drmdev_add_fb(drmdev, (uint32_t) src_size.x, (uint32_t) src_size.y, fb_format, gem_handle, pitch, 0, false, 0);
    if (fb_id == 0) {
        fb_format = PIXFMT_ARGB8888;
        fb_id = drmdev_add_fb(drmdev, (uint32_t) src_size.x, (uint32_t) src_size.y, fb_format, gem_handle, pitch, 0, false, 0);
        if (fb_id == 0) {
            drmdev_destroy_dumb_buffer(drmdev, gem_handle);
            return EIO;
        }
    }

    struct kms_req_builder *builder = drmdev_create_request_builder(drmdev, window->kms.crtc->id);
    if (builder == NULL) {
        ok = ENOMEM;
        goto out_rm_fb;
    }

    ok = kms_req_builder_set_connector(builder, window->kms.connector->id);
    if (ok != 0) {
        goto out_unref_builder;
    }

    ok = kms_req_builder_set_mode(builder, window->kms.mode);
    if (ok != 0) {
        goto out_unref_builder;
    }

    ok = kms_req_builder_push_fb_layer(
        builder,
        &(const struct kms_fb_layer){
            .drm_fb_id = fb_id,
            .format = fb_format,
            .has_modifier = false,
            .modifier = 0,
            .src_x = 0,
            .src_y = 0,
            .src_w = ((int32_t) src_size.x) << 16,
            .src_h = ((int32_t) src_size.y) << 16,
            .dst_x = (int32_t) dst_rect.offset.x,
            .dst_y = (int32_t) dst_rect.offset.y,
            .dst_w = (uint32_t) dst_rect.size.x,
            .dst_h = (uint32_t) dst_rect.size.y,
            .has_rotation = true,
            .rotation = PLANE_TRANSFORM_ROTATE_0,
            .enforce_rotation = false,
            .has_in_fence_fd = false,
            .in_fence_fd = 0,
        },
        noop_fb_release,
        NULL,
        NULL,
        NULL
    );
    if (ok != 0) {
        goto out_unref_builder;
    }

    struct kms_req *req = kms_req_builder_build(builder);
    if (req == NULL) {
        ok = ENOMEM;
        goto out_unref_builder;
    }

    ok = kms_req_test(req);
    kms_req_unref(req);

out_unref_builder:
    kms_req_builder_unref(builder);

out_rm_fb:
    drmdev_rm_fb(drmdev, fb_id);
    drmdev_destroy_dumb_buffer(drmdev, gem_handle);
    return ok;
}

bool window_configure_logical_size(struct window *window, struct vec2i logical_size) {
    ASSERT_NOT_NULL(window);

    if (logical_size.x <= 0 || logical_size.y <= 0) {
        return false;
    }

    window_lock(window);

    if (window->render_surface != NULL) {
        LOG_ERROR("Cannot configure logical render size after render surface creation.\n");
        window_unlock(window);
        return false;
    }

    struct vec2i disp_size = VEC2I((int) window->display_size.x, (int) window->display_size.y);
    bool rotated = window->rotation.rotate_90 || window->rotation.rotate_270;
    struct vec2i surface_size_i = rotated ? VEC2I(logical_size.y, logical_size.x) : logical_size;

    if (surface_size_i.x == disp_size.x && surface_size_i.y == disp_size.y) {
        window_unlock(window);
        return true;
    }

    struct aa_rect pres_rect = gizlet_compute_aspect_fit_rect(surface_size_i, disp_size);
    if (pres_rect.size.x <= 0.0 || pres_rect.size.y <= 0.0) {
        window_unlock(window);
        return false;
    }

    if (window->kms.drmdev != NULL) {
        int probe_ok = probe_kms_plane_scaling(window, surface_size_i, pres_rect);
        if (probe_ok != 0) {
            LOG_ERROR(
                "DRM plane does not support hardware scaling from %dx%d to %dx%d (%s); "
                "falling back to native resolution %dx%d.\n",
                surface_size_i.x,
                surface_size_i.y,
                (int) pres_rect.size.x,
                (int) pres_rect.size.y,
                strerror(probe_ok),
                disp_size.x,
                disp_size.y
            );
            window_unlock(window);
            return false;
        }
    }

    struct mat3f surface_to_view, view_to_surface;
    fill_view_matrices(window->rotation, surface_size_i.x, surface_size_i.y, &surface_to_view, &view_to_surface);

    double sx = pres_rect.size.x / (double) surface_size_i.x;
    double sy = pres_rect.size.y / (double) surface_size_i.y;
    double inv_sx = (double) surface_size_i.x / pres_rect.size.x;
    double inv_sy = (double) surface_size_i.y / pres_rect.size.y;

    struct mat3f surface_to_display = {
        .scaleX = sx,
        .skewX = 0.0,
        .transX = pres_rect.offset.x,
        .skewY = 0.0,
        .scaleY = sy,
        .transY = pres_rect.offset.y,
        .pers0 = 0.0,
        .pers1 = 0.0,
        .pers2 = 1.0,
    };
    struct mat3f display_to_surface = {
        .scaleX = inv_sx,
        .skewX = 0.0,
        .transX = -pres_rect.offset.x * inv_sx,
        .skewY = 0.0,
        .scaleY = inv_sy,
        .transY = -pres_rect.offset.y * inv_sy,
        .pers0 = 0.0,
        .pers1 = 0.0,
        .pers2 = 1.0,
    };

    window->view_size = VEC2F(logical_size.x, logical_size.y);
    window->surface_size = VEC2F(surface_size_i.x, surface_size_i.y);
    window->presentation_rect = pres_rect;
    window->surface_transform = view_to_surface;
    window->view_to_display_transform = multiply_mat3f(surface_to_display, view_to_surface);
    window->display_to_view_transform = multiply_mat3f(surface_to_view, display_to_surface);
    if (window->has_dimensions) {
        window->pixel_ratio = (10.0 * window->surface_size.x) / (window->width_mm * 38.0);
    }

    LOG_DEBUG(
        "Configured logical render size %dx%d (surface %dx%d -> display %d,%d+%dx%d on %dx%d, dpr %.3f)\n",
        logical_size.x,
        logical_size.y,
        surface_size_i.x,
        surface_size_i.y,
        (int) pres_rect.offset.x,
        (int) pres_rect.offset.y,
        (int) pres_rect.size.x,
        (int) pres_rect.size.y,
        disp_size.x,
        disp_size.y,
        window->pixel_ratio
    );

    window_unlock(window);
    return true;
}

struct view_geometry window_get_view_geometry(struct window *window) {
    ASSERT_NOT_NULL(window);

    window_lock(window);
    struct view_geometry geometry = {
        .view_size = window->view_size,
        .surface_size = window->surface_size,
        .display_size = window->display_size,
        .presentation_rect = window->presentation_rect,
        .surface_transform = window->surface_transform,
        .display_to_view_transform = window->display_to_view_transform,
        .view_to_display_transform = window->view_to_display_transform,
        .device_pixel_ratio = window->pixel_ratio,
    };
    window_unlock(window);

    return geometry;
}

double window_get_refresh_rate(struct window *window) {
    ASSERT_NOT_NULL(window);

    return window->refresh_rate;
}

int window_get_next_vblank(struct window *window, uint64_t *next_vblank_ns_out) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(next_vblank_ns_out);
    (void) window;
    (void) next_vblank_ns_out;

    /// TODO: Implement
    UNIMPLEMENTED();

    return 0;
}

#ifdef HAVE_EGL_GLES2
bool window_has_egl_surface(struct window *window) {
    return window->has_egl_surface(window);
}

EGLSurface window_get_egl_surface(struct window *window) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(window->get_egl_surface);
    return window->get_egl_surface(window);
}
#endif

struct render_surface *window_get_render_surface(struct window *window, struct vec2i size) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(window->get_render_surface);
    return window->get_render_surface(window, size);
}

bool window_is_cursor_enabled(struct window *window) {
    bool enabled;

    ASSERT_NOT_NULL(window);

    window_lock(window);
    enabled = window->cursor_enabled;
    window_unlock(window);

    return enabled;
}

int window_set_cursor(
    // clang-format off
    struct window *window,
    bool has_enabled, bool enabled,
    bool has_kind, enum pointer_kind kind,
    bool has_pos, struct vec2i pos
    // clang-format on
) {
    int ok;

    ASSERT_NOT_NULL(window);

    window_lock(window);

    ok = window->set_cursor_locked(window, has_enabled, enabled, has_kind, kind, has_pos, pos);

    window_unlock(window);

    return ok;
}

struct cursor_buffer {
    refcount_t n_refs;

    const struct pointer_icon *icon;
    enum pixfmt format;
    int width, height;
    drm_plane_transform_t rotation;

    struct drmdev *drmdev;
    int drm_fb_id;
    struct gbm_bo *bo;

    struct vec2i hotspot;
};

static struct vec2i get_rotated_hotspot(const struct pointer_icon *icon, drm_plane_transform_t rotation) {
    struct vec2i size;
    struct vec2i hotspot;

    assert(PLANE_TRANSFORM_IS_ONLY_ROTATION(rotation));
    size = pointer_icon_get_size(icon);
    hotspot = pointer_icon_get_hotspot(icon);

    if (rotation.rotate_0) {
        return hotspot;
    } else if (rotation.rotate_90) {
        return VEC2I(size.y - hotspot.y - 1, hotspot.x);
    } else if (rotation.rotate_180) {
        return VEC2I(size.x - hotspot.x - 1, size.y - hotspot.y - 1);
    } else {
        ASSUME(rotation.rotate_270);
        return VEC2I(hotspot.y, size.x - hotspot.x - 1);
    }
}

static struct cursor_buffer *cursor_buffer_new(struct drmdev *drmdev, const struct pointer_icon *icon, drm_plane_transform_t rotation) {
    struct cursor_buffer *b;
    struct gbm_bo *bo;
    uint32_t fb_id;
    struct vec2i size, rotated_size;
    int ok;

    ASSERT_NOT_NULL(drmdev);
    assert(PLANE_TRANSFORM_IS_ONLY_ROTATION(rotation));

    size = pointer_icon_get_size(icon);
    rotated_size = size;

    b = malloc(sizeof *b);
    if (b == NULL) {
        return NULL;
    }

    if (rotation.rotate_90 || rotation.rotate_270) {
        rotated_size = vec2i_swap_xy(size);
    }

    bo = gbm_bo_create(
        drmdev_get_gbm_device(drmdev),
        rotated_size.x,
        rotated_size.y,
        get_pixfmt_info(PIXFMT_ARGB8888)->gbm_format,
        GBM_BO_USE_LINEAR | GBM_BO_USE_SCANOUT | GBM_BO_USE_WRITE | GBM_BO_USE_CURSOR
    );
    if (bo == NULL) {
        LOG_ERROR("Could not create GBM buffer for uploading mouse cursor icon. gbm_bo_create: %s\n", strerror(errno));
        goto fail_free_b;
    }

    if (gbm_bo_get_stride(bo) != rotated_size.x * 4) {
        LOG_ERROR("GBM BO has unsupported framebuffer stride %u, expected was: %d\n", gbm_bo_get_stride(bo), size.x * 4);
        goto fail_destroy_bo;
    }

    uint32_t *pixel_data = pointer_icon_dup_pixels(icon);
    if (pixel_data == NULL) {
        goto fail_destroy_bo;
    }

    if (rotation.rotate_0) {
        ok = gbm_bo_write(bo, pixel_data, gbm_bo_get_stride(bo) * size.y);
        if (ok != 0) {
            LOG_ERROR("Couldn't write cursor icon to GBM BO. gbm_bo_write: %s\n", strerror(errno));
            goto fail_free_duped_pixel_data;
        }
    } else {
        ASSUME(rotation.rotate_90 || rotation.rotate_180 || rotation.rotate_270);

        uint32_t *rotated = malloc(size.x * size.y * 4);
        if (rotated == NULL) {
            goto fail_free_duped_pixel_data;
        }

        for (int y = 0; y < size.y; y++) {
            for (int x = 0; x < size.x; x++) {
                int buffer_x, buffer_y;
                if (rotation.rotate_90) {
                    buffer_x = size.y - y - 1;
                    buffer_y = x;
                } else if (rotation.rotate_180) {
                    buffer_x = size.y - y - 1;
                    buffer_y = size.x - x - 1;
                } else {
                    ASSUME(rotation.rotate_270);
                    buffer_x = y;
                    buffer_y = size.x - x - 1;
                }

                int buffer_offset = rotated_size.x * buffer_y + buffer_x;
                int cursor_offset = size.x * y + x;

                rotated[buffer_offset] = pixel_data[cursor_offset];
            }
        }

        ok = gbm_bo_write(bo, rotated, gbm_bo_get_stride(bo) * rotated_size.y);

        free(rotated);

        if (ok != 0) {
            LOG_ERROR("Couldn't write rotated cursor icon to GBM BO. gbm_bo_write: %s\n", strerror(errno));
            goto fail_free_duped_pixel_data;
        }
    }

    free(pixel_data);

    fb_id = drmdev_add_fb(
        drmdev,
        rotated_size.x,
        rotated_size.y,
        PIXFMT_ARGB8888,
        gbm_bo_get_handle(bo).u32,
        gbm_bo_get_stride(bo),
        gbm_bo_get_offset(bo, 0),
        gbm_bo_get_modifier(bo) != DRM_FORMAT_MOD_INVALID,
        gbm_bo_get_modifier(bo)
    );
    if (fb_id == 0) {
        goto fail_destroy_bo;
    }

    b->n_refs = REFCOUNT_INIT_1;
    b->icon = icon;
    b->format = PIXFMT_ARGB8888;
    b->width = rotated_size.x;
    b->height = rotated_size.y;
    b->rotation = rotation;
    b->drmdev = drmdev_ref(drmdev);
    b->drm_fb_id = fb_id;
    b->bo = bo;
    b->hotspot = get_rotated_hotspot(icon, rotation);
    return b;

fail_free_duped_pixel_data:
    free(pixel_data);

fail_destroy_bo:
    gbm_bo_destroy(bo);

fail_free_b:
    free(b);
    return NULL;
}

static void cursor_buffer_destroy(struct cursor_buffer *buffer) {
    drmdev_rm_fb(buffer->drmdev, buffer->drm_fb_id);
    gbm_bo_destroy(buffer->bo);
    drmdev_unref(buffer->drmdev);
    free(buffer);
}

static void cursor_buffer_destroy_with_locked_drmdev(struct cursor_buffer *buffer) {
    drmdev_rm_fb_locked(buffer->drmdev, buffer->drm_fb_id);
    gbm_bo_destroy(buffer->bo);
    drmdev_unref(buffer->drmdev);
    free(buffer);
}

DEFINE_STATIC_REF_OPS(cursor_buffer, n_refs)

static void cursor_buffer_unref_with_locked_drmdev(void *userdata) {
    struct cursor_buffer *cursor;

    ASSERT_NOT_NULL(userdata);
    cursor = userdata;

    if (refcount_dec(&cursor->n_refs) == false) {
        cursor_buffer_destroy_with_locked_drmdev(cursor);
    }
}

static int select_mode(
    struct drmdev *drmdev,
    struct drm_connector **connector_out,
    struct drm_encoder **encoder_out,
    struct drm_crtc **crtc_out,
    drmModeModeInfo **mode_out,
    const char *desired_videomode
) {
    struct drm_connector *connector;
    struct drm_encoder *encoder;
    struct drm_crtc *crtc;
    drmModeModeInfo *mode, *mode_iter;
    int ok;

    // find any connected connector
    for_each_connector_in_drmdev(drmdev, connector) {
        if (connector->variable_state.connection_state == kConnected_DrmConnectionState) {
            break;
        }
    }

    if (connector == NULL) {
        LOG_ERROR("Could not find a connected connector!\n");
        return EINVAL;
    }

    mode = NULL;
    if (desired_videomode != NULL) {
        for_each_mode_in_connector(connector, mode_iter) {
            char *modeline = NULL, *modeline_nohz = NULL;

            ok = asprintf(&modeline, "%" PRIu16 "x%" PRIu16 "@%" PRIu32, mode_iter->hdisplay, mode_iter->vdisplay, mode_iter->vrefresh);
            if (ok < 0) {
                return ENOMEM;
            }

            ok = asprintf(&modeline_nohz, "%" PRIu16 "x%" PRIu16, mode_iter->hdisplay, mode_iter->vdisplay);
            if (ok < 0) {
                return ENOMEM;
            }

            if (streq(modeline, desired_videomode)) {
                // Probably a bit superfluos, but the refresh rate can still vary in the decimal places.
                if (mode == NULL || (mode_get_vrefresh(mode_iter) > mode_get_vrefresh(mode))) {
                    mode = mode_iter;
                }
            } else if (streq(modeline_nohz, desired_videomode)) {
                if (mode == NULL || (mode_get_vrefresh(mode_iter) > mode_get_vrefresh(mode))) {
                    mode = mode_iter;
                }
            }

            free(modeline);
            free(modeline_nohz);
        }

        if (mode == NULL) {
            LOG_ERROR("Didn't find a videomode matching \"%s\"! Falling back to display preferred mode.\n", desired_videomode);
        }
    }

    // Find the preferred mode (GPU drivers _should_ always supply a preferred mode, but of course, they don't)
    // Alternatively, find the mode with the highest width*height. If there are multiple modes with the same w*h,
    // prefer higher refresh rates. After that, prefer progressive scanout modes.
    if (mode == NULL) {
        for_each_mode_in_connector(connector, mode_iter) {
            if (mode_iter->type & DRM_MODE_TYPE_PREFERRED) {
                mode = mode_iter;
                break;
            } else if (mode == NULL) {
                mode = mode_iter;
            } else {
                int area = mode_iter->hdisplay * mode_iter->vdisplay;
                int old_area = mode->hdisplay * mode->vdisplay;

                if ((area > old_area) || ((area == old_area) && (mode_iter->vrefresh > mode->vrefresh)) ||
                    ((area == old_area) && (mode_iter->vrefresh == mode->vrefresh) && ((mode->flags & DRM_MODE_FLAG_INTERLACE) == 0))) {
                    mode = mode_iter;
                }
            }
        }

        if (mode == NULL) {
            LOG_ERROR("Could not find a preferred output mode!\n");
            return EINVAL;
        }
    }

    ASSERT_NOT_NULL(mode);

    // Find the encoder that's linked to the connector right now
    for_each_encoder_in_drmdev(drmdev, encoder) {
        if (encoder->encoder->encoder_id == connector->committed_state.encoder_id) {
            break;
        }
    }

    // Otherwise use use any encoder that the connector supports linking to
    if (encoder == NULL) {
        for (int i = 0; i < connector->n_encoders; i++, encoder = NULL) {
            for_each_encoder_in_drmdev(drmdev, encoder) {
                if (encoder->encoder->encoder_id == connector->encoders[i]) {
                    break;
                }
            }

            if (encoder->encoder->possible_crtcs) {
                // only use this encoder if there's a crtc we can use with it
                break;
            }
        }
    }

    if (encoder == NULL) {
        LOG_ERROR("Could not find a suitable DRM encoder.\n");
        return EINVAL;
    }

    // Find the CRTC that's currently linked to this encoder
    for_each_crtc_in_drmdev(drmdev, crtc) {
        if (crtc->id == encoder->encoder->crtc_id) {
            break;
        }
    }

    // Otherwise use any CRTC that this encoder supports linking to
    if (crtc == NULL) {
        for_each_crtc_in_drmdev(drmdev, crtc) {
            if (encoder->encoder->possible_crtcs & crtc->bitmask) {
                // find a CRTC that is possible to use with this encoder
                break;
            }
        }
    }

    if (crtc == NULL) {
        LOG_ERROR("Could not find a suitable DRM CRTC.\n");
        return EINVAL;
    }

    *connector_out = connector;
    *encoder_out = encoder;
    *crtc_out = crtc;
    *mode_out = mode;
    return 0;
}

static int kms_window_push_composition(struct window *window, struct fl_layer_composition *composition);
static struct render_surface *kms_window_get_render_surface(struct window *window, struct vec2i size);

#ifdef HAVE_EGL_GLES2
static bool kms_window_has_egl_surface(struct window *window);
static EGLSurface kms_window_get_egl_surface(struct window *window);
#endif

static void kms_window_deinit(struct window *window);
static int kms_window_set_cursor_locked(
    // clang-format off
    struct window *window,
    bool has_enabled, bool enabled,
    bool has_kind, enum pointer_kind kind,
    bool has_pos, struct vec2i pos
    // clang-format on
);

MUST_CHECK struct window *kms_window_new(
    // clang-format off
    struct tracer *tracer,
    struct frame_scheduler *scheduler,
    enum renderer_type renderer_type,
    struct gl_renderer *gl_renderer,
    struct vk_renderer *vk_renderer,
    bool has_rotation, drm_plane_transform_t rotation,
    bool has_orientation, enum device_orientation orientation,
    bool has_explicit_dimensions, int width_mm, int height_mm,
    bool has_forced_pixel_format, enum pixfmt forced_pixel_format,
    struct drmdev *drmdev,
    const char *desired_videomode
    // clang-format on
) {
    struct window *window;
    struct drm_connector *selected_connector;
    struct drm_encoder *selected_encoder;
    struct drm_crtc *selected_crtc;
    drmModeModeInfo *selected_mode;
    bool has_dimensions;
    int ok;

    ASSERT_NOT_NULL(drmdev);

#if !defined(HAVE_VULKAN)
    ASSUME(renderer_type != kVulkan_RendererType);
#endif

#if !defined(HAVE_EGL_GLES2)
    ASSUME(renderer_type != kOpenGL_RendererType);
#endif

    // if opengl --> gl_renderer != NULL && vk_renderer == NULL
    assert(renderer_type != kOpenGL_RendererType || (gl_renderer != NULL && vk_renderer == NULL));

    // if vulkan --> vk_renderer != NULL && gl_renderer == NULL
    assert(renderer_type != kVulkan_RendererType || (vk_renderer != NULL && gl_renderer == NULL));

    window = malloc(sizeof *window);
    if (window == NULL) {
        return NULL;
    }

    ok = select_mode(drmdev, &selected_connector, &selected_encoder, &selected_crtc, &selected_mode, desired_videomode);
    if (ok != 0) {
        goto fail_free_window;
    }

    if (has_explicit_dimensions) {
        has_dimensions = true;
    } else if (selected_connector->variable_state.width_mm % 10 || selected_connector->variable_state.height_mm % 10) {
        // as a heuristic, assume the physical dimensions are valid if they're not both multiples of 10.
        // dimensions like 160x90mm, 150x100mm are often bogus.
        has_dimensions = true;
        width_mm = selected_connector->variable_state.width_mm;
        height_mm = selected_connector->variable_state.height_mm;
    } else if (selected_connector->type == DRM_MODE_CONNECTOR_DSI
        && selected_connector->variable_state.width_mm == 0
        && selected_connector->variable_state.height_mm == 0) {
        // assume this is the official Raspberry Pi DSI display.
        has_dimensions = true;
        width_mm = 155;
        height_mm = 86;
    } else {
        has_dimensions = false;
    }

    ok = window_init(
        // clang-format off
        window,
        tracer,
        scheduler,
        has_rotation, rotation,
        has_orientation, orientation,
        selected_mode->hdisplay, selected_mode->vdisplay,
        has_dimensions, width_mm, height_mm,
        mode_get_vrefresh(selected_mode),
        has_forced_pixel_format, forced_pixel_format
        // clang-format on
    );
    if (ok != 0) {
        free(window);
        return NULL;
    }

    LOG_DEBUG_UNPREFIXED(
        "display mode:\n"
        "  resolution: %" PRIu16 " x %" PRIu16
        "\n"
        "  refresh rate: %fHz\n"
        "  physical size: %dmm x %dmm\n"
        "  flutter device pixel ratio: %f\n"
        "  pixel format: %s\n",
        selected_mode->hdisplay,
        selected_mode->vdisplay,
        mode_get_vrefresh(selected_mode),
        width_mm,
        height_mm,
        window->pixel_ratio,
        has_forced_pixel_format ? get_pixfmt_info(forced_pixel_format)->name : "(any)"
    );

    window->kms.drmdev = drmdev_ref(drmdev);
    window->kms.connector = selected_connector;
    window->kms.encoder = selected_encoder;
    window->kms.crtc = selected_crtc;
    window->kms.mode = selected_mode;
    window->kms.should_apply_mode = true;
    window->kms.cursor = NULL;
    window->kms.pointer_icon = NULL;
    window->renderer_type = renderer_type;
    if (gl_renderer != NULL) {
#ifdef HAVE_EGL_GLES2
        window->gl_renderer = gl_renderer_ref(gl_renderer);
#else
        UNREACHABLE();
#endif
    }
    if (vk_renderer != NULL) {
#ifdef HAVE_VULKAN
        window->vk_renderer = vk_renderer_ref(vk_renderer);
#else
        UNREACHABLE();
#endif
    } else {
        window->vk_renderer = NULL;
    }
    window->push_composition = kms_window_push_composition;
    window->get_render_surface = kms_window_get_render_surface;
#ifdef HAVE_EGL_GLES2
    window->has_egl_surface = kms_window_has_egl_surface;
    window->get_egl_surface = kms_window_get_egl_surface;
#endif
    window->deinit = kms_window_deinit;
    window->set_cursor_locked = kms_window_set_cursor_locked;
    return window;

fail_free_window:
    free(window);
    return NULL;
}

void kms_window_deinit(struct window *window) {
    /// TODO: Do we really need to do this?
    /*
    struct kms_req_builder *builder;
    struct kms_req *req;
    int ok;

    builder = drmdev_create_request_builder(window->kms.drmdev, window->kms.crtc->id);
    ASSERT_NOT_NULL(builder);

    ok = kms_req_builder_unset_mode(builder);
    ASSERT_EQUALS(ok, 0);

    req = kms_req_builder_build(builder);
    ASSERT_NOT_NULL(req);

    kms_req_builder_unref(builder);

    ok = kms_req_commit_blocking(req, NULL);
    ASSERT_EQUALS(ok, 0);
    (void) ok;

    kms_req_unref(req);
    */

    if (window->kms.cursor != NULL) {
        cursor_buffer_unref(window->kms.cursor);
    }
    if (window->render_surface != NULL) {
        surface_unref(CAST_SURFACE(window->render_surface));
    }
    if (window->gl_renderer != NULL) {
#ifdef HAVE_EGL_GLES2
        gl_renderer_unref(window->gl_renderer);
#else
        UNREACHABLE();
#endif
    }
    if (window->vk_renderer != NULL) {
#ifdef HAVE_VULKAN
        vk_renderer_unref(window->vk_renderer);
#else
        UNREACHABLE();
#endif
    }
    drmdev_unref(window->kms.drmdev);
    window_deinit(window);
}

struct frame {
    struct tracer *tracer;
    struct kms_req *req;
    bool unset_should_apply_mode_on_commit;
};

UNUSED static void on_scanout(struct drmdev *drmdev, uint64_t vblank_ns, void *userdata) {
    ASSERT_NOT_NULL(drmdev);
    (void) drmdev;
    (void) vblank_ns;
    (void) userdata;

    /// TODO: What should we do here?
}

static void on_present_frame(void *userdata) {
    struct frame *frame;
    int ok;

    ASSERT_NOT_NULL(userdata);

    frame = userdata;

    uint64_t commit_start_ns = gizlet_perf_enabled() ? gizlet_perf_now_ns() : 0;
    TRACER_BEGIN(frame->tracer, "kms_req_present");
    ok = kms_req_present(frame->req, NULL, NULL, NULL);
    TRACER_END(frame->tracer, "kms_req_present");

    if (ok != 0) {
        LOG_ERROR("Could not commit frame request.\n");
    } else if (gizlet_perf_enabled()) {
        uint64_t commit_end_ns = gizlet_perf_now_ns();
        gizlet_perf_record_present(commit_end_ns >= commit_start_ns ? commit_end_ns - commit_start_ns : 0);
    }

    tracer_unref(frame->tracer);
    kms_req_unref(frame->req);
    free(frame);
}

static void on_cancel_frame(void *userdata) {
    struct frame *frame;
    ASSERT_NOT_NULL(userdata);

    frame = userdata;

    tracer_unref(frame->tracer);
    kms_req_unref(frame->req);
    free(frame);
}

static int kms_window_push_composition_locked(struct window *window, struct fl_layer_composition *composition) {
    struct kms_req_builder *builder;
    struct kms_req *req;
    struct frame *frame;
    int ok;

    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(composition);

    // If flutter won't request frames (because the vsync callback is broken),
    // we'll wait here for the previous frame to be presented / rendered.
    // Otherwise the surface_swap_buffers at the bottom might allocate an
    // additional buffer and we'll potentially use more buffers than we're
    // trying to use.
    // if (!window->use_frame_requests) {
    //     TRACER_BEGIN(window->tracer, "window_request_frame_and_wait_for_begin");
    //     ok = window_request_frame_and_wait_for_begin(window);
    //     TRACER_END(window->tracer, "window_request_frame_and_wait_for_begin");
    //     if (ok != 0) {
    //         LOG_ERROR("Could not wait for frame begin.\n");
    //         return ok;
    //     }
    // }

    /// TODO: If we don't have new revisions, we don't need to scanout anything.
    fl_layer_composition_swap_ptrs(&window->composition, composition);

    if (window->kms.video_overlay_presenting) {
        return 0;
    }

    builder = drmdev_create_request_builder(window->kms.drmdev, window->kms.crtc->id);
    if (builder == NULL) {
        ok = ENOMEM;
        goto fail_unref_builder;
    }

    // We only set the mode once, at the first atomic request.
    if (window->kms.should_apply_mode) {
        ok = kms_req_builder_set_connector(builder, window->kms.connector->id);
        if (ok != 0) {
            LOG_ERROR("Couldn't select connector.\n");
            goto fail_unref_builder;
        }

        ok = kms_req_builder_set_mode(builder, window->kms.mode);
        if (ok != 0) {
            LOG_ERROR("Couldn't apply output mode.\n");
            goto fail_unref_builder;
        }
    }

    for (size_t i = 0; i < fl_layer_composition_get_n_layers(composition); i++) {
        struct fl_layer *layer = fl_layer_composition_peek_layer(composition, i);

        ok = surface_present_kms(layer->surface, &layer->props, builder);
        if (ok != 0) {
            LOG_ERROR("Couldn't present flutter layer on screen. surface_present_kms: %s\n", strerror(ok));
            goto fail_unref_builder;
        }
    }

    // add cursor infos
    if (window->kms.cursor != NULL) {
        ok = kms_req_builder_push_fb_layer(
            builder,
            &(const struct kms_fb_layer){
                .drm_fb_id = window->kms.cursor->drm_fb_id,
                .format = window->kms.cursor->format,
                .has_modifier = true,
                .modifier = DRM_FORMAT_MOD_LINEAR,
                .src_x = 0,
                .src_y = 0,
                .src_w = ((uint16_t) window->kms.cursor->width) << 16,
                .src_h = ((uint16_t) window->kms.cursor->height) << 16,
                .dst_x = window->cursor_pos.x - window->kms.cursor->hotspot.x,
                .dst_y = window->cursor_pos.y - window->kms.cursor->hotspot.y,
                .dst_w = window->kms.cursor->width,
                .dst_h = window->kms.cursor->height,

                .has_rotation = true,
                .rotation = PLANE_TRANSFORM_ROTATE_0,
                .enforce_rotation = false,

                .has_in_fence_fd = false,
                .in_fence_fd = 0,
                .prefer_cursor = true,
            },
            cursor_buffer_unref_with_locked_drmdev,
            NULL,
            window->kms.cursor,
            &window->kms.has_cursor_plane
        );
        if (ok != 0) {
            window->kms.has_cursor_plane = false;
            if (!window->kms.logged_cursor_plane_allocation_failed) {
                window->kms.logged_cursor_plane_allocation_failed = true;
                LOG_ERROR("Couldn't present cursor.\n");
            }
        } else {
            cursor_buffer_ref(window->kms.cursor);
        }
    }

    req = kms_req_builder_build(builder);
    if (req == NULL) {
        goto fail_unref_builder;
    }

    kms_req_builder_unref(builder);
    builder = NULL;

    frame = malloc(sizeof *frame);
    if (frame == NULL) {
        goto fail_unref_req;
    }

    frame->req = req;
    frame->tracer = tracer_ref(window->tracer);
    frame->unset_should_apply_mode_on_commit = window->kms.should_apply_mode;

    frame_scheduler_present_frame(window->frame_scheduler, on_present_frame, frame, on_cancel_frame);

    // if (window->present_mode == kDoubleBufferedVsync_PresentMode) {
    //     TRACER_BEGIN(window->tracer, "kms_req_builder_commit");
    //     ok = kms_req_commit(req, /* blocking: */ false);
    //     TRACER_END(window->tracer, "kms_req_builder_commit");
    //
    //     if (ok != 0) {
    //         LOG_ERROR("Could not commit frame request.\n");
    //         goto fail_unref_window2;
    //     }
    //
    //     if (window->set_set_mode) {
    //         window->set_mode = false;
    //         window->set_set_mode = false;
    //     }
    // } else {
    //     ASSERT_EQUALS(window->present_mode, kTripleBufferedVsync_PresentMode);
    //
    //     if (window->present_immediately) {
    //         TRACER_BEGIN(window->tracer, "kms_req_builder_commit");
    //         ok = kms_req_commit(req, /* blocking: */ false);
    //         TRACER_END(window->tracer, "kms_req_builder_commit");
    //
    //         if (ok != 0) {
    //             LOG_ERROR("Could not commit frame request.\n");
    //             goto fail_unref_window2;
    //         }
    //
    //         if (window->set_set_mode) {
    //             window->set_mode = false;
    //             window->set_set_mode = false;
    //         }
    //
    //         window->present_immediately = false;
    //     } else {
    //         if (window->next_frame != NULL) {
    //             /// FIXME: Call the release callbacks when the kms_req is destroyed, not when it's unrefed.
    //             /// Not sure this here will lead to the release callbacks being called multiple times.
    //             kms_req_call_release_callbacks(window->next_frame);
    //             kms_req_unref(window->next_frame);
    //         }
    //
    //         window->next_frame = kms_req_ref(req);
    //         window->set_set_mode = window->set_mode;
    //     }
    // }

    // KMS Req is committed now and drmdev keeps a ref
    // on it internally, so we don't need to keep this one.
    // kms_req_unref(req);

    // window_on_rendering_complete(window);

    return 0;

fail_unref_req:
    kms_req_unref(req);
    return ok;

fail_unref_builder:
    kms_req_builder_unref(builder);
    return ok;
}

static int kms_window_push_composition(struct window *window, struct fl_layer_composition *composition) {
    int ok;

    window_lock(window);

    ok = kms_window_push_composition_locked(window, composition);

    window_unlock(window);

    return ok;
}

int window_present_after_resume(struct window *window) {
    int ok = 0;

    ASSERT_NOT_NULL(window);

    if (window->push_composition != kms_window_push_composition) {
        return 0;
    }

    window_lock(window);

    // Whoever had the display meanwhile may have used the overlay plane. Show Flutter's last frame
    // now; the video player puts its overlay back with its next frame.
    window->kms.video_overlay_presenting = false;
    window->kms.video_overlay_format = 0;
    window->kms.video_overlay_src_size = VEC2I(0, 0);
    window->kms.video_overlay_has_color_encoding = false;
    window->kms.video_overlay_has_color_range = false;

    if (window->composition != NULL) {
        struct fl_layer_composition *composition = fl_layer_composition_ref(window->composition);
        ok = kms_window_push_composition_locked(window, composition);
        fl_layer_composition_unref(composition);
    }

    window_unlock(window);
    return ok;
}

static bool count_modifiers_for_pixel_format(
    UNUSED struct drm_plane *plane,
    UNUSED int index,
    enum pixfmt pixel_format,
    UNUSED uint64_t modifier,
    void *userdata
) {
    struct {
        enum pixfmt format;
        uint64_t *modifiers;
        size_t n_modifiers;
        int index;
    } *context = userdata;

    if (pixel_format == context->format) {
        context->n_modifiers++;
    }

    return true;
}

static bool extract_modifiers_for_pixel_format(
    UNUSED struct drm_plane *plane,
    UNUSED int index,
    enum pixfmt pixel_format,
    uint64_t modifier,
    void *userdata
) {
    struct {
        enum pixfmt format;
        uint64_t *modifiers;
        size_t n_modifiers;
        int index;
    } *context = userdata;

    if (pixel_format == context->format) {
        context->modifiers[context->index++] = modifier;
    }

    return true;
}

static struct render_surface *kms_window_get_render_surface_internal(struct window *window, bool has_size, UNUSED struct vec2i size) {
    struct render_surface *render_surface;

    ASSERT_NOT_NULL(window);

    if (window->render_surface != NULL) {
        return window->render_surface;
    }

    if (!has_size) {
        // Flutter wants a render surface, but hasn't told us the backing store dimensions yet.
        // Use the configured backing-store surface size (logical render size if configured,
        // otherwise native physical mode dimensions).
        LOG_DEBUG("Flutter requested render surface before supplying surface dimensions.\n");
        size = vec2f_round_to_integer(window->surface_size);
    }

    enum pixfmt pixel_format;
    if (window->has_forced_pixel_format) {
        pixel_format = window->forced_pixel_format;
    } else {
        // Actually, more devices support ARGB8888 might sometimes not be supported by devices,
        // for example for primary planes. But we can just cast ARGB8888 to XRGB8888 if we need to,
        // and ARGB8888 is still a good default choice because casting XRGB to ARGB might not work,
        // and sometimes we need alpha for overlay planes.
        // Also vulkan doesn't work with XRGB yet so we definitely need to use ARGB to vulkan too.
        pixel_format = PIXFMT_ARGB8888;
    }

    // Possibly populate this with the supported modifiers for this pixel format.
    // If no plane lists modifiers for this pixel format, this will be left at NULL,
    // and egl_gbm_render_surface_new... will create the GBM surface using usage flags
    // (GBM_USE_SCANOUT | GBM_USE_RENDER) instead.
    uint64_t *allowed_modifiers = NULL;
    size_t n_allowed_modifiers = 0;

    // For now just set the supported modifiers for the first plane that supports this pixel format
    // as the allowed modifiers.
    /// TODO: Find a way to rank pixel formats, maybe by number of planes that support them for scanout.
    {
        struct drm_plane *plane;
        for_each_plane_in_drmdev(window->kms.drmdev, plane) {
            if (!(plane->possible_crtcs & window->kms.crtc->bitmask)) {
                // Only query planes that are possible to connect to the CRTC we're using.
                continue;
            }

            if (plane->type != kPrimary_DrmPlaneType && plane->type != kOverlay_DrmPlaneType) {
                // We explicitly only look for primary and overlay planes.
                continue;
            }

            if (!plane->supports_modifiers) {
                // The plane does not have an IN_FORMATS property and does not support
                // explicit modifiers.
                //
                // Calling drm_plane_for_each_modified_format below will segfault.
                continue;
            }

            struct {
                enum pixfmt format;
                uint64_t *modifiers;
                size_t n_modifiers;
                int index;
            } context = {
                .format = pixel_format,
                .modifiers = NULL,
                .n_modifiers = 0,
                .index = 0,
            };

            // First, count the allowed modifiers for this pixel format.
            drm_plane_for_each_modified_format(plane, count_modifiers_for_pixel_format, &context);

            n_allowed_modifiers = context.n_modifiers;
            allowed_modifiers = calloc(n_allowed_modifiers, sizeof(*context.modifiers));
            context.modifiers = allowed_modifiers;

            // Next, fill context.modifiers with the allowed modifiers.
            drm_plane_for_each_modified_format(plane, extract_modifiers_for_pixel_format, &context);
            break;
        }
    }

    if (window->renderer_type == kOpenGL_RendererType) {
        // opengl
#ifdef HAVE_EGL_GLES2
    // EGL_NO_CONFIG_KHR is defined by EGL_KHR_no_config_context.
    #ifndef EGL_KHR_no_config_context
        #error "EGL header definitions for extension EGL_KHR_no_config_context are required."
    #endif

        struct egl_gbm_render_surface *egl_surface = egl_gbm_render_surface_new_with_egl_config(
            window->tracer,
            size,
            gl_renderer_get_gbm_device(window->gl_renderer),
            window->gl_renderer,
            pixel_format,
            EGL_NO_CONFIG_KHR,
            allowed_modifiers,
            n_allowed_modifiers
        );
        if (egl_surface == NULL) {
            LOG_ERROR("Couldn't create EGL GBM rendering surface.\n");
            render_surface = NULL;
        } else {
            render_surface = CAST_RENDER_SURFACE(egl_surface);
        }

#else
        UNREACHABLE();
#endif
    } else {
        ASSUME(window->renderer_type == kVulkan_RendererType);

        // vulkan
#ifdef HAVE_VULKAN
        struct vk_gbm_render_surface *vk_surface =
            vk_gbm_render_surface_new(window->tracer, size, drmdev_get_gbm_device(window->kms.drmdev), window->vk_renderer, pixel_format);
        if (vk_surface == NULL) {
            LOG_ERROR("Couldn't create Vulkan GBM rendering surface.\n");
            render_surface = NULL;
        } else {
            render_surface = CAST_RENDER_SURFACE(vk_surface);
        }
#else
        UNREACHABLE();
#endif
    }

    if (allowed_modifiers != NULL) {
        free(allowed_modifiers);
    }

    window->render_surface = render_surface;
    return render_surface;
}

static struct render_surface *kms_window_get_render_surface(struct window *window, struct vec2i size) {
    ASSERT_NOT_NULL(window);
    return kms_window_get_render_surface_internal(window, true, size);
}

#ifdef HAVE_EGL_GLES2
static bool kms_window_has_egl_surface(struct window *window) {
    if (window->renderer_type == kOpenGL_RendererType) {
        return window->render_surface != NULL;
    } else {
        return false;
    }
}

static EGLSurface kms_window_get_egl_surface(struct window *window) {
    if (window->renderer_type == kOpenGL_RendererType) {
        struct render_surface *render_surface = kms_window_get_render_surface_internal(window, false, VEC2I(0, 0));
        return egl_gbm_render_surface_get_egl_surface(CAST_EGL_GBM_RENDER_SURFACE(render_surface));
    } else {
        return EGL_NO_SURFACE;
    }
}
#endif

static int kms_window_set_cursor_locked(
    // clang-format off
    struct window *window,
    bool has_enabled, bool enabled,
    bool has_kind, enum pointer_kind kind,
    bool has_pos, struct vec2i pos
    // clang-format on
) {
    const struct pointer_icon *icon;
    struct cursor_buffer *cursor;

    if (has_kind) {
        if (window->kms.pointer_icon == NULL || pointer_icon_get_kind(window->kms.pointer_icon) != kind) {
            window->kms.pointer_icon = pointer_icon_for_details(kind, window->pixel_ratio);
            ASSERT_NOT_NULL(window->kms.pointer_icon);
        }
    }

    enabled = has_enabled ? enabled : window->cursor_enabled;
    icon = has_kind ? pointer_icon_for_details(kind, window->pixel_ratio) : window->kms.pointer_icon;
    pos = has_pos ? pos : window->cursor_pos;
    cursor = window->kms.cursor;

    if (enabled && icon == NULL) {
        // default to the arrow icon.
        icon = pointer_icon_for_details(POINTER_KIND_BASIC, window->pixel_ratio);
        ASSERT_NOT_NULL(icon);
    }

    if (window->kms.pointer_icon != icon) {
        window->kms.pointer_icon = icon;
    }

    if (enabled) {
        if (cursor == NULL || icon != cursor->icon) {
            cursor = cursor_buffer_new(window->kms.drmdev, window->kms.pointer_icon, window->rotation);
            if (cursor == NULL) {
                return EIO;
            }

            cursor_buffer_swap_ptrs(&window->kms.cursor, cursor);

            // cursor is created with refcount 1. cursor_buffer_swap_ptrs
            // increases refcount by one. deref here so we don't leak a
            // reference.
            cursor_buffer_unrefp(&cursor);

            // apply the new cursor icon & position by scanning out a new frame.
            window->cursor_pos = pos;
            if (window->composition != NULL) {
                kms_window_push_composition_locked(window, window->composition);
            }
        } else if (has_pos) {
            // apply the new cursor position using drmModeMoveCursor
            window->cursor_pos = pos;

            // if we have a hardware cursor plane, just move the cursor.
            // this is very fast and we can do that a lot of times per frame.
            //
            // if we don't have a hardware cursor plane, we need to do a full commit.
            // However, we can only do one commit per vsync, so if flutter also later
            // wants to present a frame, we wouldn't be able to present it. Even later
            // cursor movements in the same vsync interval we couldn't show on screen anymore.
            //
            // Mutter (GNOME's compositor) has an extra KMS cursor thread with high priority for that purpose.
            if (window->kms.has_cursor_plane) {
                drmdev_move_cursor(window->kms.drmdev, window->kms.crtc->id, vec2i_sub(pos, window->kms.cursor->hotspot));
            } else {
                // for now just don't do anything.
            }
        }
    } else {
        if (window->kms.cursor != NULL) {
            cursor_buffer_unrefp(&window->kms.cursor);
        }
    }

    window->cursor_enabled = enabled;
    return 0;
}

static int dummy_window_push_composition(struct window *window, struct fl_layer_composition *composition);
static struct render_surface *dummy_window_get_render_surface_internal(struct window *window, bool has_size, UNUSED struct vec2i size);
static struct render_surface *dummy_window_get_render_surface(struct window *window, struct vec2i size);

#ifdef HAVE_EGL_GLES2
static bool dummy_window_has_egl_surface(struct window *window);
static EGLSurface dummy_window_get_egl_surface(struct window *window);
#endif

static void dummy_window_deinit(struct window *window);
static int dummy_window_set_cursor_locked(
    // clang-format off
    struct window *window,
    bool has_enabled, bool enabled,
    bool has_kind, enum pointer_kind kind,
    bool has_pos, struct vec2i pos
    // clang-format on
);

MUST_CHECK struct window *dummy_window_new(
    // clang-format off
    struct tracer *tracer,
    struct frame_scheduler *scheduler,
    enum renderer_type renderer_type,
    struct gl_renderer *gl_renderer,
    struct vk_renderer *vk_renderer,
    struct vec2i size,
    bool has_explicit_dimensions, int width_mm, int height_mm,
    double refresh_rate
    // clang-format on
) {
    struct window *window;

    window = malloc(sizeof *window);
    if (window == NULL) {
        return NULL;
    }

    window_init(
        // clang-format off
        window,
        tracer,
        scheduler,
        false, PLANE_TRANSFORM_NONE,
        false, kLandscapeLeft,
        size.x, size.y,
        has_explicit_dimensions, width_mm, height_mm,
        refresh_rate,
        false, PIXFMT_RGB565
        // clang-format on
    );

    window->renderer_type = renderer_type;
    if (gl_renderer != NULL) {
#ifdef HAVE_EGL_GLES2
        window->gl_renderer = gl_renderer_ref(gl_renderer);
#else
        UNREACHABLE();
#endif
    }
    if (vk_renderer != NULL) {
#ifdef HAVE_VULKAN
        window->vk_renderer = vk_renderer_ref(vk_renderer);
#else
        UNREACHABLE();
#endif
    } else {
        window->vk_renderer = NULL;
    }
    window->push_composition = dummy_window_push_composition;
    window->get_render_surface = dummy_window_get_render_surface;
#ifdef HAVE_EGL_GLES2
    window->has_egl_surface = dummy_window_has_egl_surface;
    window->get_egl_surface = dummy_window_get_egl_surface;
#endif
    window->deinit = dummy_window_deinit;
    window->set_cursor_locked = dummy_window_set_cursor_locked;
    return window;
}

static int dummy_window_push_composition(struct window *window, struct fl_layer_composition *composition) {
    window_lock(window);

    /// TODO: Maybe allow to export the layer composition as an image, for testing purposes.
    (void) composition;

    window_unlock(window);

    return 0;
}

static struct render_surface *dummy_window_get_render_surface_internal(struct window *window, bool has_size, UNUSED struct vec2i size) {
    struct render_surface *render_surface;

    ASSERT_NOT_NULL(window);

    if (!has_size) {
        size = vec2f_round_to_integer(window->surface_size);
    }

    if (window->render_surface != NULL) {
        return window->render_surface;
    }

    if (window->renderer_type == kOpenGL_RendererType) {
        // opengl
#ifdef HAVE_EGL_GLES2
    // EGL_NO_CONFIG_KHR is defined by EGL_KHR_no_config_context.
    #ifndef EGL_KHR_no_config_context
        #error "EGL header definitions for extension EGL_KHR_no_config_context are required."
    #endif

        struct egl_gbm_render_surface *egl_surface = egl_gbm_render_surface_new_with_egl_config(
            window->tracer,
            size,
            gl_renderer_get_gbm_device(window->gl_renderer),
            window->gl_renderer,
            window->has_forced_pixel_format ? window->forced_pixel_format : PIXFMT_ARGB8888,
            EGL_NO_CONFIG_KHR,
            NULL,
            0
        );
        if (egl_surface == NULL) {
            LOG_ERROR("Couldn't create EGL GBM rendering surface.\n");
            render_surface = NULL;
        } else {
            render_surface = CAST_RENDER_SURFACE(egl_surface);
        }

#else
        UNREACHABLE();
#endif
    } else {
        ASSUME(window->renderer_type == kVulkan_RendererType);

        // vulkan
#ifdef HAVE_VULKAN
        UNIMPLEMENTED();
#else
        UNREACHABLE();
#endif
    }

    window->render_surface = render_surface;
    return render_surface;
}

static struct render_surface *dummy_window_get_render_surface(struct window *window, struct vec2i size) {
    ASSERT_NOT_NULL(window);
    return dummy_window_get_render_surface_internal(window, true, size);
}

#ifdef HAVE_EGL_GLES2
static bool dummy_window_has_egl_surface(struct window *window) {
    ASSERT_NOT_NULL(window);

    if (window->renderer_type == kOpenGL_RendererType) {
        return window->render_surface != NULL;
    } else {
        return false;
    }
}

static EGLSurface dummy_window_get_egl_surface(struct window *window) {
    ASSERT_NOT_NULL(window);

    if (window->renderer_type == kOpenGL_RendererType) {
        struct render_surface *render_surface = dummy_window_get_render_surface_internal(window, false, VEC2I(0, 0));
        return egl_gbm_render_surface_get_egl_surface(CAST_EGL_GBM_RENDER_SURFACE(render_surface));
    } else {
        return EGL_NO_SURFACE;
    }
}
#endif

static void dummy_window_deinit(struct window *window) {
    ASSERT_NOT_NULL(window);

    if (window->render_surface != NULL) {
        surface_unref(CAST_SURFACE(window->render_surface));
    }

    if (window->gl_renderer != NULL) {
#ifdef HAVE_EGL_GLES2
        gl_renderer_unref(window->gl_renderer);
#else
        UNREACHABLE();
#endif
    }

    if (window->vk_renderer != NULL) {
#ifdef HAVE_VULKAN
        vk_renderer_unref(window->vk_renderer);
#else
        UNREACHABLE();
#endif
    }

    window_deinit(window);
}

static int dummy_window_set_cursor_locked(
    // clang-format off
    struct window *window,
    bool has_enabled, bool enabled,
    bool has_kind, enum pointer_kind kind,
    bool has_pos, struct vec2i pos
    // clang-format on
) {
    ASSERT_NOT_NULL(window);

    (void) has_enabled;
    (void) enabled;
    (void) has_kind;
    (void) kind;

    if (has_pos) {
        window->cursor_pos = pos;
    }

    return 0;
}

struct vec2i window_get_cursor_pos(struct window *window) {
    ASSERT_NOT_NULL(window);

    window_lock(window);
    struct vec2i pos = window->cursor_pos;
    window_unlock(window);
    return pos;
}

struct drmdev *window_get_drmdev(struct window *window) {
    ASSERT_NOT_NULL(window);

    window_lock(window);
    struct drmdev *drmdev = window->kms.drmdev;
    window_unlock(window);
    return drmdev;
}

bool window_supports_video_overlay(struct window *window) {
    ASSERT_NOT_NULL(window);

    window_lock(window);
    bool supported = window->kms.drmdev != NULL && window->kms.crtc != NULL && window->kms.connector != NULL &&
                     window->kms.mode != NULL && !window->rotation.rotate_90 && !window->rotation.rotate_180 &&
                     !window->rotation.rotate_270;
    window_unlock(window);
    return supported;
}

void window_set_video_overlay_owner(struct window *window, void *owner, bool active) {
    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(owner);

    window_lock(window);
    if (active) {
        if (window->kms.video_overlay_owner != owner) {
            window->kms.video_overlay_owner = owner;
            window->kms.video_overlay_presenting = false;
            window->kms.video_overlay_format = 0;
            window->kms.video_overlay_src_size = VEC2I(0, 0);
            window->kms.video_overlay_has_color_encoding = false;
            window->kms.video_overlay_has_color_range = false;
        }
    } else if (window->kms.video_overlay_owner == owner) {
        bool was_presenting = window->kms.video_overlay_presenting;
        window->kms.video_overlay_owner = NULL;
        window->kms.video_overlay_presenting = false;
        window->kms.video_overlay_format = 0;
        window->kms.video_overlay_src_size = VEC2I(0, 0);
        window->kms.video_overlay_has_color_encoding = false;
        window->kms.video_overlay_has_color_range = false;

        if (was_presenting && window->kms.drmdev != NULL && window->composition != NULL) {
            struct fl_layer_composition *comp = fl_layer_composition_ref(window->composition);
            kms_window_push_composition_locked(window, comp);
            fl_layer_composition_unref(comp);
        }
    }
    window_unlock(window);
}

int window_present_video_overlay(
    struct window *window,
    void *owner,
    uint32_t fb_id,
    uint32_t drm_format,
    bool has_modifier,
    uint64_t modifier,
    struct vec2i src_size,
    bool has_color_encoding,
    enum drm_color_encoding color_encoding,
    bool has_color_range,
    enum drm_color_range color_range,
    kms_fb_release_cb_t release_cb,
    void *userdata
) {
    struct kms_req_builder *builder = NULL;
    struct kms_req *req = NULL;
    bool release_owned = false;
    int ok = 0;

    ASSERT_NOT_NULL(window);
    ASSERT_NOT_NULL(owner);

    window_lock(window);

    if (window->kms.drmdev == NULL || window->kms.crtc == NULL || window->kms.connector == NULL || window->kms.mode == NULL) {
        ok = ENOTSUP;
        goto fail_unlock;
    }

    if (window->rotation.rotate_90 || window->rotation.rotate_180 || window->rotation.rotate_270) {
        ok = ENOTSUP;
        goto fail_unlock;
    }

    if (window->kms.video_overlay_owner != owner) {
        ok = ECANCELED;
        goto fail_unlock;
    }

    if (drmdev_is_master_dropped(window->kms.drmdev)) {
        // In the background. Not a reason to give up on the overlay: the player presents its
        // retained frame again when the display comes back.
        ok = EAGAIN;
        goto fail_unlock;
    }

    if (fb_id == 0 || src_size.x <= 0 || src_size.y <= 0 || src_size.x > 16384 || src_size.y > 16384) {
        ok = EINVAL;
        goto fail_restore_unlock;
    }

    struct vec2i disp_size = VEC2I((int) window->display_size.x, (int) window->display_size.y);
    struct aa_rect dst_rect = gizlet_compute_aspect_fit_rect(src_size, disp_size);
    if (dst_rect.size.x <= 0.0 || dst_rect.size.y <= 0.0) {
        ok = EINVAL;
        goto fail_restore_unlock;
    }

    builder = drmdev_create_request_builder(window->kms.drmdev, window->kms.crtc->id);
    if (builder == NULL) {
        ok = ENOMEM;
        goto fail_restore_unlock;
    }

    if (window->kms.should_apply_mode) {
        ok = kms_req_builder_set_connector(builder, window->kms.connector->id);
        if (ok != 0) {
            goto fail_restore_unlock;
        }
        ok = kms_req_builder_set_mode(builder, window->kms.mode);
        if (ok != 0) {
            goto fail_restore_unlock;
        }
    }

    ok = kms_req_builder_push_fb_layer(
        builder,
        &(const struct kms_fb_layer){
            .drm_fb_id = fb_id,
            .format = PIXFMT_XRGB8888,
            .has_drm_format = true,
            .drm_format = drm_format,
            .has_modifier = has_modifier,
            .modifier = modifier,
            .src_x = 0,
            .src_y = 0,
            .src_w = (int32_t) (((uint32_t) src_size.x) << 16),
            .src_h = (int32_t) (((uint32_t) src_size.y) << 16),
            .dst_x = (int32_t) dst_rect.offset.x,
            .dst_y = (int32_t) dst_rect.offset.y,
            .dst_w = (int32_t) dst_rect.size.x,
            .dst_h = (int32_t) dst_rect.size.y,
            .has_rotation = true,
            .rotation = PLANE_TRANSFORM_ROTATE_0,
            .enforce_rotation = false,
            .has_in_fence_fd = false,
            .in_fence_fd = 0,
            .has_color_encoding = has_color_encoding,
            .color_encoding = color_encoding,
            .has_color_range = has_color_range,
            .color_range = color_range,
        },
        release_cb,
        NULL,
        userdata,
        NULL
    );
    if (ok != 0) {
        goto fail_restore_unlock;
    }
    release_owned = true;

    req = kms_req_builder_build(builder);
    kms_req_builder_unref(builder);
    builder = NULL;
    if (req == NULL) {
        ok = ENOMEM;
        goto fail_restore_unlock;
    }

    bool needs_probe = !window->kms.video_overlay_presenting || window->kms.video_overlay_format != drm_format ||
                       window->kms.video_overlay_src_size.x != src_size.x || window->kms.video_overlay_src_size.y != src_size.y ||
                       window->kms.video_overlay_has_color_encoding != has_color_encoding ||
                       (has_color_encoding && window->kms.video_overlay_color_encoding != color_encoding) ||
                       window->kms.video_overlay_has_color_range != has_color_range ||
                       (has_color_range && window->kms.video_overlay_color_range != color_range);
    if (needs_probe) {
        int test_ok = kms_req_test(req);
        if (test_ok == EBUSY && drmdev_is_master_dropped(window->kms.drmdev)) {
            // Went to the background just now; see above.
            test_ok = EAGAIN;
        }
        if (test_ok != 0) {
            LOG_DEBUG(
                "DRM video overlay probe rejected fourcc 0x%08" PRIx32 " (%dx%d -> %dx%d): %s\n",
                drm_format,
                src_size.x,
                src_size.y,
                (int) dst_rect.size.x,
                (int) dst_rect.size.y,
                strerror(test_ok)
            );
            ok = test_ok;
            goto fail_restore_unlock;
        }
    }

    uint64_t commit_start_ns = gizlet_perf_enabled() ? gizlet_perf_now_ns() : 0;
    ok = kms_req_present(req, NULL, NULL, NULL);
    if (ok != 0) {
        goto fail_restore_unlock;
    }

    if (gizlet_perf_enabled()) {
        uint64_t commit_end_ns = gizlet_perf_now_ns();
        gizlet_perf_record_present(commit_end_ns >= commit_start_ns ? commit_end_ns - commit_start_ns : 0);
    }

    window->kms.video_overlay_presenting = true;
    window->kms.video_overlay_format = drm_format;
    window->kms.video_overlay_src_size = src_size;
    window->kms.video_overlay_has_color_encoding = has_color_encoding;
    window->kms.video_overlay_color_encoding = color_encoding;
    window->kms.video_overlay_has_color_range = has_color_range;
    window->kms.video_overlay_color_range = color_range;

    window_unlock(window);
    kms_req_unref(req);
    return 0;

fail_restore_unlock:
    if (window->kms.video_overlay_presenting) {
        window->kms.video_overlay_presenting = false;
        window->kms.video_overlay_format = 0;
        window->kms.video_overlay_src_size = VEC2I(0, 0);
        window->kms.video_overlay_has_color_encoding = false;
        window->kms.video_overlay_has_color_range = false;
        if (window->composition != NULL) {
            struct fl_layer_composition *comp = fl_layer_composition_ref(window->composition);
            kms_window_push_composition_locked(window, comp);
            fl_layer_composition_unref(comp);
        }
    }

fail_unlock:
    window_unlock(window);
    if (req != NULL) {
        kms_req_unref(req);
    }
    if (builder != NULL) {
        kms_req_builder_unref(builder);
    }
    if (!release_owned && release_cb != NULL) {
        release_cb(userdata);
    }
    return ok;
}

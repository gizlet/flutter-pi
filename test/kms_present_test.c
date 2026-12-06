// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <unity.h>

struct mock_drm_state {
    int commit_calls;
    int test_calls;
    int blob_creates;
    int blob_destroys;
    int handle_event_calls;
    int close_calls;

    uint32_t last_commit_flags;
    uint32_t last_test_flags;
    int commit_error;
    int test_error;

    bool has_pending_event;
    void *pending_event_userdata;
    unsigned int pending_crtc_id;
    bool poll_ready;
};

static struct mock_drm_state g_mock;

static int mock_drmAuthMagic(int fd, drm_magic_t magic) {
    (void) fd;
    (void) magic;
    return 0;
}

static drmModeAtomicReqPtr mock_drmModeAtomicAlloc(void) {
    return (drmModeAtomicReqPtr) calloc(1, 16);
}

static drmModeAtomicReqPtr mock_drmModeAtomicDuplicate(drmModeAtomicReqPtr req) {
    (void) req;
    return (drmModeAtomicReqPtr) calloc(1, 16);
}

static void mock_drmModeAtomicFree(drmModeAtomicReqPtr req) {
    free(req);
}

static int mock_drmModeAtomicAddProperty(drmModeAtomicReqPtr req, uint32_t object_id, uint32_t property_id, uint64_t value) {
    (void) req;
    (void) object_id;
    (void) property_id;
    (void) value;
    return 1;
}

static int mock_drmModeCreatePropertyBlob(int fd, const void *data, size_t size, uint32_t *id) {
    (void) fd;
    (void) data;
    (void) size;
    g_mock.blob_creates++;
    *id = (uint32_t) (100 + g_mock.blob_creates);
    return 0;
}

static int mock_drmModeDestroyPropertyBlob(int fd, uint32_t id) {
    (void) fd;
    (void) id;
    g_mock.blob_destroys++;
    return 0;
}

static int mock_drmModeAtomicCommit(int fd, drmModeAtomicReqPtr req, uint32_t flags, void *user_data) {
    (void) fd;
    (void) req;

    if (flags & DRM_MODE_ATOMIC_TEST_ONLY) {
        g_mock.test_calls++;
        g_mock.last_test_flags = flags;
        if (g_mock.test_error != 0) {
            errno = g_mock.test_error;
            return -1;
        }
        return 0;
    }

    // Enforce the real Linux kernel rule: NONBLOCK | ALLOW_MODESET -> -EINVAL.
    if ((flags & DRM_MODE_ATOMIC_NONBLOCK) && (flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) {
        errno = EINVAL;
        return -1;
    }

    g_mock.commit_calls++;
    g_mock.last_commit_flags = flags;
    if (g_mock.commit_error != 0) {
        errno = g_mock.commit_error;
        return -1;
    }

    g_mock.has_pending_event = true;
    g_mock.pending_event_userdata = user_data;
    return 0;
}

static int mock_drmHandleEvent(int fd, drmEventContextPtr evctx) {
    g_mock.handle_event_calls++;
    if (!g_mock.has_pending_event) {
        errno = EAGAIN;
        return -1;
    }
    void *ud = g_mock.pending_event_userdata;
    g_mock.has_pending_event = false;
    g_mock.pending_event_userdata = NULL;
    evctx->page_flip_handler2(fd, 1, 10, 500000, g_mock.pending_crtc_id, ud);
    return 0;
}

static int mock_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    (void) timeout;
    if (nfds > 0 && g_mock.poll_ready && g_mock.has_pending_event) {
        fds[0].revents = POLLIN;
        return 1;
    }
    return 0;
}

#define drmAuthMagic mock_drmAuthMagic
#define drmModeAtomicAlloc mock_drmModeAtomicAlloc
#define drmModeAtomicDuplicate mock_drmModeAtomicDuplicate
#define drmModeAtomicFree mock_drmModeAtomicFree
#define drmModeAtomicAddProperty mock_drmModeAtomicAddProperty
#define drmModeCreatePropertyBlob mock_drmModeCreatePropertyBlob
#define drmModeDestroyPropertyBlob mock_drmModeDestroyPropertyBlob
#define drmModeAtomicCommit mock_drmModeAtomicCommit
#define drmHandleEvent mock_drmHandleEvent
#define poll mock_poll

#include "../src/modesetting.c"

#undef drmAuthMagic
#undef drmModeAtomicAlloc
#undef drmModeAtomicDuplicate
#undef drmModeAtomicFree
#undef drmModeAtomicAddProperty
#undef drmModeCreatePropertyBlob
#undef drmModeDestroyPropertyBlob
#undef drmModeAtomicCommit
#undef drmHandleEvent
#undef poll

static void mock_close_cb(int fd, void *fd_metadata, void *userdata) {
    (void) fd;
    (void) fd_metadata;
    (void) userdata;
    g_mock.close_calls++;
}

static struct drmdev *create_fake_drmdev(void) {
    struct drmdev *dev = calloc(1, sizeof *dev);
    TEST_ASSERT_NOT_NULL(dev);

    pthread_mutex_init(&dev->mutex, NULL);
    dev->n_refs = REFCOUNT_INIT_1;
    dev->fd = dup(0);
    dev->master_fd = 42;
    dev->event_fd = -1;
    dev->supports_atomic_modesetting = true;
    dev->supports_dumb_buffers = true;
    dev->interface.close = mock_close_cb;
    list_inithead(&dev->fbs);

    dev->n_connectors = 1;
    dev->connectors = calloc(1, sizeof *dev->connectors);
    dev->connectors[0].id = 10;
    dev->connectors[0].ids.crtc_id = 101;

    dev->n_crtcs = 1;
    dev->crtcs = calloc(1, sizeof *dev->crtcs);
    dev->crtcs[0].id = 20;
    dev->crtcs[0].bitmask = 1;
    dev->crtcs[0].index = 0;
    dev->crtcs[0].ids.active = 201;
    dev->crtcs[0].ids.mode_id = 202;

    dev->n_planes = 1;
    dev->planes = calloc(1, sizeof *dev->planes);
    dev->planes[0].id = 30;
    dev->planes[0].possible_crtcs = 1;
    dev->planes[0].type = kPrimary_DrmPlaneType;
    dev->planes[0].supported_formats[PIXFMT_XRGB8888] = true;
    dev->planes[0].supported_formats[PIXFMT_ARGB8888] = true;
    dev->planes[0].ids.fb_id = 301;
    dev->planes[0].ids.crtc_id = 302;
    dev->planes[0].ids.crtc_x = 303;
    dev->planes[0].ids.crtc_y = 304;
    dev->planes[0].ids.crtc_w = 305;
    dev->planes[0].ids.crtc_h = 306;
    dev->planes[0].ids.src_x = 307;
    dev->planes[0].ids.src_y = 308;
    dev->planes[0].ids.src_w = 309;
    dev->planes[0].ids.src_h = 310;

    g_mock.pending_crtc_id = 20;
    g_mock.poll_ready = true;
    return dev;
}

static void destroy_fake_drmdev(struct drmdev *dev) {
    if (dev->per_crtc_state[0].queued != NULL) {
        kms_req_unrefp(&dev->per_crtc_state[0].queued);
    }
    if (dev->per_crtc_state[0].last_flipped != NULL) {
        kms_req_unrefp(&dev->per_crtc_state[0].last_flipped);
    }
    if (dev->crtcs[0].committed_state.mode_blob != NULL) {
        drm_mode_blob_destroy(dev->crtcs[0].committed_state.mode_blob);
    }
    close(dev->fd);
    free(dev->planes);
    free(dev->crtcs);
    free(dev->connectors);
    pthread_mutex_destroy(&dev->mutex);
    free(dev);
}

struct fb_counter {
    int released;
    int scanned_out;
    int destroyed;
};

static void on_fb_release(void *userdata) {
    struct fb_counter *c = userdata;
    c->released++;
}

static void on_scanout_cb(struct drmdev *drmdev, uint64_t vblank_ns, void *userdata) {
    (void) drmdev;
    (void) vblank_ns;
    struct fb_counter *c = userdata;
    c->scanned_out++;
}

static void on_destroy_cb(void *userdata) {
    struct fb_counter *c = userdata;
    c->destroyed++;
}

static struct kms_req *build_frame_req(struct drmdev *dev, uint32_t fb_id, bool with_mode, struct fb_counter *counter) {
    struct kms_req_builder *builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_set_connector(builder, 10));
    if (with_mode) {
        drmModeModeInfo mode = { 0 };
        mode.hdisplay = 1024;
        mode.vdisplay = 768;
        TEST_ASSERT_EQUAL_INT(0, kms_req_builder_set_mode(builder, &mode));
    }
    struct kms_fb_layer layer = {
        .drm_fb_id = fb_id,
        .format = PIXFMT_XRGB8888,
        .has_modifier = false,
        .src_x = 0,
        .src_y = 0,
        .src_w = 640 << 16,
        .src_h = 480 << 16,
        .dst_x = 0,
        .dst_y = 0,
        .dst_w = 1024,
        .dst_h = 768,
        .has_rotation = true,
        .rotation = PLANE_TRANSFORM_ROTATE_0,
        .enforce_rotation = false,
    };
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_push_fb_layer(builder, &layer, on_fb_release, NULL, counter, NULL));
    struct kms_req *req = kms_req_builder_build(builder);
    kms_req_builder_unref(builder);
    return req;
}

void setUp(void) {
    memset(&g_mock, 0, sizeof g_mock);
}

void tearDown(void) {
}

static void test_modeset_runs_synchronously_then_nonblocking(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 }, f1 = { 0 };

    // Frame 0 requires modeset -> must NOT combine NONBLOCK | ALLOW_MODESET.
    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, on_scanout_cb, &f0, on_destroy_cb));
    kms_req_unref(req0);

    TEST_ASSERT_EQUAL_INT(1, g_mock.commit_calls);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_NONBLOCK) == 0);
    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(1, f0.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f0.destroyed);
    TEST_ASSERT_EQUAL_INT(0, f0.released);

    // Frame 1 has same mode -> commits non-blocking without ALLOW_MODESET.
    struct kms_req *req1 = build_frame_req(dev, 2, true, &f1);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req1, on_scanout_cb, &f1, on_destroy_cb));
    kms_req_unref(req1);

    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_ALLOW_MODESET) == 0);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_NONBLOCK) != 0);
    TEST_ASSERT_TRUE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(0, f1.scanned_out);

    // Complete page flip for Frame 1 -> releases Frame 0's FB.
    drmdev_lock(dev);
    TEST_ASSERT_EQUAL_INT(0, drmdev_on_modesetting_fd_ready_locked(dev));
    drmdev_unlock(dev);

    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(1, f0.released);
    TEST_ASSERT_EQUAL_INT(1, f1.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f1.destroyed);

    destroy_fake_drmdev(dev);
    TEST_ASSERT_EQUAL_INT(1, f1.released);
}

static void test_present_coalesces_queued_frames_and_promotes_on_flip(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 }, f1 = { 0 }, f2 = { 0 }, f3 = { 0 };

    // Initial modeset frame
    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, NULL, NULL, NULL));
    kms_req_unref(req0);
    TEST_ASSERT_EQUAL_INT(1, g_mock.commit_calls);

    // Frame 1 commits non-blocking (in flight)
    struct kms_req *req1 = build_frame_req(dev, 2, true, &f1);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req1, on_scanout_cb, &f1, on_destroy_cb));
    kms_req_unref(req1);
    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_TRUE(dev->per_crtc_state[0].flip_pending);

    // Frame 2 arrives while flip pending -> queued (no commit yet)
    struct kms_req *req2 = build_frame_req(dev, 3, true, &f2);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req2, on_scanout_cb, &f2, on_destroy_cb));
    kms_req_unref(req2);
    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_NOT_NULL(dev->per_crtc_state[0].queued);
    TEST_ASSERT_EQUAL_INT(0, f2.released);

    // Frame 3 arrives while flip still pending -> replaces Frame 2 and releases Frame 2 immediately
    struct kms_req *req3 = build_frame_req(dev, 4, true, &f3);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req3, on_scanout_cb, &f3, on_destroy_cb));
    kms_req_unref(req3);
    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, f2.released);
    TEST_ASSERT_EQUAL_INT(0, f2.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f2.destroyed);

    // Page flip completes for Frame 1 -> promotes Frame 3 immediately
    drmdev_lock(dev);
    TEST_ASSERT_EQUAL_INT(0, drmdev_on_modesetting_fd_ready_locked(dev));
    drmdev_unlock(dev);

    TEST_ASSERT_EQUAL_INT(3, g_mock.commit_calls);
    TEST_ASSERT_TRUE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_NULL(dev->per_crtc_state[0].queued);
    TEST_ASSERT_EQUAL_INT(1, f0.released);
    TEST_ASSERT_EQUAL_INT(1, f1.scanned_out);
    TEST_ASSERT_EQUAL_INT(0, f1.released);

    // Page flip completes for Frame 3 -> releases Frame 1
    drmdev_lock(dev);
    TEST_ASSERT_EQUAL_INT(0, drmdev_on_modesetting_fd_ready_locked(dev));
    drmdev_unlock(dev);

    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(1, f1.released);
    TEST_ASSERT_EQUAL_INT(1, f3.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f3.destroyed);

    destroy_fake_drmdev(dev);
}

static void test_kms_req_test_is_nondestructive(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 };

    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_test(req0));
    TEST_ASSERT_EQUAL_INT(1, g_mock.test_calls);
    TEST_ASSERT_EQUAL_INT(0, g_mock.commit_calls);
    TEST_ASSERT_TRUE((g_mock.last_test_flags & DRM_MODE_ATOMIC_TEST_ONLY) != 0);
    TEST_ASSERT_TRUE((g_mock.last_test_flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    TEST_ASSERT_FALSE(dev->crtcs[0].committed_state.has_mode);
    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(g_mock.blob_creates, g_mock.blob_destroys);

    g_mock.test_error = EINVAL;
    TEST_ASSERT_EQUAL_INT(EINVAL, kms_req_test(req0));
    TEST_ASSERT_EQUAL_INT(g_mock.blob_creates, g_mock.blob_destroys);

    kms_req_unref(req0);
    TEST_ASSERT_EQUAL_INT(1, f0.released);
    destroy_fake_drmdev(dev);
}

static void test_suspend_drops_queued_and_drains_inflight_flip(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 }, f1 = { 0 }, f2 = { 0 };

    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, NULL, NULL, NULL));
    kms_req_unref(req0);

    struct kms_req *req1 = build_frame_req(dev, 2, true, &f1);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req1, on_scanout_cb, &f1, on_destroy_cb));
    kms_req_unref(req1);

    struct kms_req *req2 = build_frame_req(dev, 3, true, &f2);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req2, on_scanout_cb, &f2, on_destroy_cb));
    kms_req_unref(req2);

    TEST_ASSERT_TRUE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_NOT_NULL(dev->per_crtc_state[0].queued);

    drmdev_suspend(dev);

    TEST_ASSERT_EQUAL_INT(1, g_mock.close_calls);
    TEST_ASSERT_EQUAL_INT(-1, dev->master_fd);
    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_NULL(dev->per_crtc_state[0].queued);
    // Queued frame was dropped without commit, in-flight frame was drained cleanly
    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_EQUAL_INT(1, f2.released);
    TEST_ASSERT_EQUAL_INT(0, f2.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f2.destroyed);
    TEST_ASSERT_EQUAL_INT(1, f1.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f1.destroyed);

    destroy_fake_drmdev(dev);
}

static void test_suspend_releases_inflight_req_on_poll_timeout(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 }, f1 = { 0 }, f2 = { 0 };

    // Initial synchronous modeset commit.
    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, NULL, NULL, NULL));
    kms_req_unref(req0);

    // Non-blocking commit stays in-flight; queued frame waits behind it.
    struct kms_req *req1 = build_frame_req(dev, 2, true, &f1);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req1, on_scanout_cb, &f1, on_destroy_cb));
    kms_req_unref(req1);

    struct kms_req *req2 = build_frame_req(dev, 3, true, &f2);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req2, on_scanout_cb, &f2, on_destroy_cb));
    kms_req_unref(req2);

    TEST_ASSERT_TRUE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_NOT_NULL(dev->per_crtc_state[0].pending_req);
    TEST_ASSERT_NOT_NULL(dev->per_crtc_state[0].queued);

    // Simulate page-flip event never arriving before poll timeout during suspend.
    g_mock.poll_ready = false;
    drmdev_suspend(dev);

    TEST_ASSERT_EQUAL_INT(1, g_mock.close_calls);
    TEST_ASSERT_EQUAL_INT(-1, dev->master_fd);
    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_NULL(dev->per_crtc_state[0].pending_req);
    TEST_ASSERT_NULL(dev->per_crtc_state[0].queued);
    // Both queued (f2) and orphaned in-flight (f1) requests must release their buffers and destroy callbacks.
    TEST_ASSERT_EQUAL_INT(1, f2.released);
    TEST_ASSERT_EQUAL_INT(0, f2.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f2.destroyed);
    TEST_ASSERT_EQUAL_INT(1, f1.released);
    TEST_ASSERT_EQUAL_INT(0, f1.scanned_out);
    TEST_ASSERT_EQUAL_INT(1, f1.destroyed);
    // f0 remains last_flipped, holding 1 ref to dev (+1 base ref = 2).
    TEST_ASSERT_EQUAL_INT(2, refcount_get_for_debug(&dev->n_refs));

    destroy_fake_drmdev(dev);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_modeset_runs_synchronously_then_nonblocking);
    RUN_TEST(test_present_coalesces_queued_frames_and_promotes_on_flip);
    RUN_TEST(test_kms_req_test_is_nondestructive);
    RUN_TEST(test_suspend_drops_queued_and_drains_inflight_flip);
    RUN_TEST(test_suspend_releases_inflight_req_on_poll_timeout);
    return UNITY_END();
}

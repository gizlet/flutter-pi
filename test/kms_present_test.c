// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm_fourcc.h>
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
    int prime_to_handle_calls;
    int add_fb2_calls;
    int rm_fb_calls;
    int gem_close_calls;

    int last_prime_to_handle_fd;
    int last_add_fb2_fd;
    int last_rm_fb_fd;
    int last_gem_close_fd;

    int prop_adds;
    uint32_t prop_ids[64];
    uint64_t prop_values[64];

    uint32_t last_commit_flags;
    uint32_t last_test_flags;
    uint32_t last_add_fb2_fourcc;
    uint32_t last_rm_fb_id;
    int commit_error;
    int test_error;
    int add_fb2_error;

    bool has_pending_event;
    void *pending_event_userdata;
    unsigned int pending_crtc_id;
    bool poll_ready;

    int drop_master_calls;
    int set_master_calls;
    int drop_master_error;
    int set_master_error;
    uint32_t kernel_plane_crtc_id;
    uint32_t kernel_plane_fb_id;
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
    if (g_mock.prop_adds < 64) {
        g_mock.prop_ids[g_mock.prop_adds] = property_id;
        g_mock.prop_values[g_mock.prop_adds] = value;
    }
    g_mock.prop_adds++;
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

static int mock_drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) {
    g_mock.last_prime_to_handle_fd = fd;
    g_mock.prime_to_handle_calls++;
    if (prime_fd < 0) {
        errno = EBADF;
        return -1;
    }
    // Same prime_fd maps to the same GEM handle, matching kernel behavior for single-buffer NV12.
    *handle = (uint32_t) (500 + prime_fd);
    return 0;
}

static int mock_drmModeAddFB2(
    int fd,
    uint32_t width,
    uint32_t height,
    uint32_t pixel_format,
    const uint32_t bo_handles[4],
    const uint32_t pitches[4],
    const uint32_t offsets[4],
    uint32_t *buf_id,
    uint32_t flags
) {
    (void) width;
    (void) height;
    (void) bo_handles;
    (void) pitches;
    (void) offsets;
    (void) flags;
    g_mock.last_add_fb2_fd = fd;
    g_mock.add_fb2_calls++;
    g_mock.last_add_fb2_fourcc = pixel_format;
    if (g_mock.add_fb2_error != 0) {
        errno = g_mock.add_fb2_error;
        return -g_mock.add_fb2_error;
    }
    *buf_id = (uint32_t) (900 + g_mock.add_fb2_calls);
    return 0;
}

static int mock_drmModeRmFB(int fd, uint32_t bufferId) {
    g_mock.last_rm_fb_fd = fd;
    g_mock.rm_fb_calls++;
    g_mock.last_rm_fb_id = bufferId;
    return 0;
}

static int mock_ioctl(int fd, unsigned long request, void *arg) {
    if (request == DRM_IOCTL_GEM_CLOSE) {
        struct drm_gem_close *req = arg;
        (void) req;
        g_mock.last_gem_close_fd = fd;
        g_mock.gem_close_calls++;
        return 0;
    }
    return 0;
}

static int mock_drmDropMaster(int fd) {
    (void) fd;
    g_mock.drop_master_calls++;
    if (g_mock.drop_master_error != 0) {
        errno = g_mock.drop_master_error;
        return -1;
    }
    return 0;
}

static int mock_drmSetMaster(int fd) {
    (void) fd;
    g_mock.set_master_calls++;
    if (g_mock.set_master_error != 0) {
        errno = g_mock.set_master_error;
        return -1;
    }
    return 0;
}

static drmModePlanePtr mock_drmModeGetPlane(int fd, uint32_t plane_id) {
    (void) fd;
    drmModePlanePtr plane = calloc(1, sizeof *plane);
    plane->plane_id = plane_id;
    plane->crtc_id = g_mock.kernel_plane_crtc_id;
    plane->fb_id = g_mock.kernel_plane_fb_id;
    return plane;
}

static void mock_drmModeFreePlane(drmModePlanePtr plane) {
    free(plane);
}

#define drmDropMaster mock_drmDropMaster
#define drmSetMaster mock_drmSetMaster
#define drmModeGetPlane mock_drmModeGetPlane
#define drmModeFreePlane mock_drmModeFreePlane
#define drmAuthMagic mock_drmAuthMagic
#define drmModeAtomicAlloc mock_drmModeAtomicAlloc
#define drmModeAtomicDuplicate mock_drmModeAtomicDuplicate
#define drmModeAtomicFree mock_drmModeAtomicFree
#define drmModeAtomicAddProperty mock_drmModeAtomicAddProperty
#define drmModeCreatePropertyBlob mock_drmModeCreatePropertyBlob
#define drmModeDestroyPropertyBlob mock_drmModeDestroyPropertyBlob
#define drmModeAtomicCommit mock_drmModeAtomicCommit
#define drmHandleEvent mock_drmHandleEvent
#define drmPrimeFDToHandle mock_drmPrimeFDToHandle
#define drmModeAddFB2 mock_drmModeAddFB2
#define drmModeRmFB mock_drmModeRmFB
#define ioctl mock_ioctl
#define poll mock_poll

#include "../src/modesetting.c"

#undef drmDropMaster
#undef drmSetMaster
#undef drmModeGetPlane
#undef drmModeFreePlane
#undef drmAuthMagic
#undef drmModeAtomicAlloc
#undef drmModeAtomicDuplicate
#undef drmModeAtomicFree
#undef drmModeAtomicAddProperty
#undef drmModeCreatePropertyBlob
#undef drmModeDestroyPropertyBlob
#undef drmModeAtomicCommit
#undef drmHandleEvent
#undef drmPrimeFDToHandle
#undef drmModeAddFB2
#undef drmModeRmFB
#undef ioctl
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
    pthread_mutex_init(&dev->prime_import_mutex, NULL);
    dev->n_refs = REFCOUNT_INIT_1;
    dev->fd = dup(0);
    dev->prime_import_fd = dup(0);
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
    if (dev->prime_import_fd >= 0) {
        close(dev->prime_import_fd);
    }
    free(dev->planes);
    free(dev->crtcs);
    free(dev->connectors);
    pthread_mutex_destroy(&dev->prime_import_mutex);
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

static void test_dmabuf_fourcc_fb_and_dedup_gem_close(void) {
    struct drmdev *dev = create_fake_drmdev();

    // NV12 in a single shared DMA-BUF fd (Y at offset 0, UV at offset 1280*720).
    int fds[4] = { 17, 17, -1, -1 };
    uint32_t pitches[4] = { 1280, 1280, 0, 0 };
    uint32_t offsets[4] = { 0, 1280 * 720, 0, 0 };

    uint32_t fb_id = drmdev_add_fb_from_dmabuf_fourcc(
        dev,
        1280,
        720,
        DRM_FORMAT_NV12,
        2,
        fds,
        pitches,
        offsets,
        false,
        NULL
    );
    TEST_ASSERT_NOT_EQUAL_UINT32(0, fb_id);
    TEST_ASSERT_EQUAL_INT(2, g_mock.prime_to_handle_calls);
    TEST_ASSERT_EQUAL_INT(1, g_mock.add_fb2_calls);
    TEST_ASSERT_EQUAL_UINT32(DRM_FORMAT_NV12, g_mock.last_add_fb2_fourcc);
    // Dedicated prime_import_fd must be used instead of Mesa/GBM's shared dev->fd.
    TEST_ASSERT_NOT_EQUAL_INT(dev->fd, dev->prime_import_fd);
    TEST_ASSERT_EQUAL_INT(dev->prime_import_fd, g_mock.last_prime_to_handle_fd);
    TEST_ASSERT_EQUAL_INT(dev->prime_import_fd, g_mock.last_add_fb2_fd);
    TEST_ASSERT_EQUAL_INT(dev->prime_import_fd, g_mock.last_gem_close_fd);
    // Deduplicated GEM handle must be closed exactly once, not twice.
    TEST_ASSERT_EQUAL_INT(1, g_mock.gem_close_calls);

    TEST_ASSERT_EQUAL_INT(0, drmdev_rm_fb_raw(dev, fb_id));
    TEST_ASSERT_EQUAL_INT(1, g_mock.rm_fb_calls);
    TEST_ASSERT_EQUAL_INT(dev->prime_import_fd, g_mock.last_rm_fb_fd);
    TEST_ASSERT_EQUAL_UINT32(fb_id, g_mock.last_rm_fb_id);

    // Distinct plane fds close both handles even when drmModeAddFB2 fails.
    g_mock.add_fb2_error = EINVAL;
    int two_fds[4] = { 18, 19, -1, -1 };
    uint32_t failed_fb = drmdev_add_fb_from_dmabuf_fourcc(
        dev,
        1280,
        720,
        DRM_FORMAT_NV12,
        2,
        two_fds,
        pitches,
        offsets,
        false,
        NULL
    );
    TEST_ASSERT_EQUAL_UINT32(0, failed_fb);
    TEST_ASSERT_EQUAL_INT(3, g_mock.gem_close_calls);

    destroy_fake_drmdev(dev);
}

static void test_raw_drm_format_overlay_plane_allocation(void) {
    struct drmdev *dev = create_fake_drmdev();
    free(dev->planes);

    // Configure Primary plane (RGB only) + Overlay plane (supports NV12).
    dev->n_planes = 2;
    dev->planes = calloc(2, sizeof *dev->planes);
    dev->planes[0].id = 30;
    dev->planes[0].possible_crtcs = 1;
    dev->planes[0].type = kPrimary_DrmPlaneType;
    dev->planes[0].supported_formats[PIXFMT_XRGB8888] = true;
    dev->planes[0].supported_drm_formats = (uint32_t[]){ DRM_FORMAT_XRGB8888 };
    dev->planes[0].n_supported_drm_formats = 1;

    dev->planes[1].id = 31;
    dev->planes[1].possible_crtcs = 1;
    dev->planes[1].type = kOverlay_DrmPlaneType;
    dev->planes[1].supported_drm_formats = (uint32_t[]){ DRM_FORMAT_NV12, DRM_FORMAT_XRGB8888 };
    dev->planes[1].n_supported_drm_formats = 2;

    struct fb_counter f = { 0 };
    struct kms_req_builder *builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    struct kms_fb_layer nv12_layer = {
        .drm_fb_id = 77,
        .format = PIXFMT_XRGB8888,
        .has_drm_format = true,
        .drm_format = DRM_FORMAT_NV12,
        .src_w = 1280 << 16,
        .src_h = 720 << 16,
        .dst_w = 1024,
        .dst_h = 576,
    };
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_push_fb_layer(builder, &nv12_layer, on_fb_release, NULL, &f, NULL));
    TEST_ASSERT_EQUAL_INT(1, builder->n_layers);
    TEST_ASSERT_EQUAL_UINT32(31, builder->layers[0].plane_id);
    kms_req_builder_unref(builder);
    TEST_ASSERT_EQUAL_INT(1, f.released);

    // Now allow NV12 on Primary plane (like RK3326 VOP WIN0) -> primary plane 30 is selected first.
    dev->planes[0].supported_drm_formats = (uint32_t[]){ DRM_FORMAT_XRGB8888, DRM_FORMAT_NV12 };
    dev->planes[0].n_supported_drm_formats = 2;
    builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_push_fb_layer(builder, &nv12_layer, on_fb_release, NULL, &f, NULL));
    TEST_ASSERT_EQUAL_UINT32(30, builder->layers[0].plane_id);
    kms_req_builder_unref(builder);
    TEST_ASSERT_EQUAL_INT(2, f.released);

    destroy_fake_drmdev(dev);
}

static bool mock_has_prop(uint32_t prop_id, uint64_t value) {
    int count = g_mock.prop_adds < 64 ? g_mock.prop_adds : 64;
    for (int i = 0; i < count; i++) {
        if (g_mock.prop_ids[i] == prop_id && g_mock.prop_values[i] == value) {
            return true;
        }
    }
    return false;
}

static void test_color_encoding_and_range_properties(void) {
    struct drmdev *dev = create_fake_drmdev();
    dev->planes[0].supported_drm_formats = (uint32_t[]){ DRM_FORMAT_NV12 };
    dev->planes[0].n_supported_drm_formats = 1;
    dev->planes[0].ids.color_encoding = 350;
    dev->planes[0].ids.color_range = 351;
    dev->planes[0].has_color_encoding = true;
    dev->planes[0].supported_color_encodings[kBt601_DrmColorEncoding] = true;
    dev->planes[0].color_encoding_values[kBt601_DrmColorEncoding] = 0;
    dev->planes[0].supported_color_encodings[kBt709_DrmColorEncoding] = true;
    dev->planes[0].color_encoding_values[kBt709_DrmColorEncoding] = 1;
    dev->planes[0].has_color_range = true;
    dev->planes[0].supported_color_ranges[kLimited_DrmColorRange] = true;
    dev->planes[0].color_range_values[kLimited_DrmColorRange] = 0;

    // Supported BT.709 + Limited range sets atomic properties cleanly.
    g_mock.prop_adds = 0;
    struct kms_req_builder *builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    struct kms_fb_layer bt709_layer = {
        .drm_fb_id = 88,
        .format = PIXFMT_XRGB8888,
        .has_drm_format = true,
        .drm_format = DRM_FORMAT_NV12,
        .src_w = 1280 << 16,
        .src_h = 720 << 16,
        .dst_w = 1024,
        .dst_h = 576,
        .has_color_encoding = true,
        .color_encoding = kBt709_DrmColorEncoding,
        .has_color_range = true,
        .color_range = kLimited_DrmColorRange,
    };
    struct fb_counter f = { 0 };
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_push_fb_layer(builder, &bt709_layer, on_fb_release, NULL, &f, NULL));
    TEST_ASSERT_TRUE(mock_has_prop(350, 1));
    TEST_ASSERT_TRUE(mock_has_prop(351, 0));
    kms_req_builder_unref(builder);
    TEST_ASSERT_EQUAL_INT(1, f.released);

    // Unsupported BT.2020 must fail with ENOTSUP so caller falls back to EGL.
    builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    struct kms_fb_layer bt2020_layer = bt709_layer;
    bt2020_layer.color_encoding = kBt2020_DrmColorEncoding;
    TEST_ASSERT_EQUAL_INT(ENOTSUP, kms_req_builder_push_fb_layer(builder, &bt2020_layer, on_fb_release, NULL, &f, NULL));
    kms_req_builder_unref(builder);

    // Unsupported Full Range must also fail with ENOTSUP.
    builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    struct kms_fb_layer full_range_layer = bt709_layer;
    full_range_layer.color_range = kFull_DrmColorRange;
    TEST_ASSERT_EQUAL_INT(ENOTSUP, kms_req_builder_push_fb_layer(builder, &full_range_layer, on_fb_release, NULL, &f, NULL));
    kms_req_builder_unref(builder);

    // Plane without COLOR_ENCODING/COLOR_RANGE still accepts default BT.601 + Limited.
    dev->planes[0].has_color_encoding = false;
    dev->planes[0].has_color_range = false;
    builder = drmdev_create_request_builder(dev, 20);
    TEST_ASSERT_NOT_NULL(builder);
    struct kms_fb_layer bt601_layer = bt709_layer;
    bt601_layer.color_encoding = kBt601_DrmColorEncoding;
    bt601_layer.color_range = kLimited_DrmColorRange;
    TEST_ASSERT_EQUAL_INT(0, kms_req_builder_push_fb_layer(builder, &bt601_layer, on_fb_release, NULL, &f, NULL));
    kms_req_builder_unref(builder);
    TEST_ASSERT_EQUAL_INT(2, f.released);

    destroy_fake_drmdev(dev);
}

static void test_drop_master_keeps_kms_untouched_until_set_master(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 }, f1 = { 0 }, f2 = { 0 };

    // First frame does the modeset and leaves a page flip in flight.
    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, on_scanout_cb, &f0, on_destroy_cb));
    kms_req_unref(req0);
    TEST_ASSERT_EQUAL_INT(1, g_mock.commit_calls);
    TEST_ASSERT_TRUE(dev->crtcs[0].committed_state.has_mode);

    // Going to the background drains the flip, then gives up master.
    TEST_ASSERT_EQUAL_INT(0, drmdev_drop_master(dev));
    TEST_ASSERT_EQUAL_INT(1, g_mock.drop_master_calls);
    TEST_ASSERT_TRUE(drmdev_is_master_dropped(dev));
    TEST_ASSERT_FALSE(dev->per_crtc_state[0].flip_pending);
    TEST_ASSERT_EQUAL_INT(1, f0.scanned_out);

    // Dropping again is a no-op.
    TEST_ASSERT_EQUAL_INT(0, drmdev_drop_master(dev));
    TEST_ASSERT_EQUAL_INT(1, g_mock.drop_master_calls);

    // While dropped, frames are dropped without any KMS call and their buffers are released.
    struct kms_req *req1 = build_frame_req(dev, 2, true, &f1);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req1, on_scanout_cb, &f1, on_destroy_cb));
    TEST_ASSERT_EQUAL_INT(1, f1.destroyed);
    TEST_ASSERT_EQUAL_INT(EBUSY, kms_req_test(req1));
    TEST_ASSERT_EQUAL_INT(EBUSY, kms_req_commit_blocking(req1, NULL));
    kms_req_unref(req1);
    TEST_ASSERT_EQUAL_INT(1, f1.released);
    TEST_ASSERT_EQUAL_INT(0, drmdev_move_cursor(dev, 20, VEC2I(1, 1)));
    TEST_ASSERT_EQUAL_INT(1, g_mock.commit_calls);
    TEST_ASSERT_EQUAL_INT(0, g_mock.test_calls);
    TEST_ASSERT_EQUAL_INT(1, g_mock.blob_creates);

    // Someone else left its framebuffer on our primary plane meanwhile.
    g_mock.kernel_plane_crtc_id = 20;
    g_mock.kernel_plane_fb_id = 77;

    TEST_ASSERT_EQUAL_INT(0, drmdev_set_master(dev));
    TEST_ASSERT_EQUAL_INT(1, g_mock.set_master_calls);
    TEST_ASSERT_FALSE(drmdev_is_master_dropped(dev));
    TEST_ASSERT_FALSE(dev->crtcs[0].committed_state.has_mode);
    TEST_ASSERT_EQUAL_UINT32(77, dev->planes[0].committed_state.fb_id);

    // The next frame is a full, synchronous modeset again.
    struct kms_req *req2 = build_frame_req(dev, 3, true, &f2);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req2, on_scanout_cb, &f2, on_destroy_cb));
    kms_req_unref(req2);
    TEST_ASSERT_EQUAL_INT(2, g_mock.commit_calls);
    TEST_ASSERT_EQUAL_INT(2, g_mock.blob_creates);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_ALLOW_MODESET) != 0);
    TEST_ASSERT_TRUE((g_mock.last_commit_flags & DRM_MODE_ATOMIC_NONBLOCK) == 0);
    TEST_ASSERT_TRUE(dev->crtcs[0].committed_state.has_mode);

    drmdev_drop_master(dev);
    destroy_fake_drmdev(dev);
}

static void test_failed_drop_master_keeps_the_display(void) {
    struct drmdev *dev = create_fake_drmdev();
    struct fb_counter f0 = { 0 };

    g_mock.drop_master_error = EPERM;
    TEST_ASSERT_EQUAL_INT(EPERM, drmdev_drop_master(dev));
    TEST_ASSERT_FALSE(drmdev_is_master_dropped(dev));

    struct kms_req *req0 = build_frame_req(dev, 1, true, &f0);
    TEST_ASSERT_EQUAL_INT(0, kms_req_present(req0, on_scanout_cb, &f0, on_destroy_cb));
    kms_req_unref(req0);
    TEST_ASSERT_EQUAL_INT(1, g_mock.commit_calls);

    // set_master without a drop is a no-op.
    TEST_ASSERT_EQUAL_INT(0, drmdev_set_master(dev));
    TEST_ASSERT_EQUAL_INT(0, g_mock.set_master_calls);

    g_mock.drop_master_error = 0;
    drmdev_drop_master(dev);
    destroy_fake_drmdev(dev);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_modeset_runs_synchronously_then_nonblocking);
    RUN_TEST(test_present_coalesces_queued_frames_and_promotes_on_flip);
    RUN_TEST(test_kms_req_test_is_nondestructive);
    RUN_TEST(test_suspend_drops_queued_and_drains_inflight_flip);
    RUN_TEST(test_suspend_releases_inflight_req_on_poll_timeout);
    RUN_TEST(test_dmabuf_fourcc_fb_and_dedup_gem_close);
    RUN_TEST(test_raw_drm_format_overlay_plane_allocation);
    RUN_TEST(test_color_encoding_and_range_properties);
    RUN_TEST(test_drop_master_keeps_kms_untouched_until_set_master);
    RUN_TEST(test_failed_drop_master_keeps_the_display);
    return UNITY_END();
}

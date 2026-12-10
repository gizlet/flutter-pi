// SPDX-License-Identifier: MIT
/*
 * Tests for the Gizlet audio registry (src/gizlet_audio.c): the music volume is multiplied into
 * every registered pipeline, and `output` reopens the audio device of running pipelines.
 *
 * Uses a fake ALSA-like audio sink that counts how often its device is opened.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <string.h>
#include <unistd.h>

#include <gst/audio/gstaudiosink.h>
#include <gst/gst.h>

#include <unity.h>

#include "gizlet_audio.h"

/*
 * Fake audio sink
 */

static gint g_opens, g_closes, g_writes;

typedef struct {
    GstAudioSink parent;
    gint bytes_per_second;
} FakeAudioSink;

typedef struct {
    GstAudioSinkClass parent_class;
} FakeAudioSinkClass;

GType fake_audio_sink_get_type(void);
G_DEFINE_TYPE(FakeAudioSink, fake_audio_sink, GST_TYPE_AUDIO_SINK)

static gboolean fake_open(GstAudioSink *sink) {
    (void) sink;
    g_atomic_int_inc(&g_opens);
    return TRUE;
}

static gboolean fake_close(GstAudioSink *sink) {
    (void) sink;
    g_atomic_int_inc(&g_closes);
    return TRUE;
}

static gboolean fake_prepare(GstAudioSink *sink, GstAudioRingBufferSpec *spec) {
    FakeAudioSink *self = (FakeAudioSink *) sink;
    self->bytes_per_second = GST_AUDIO_INFO_BPF(&spec->info) * GST_AUDIO_INFO_RATE(&spec->info);
    return TRUE;
}

static gboolean fake_unprepare(GstAudioSink *sink) {
    (void) sink;
    return TRUE;
}

static gint fake_write(GstAudioSink *sink, gpointer data, guint length) {
    FakeAudioSink *self = (FakeAudioSink *) sink;
    (void) data;
    g_atomic_int_inc(&g_writes);
    // Play in real time like a sound card would.
    if (self->bytes_per_second > 0) {
        g_usleep((gulong) ((guint64) length * G_USEC_PER_SEC / (guint64) self->bytes_per_second));
    }
    return (gint) length;
}

static guint fake_delay(GstAudioSink *sink) {
    (void) sink;
    return 0;
}

static void fake_reset(GstAudioSink *sink) {
    (void) sink;
}

static void fake_audio_sink_class_init(FakeAudioSinkClass *klass) {
    GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
    GstAudioSinkClass *sink_class = GST_AUDIO_SINK_CLASS(klass);
    static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE(
        "sink",
        GST_PAD_SINK,
        GST_PAD_ALWAYS,
        GST_STATIC_CAPS("audio/x-raw, format=S16LE, layout=interleaved, rate=[1, 192000], channels=[1, 2]")
    );

    gst_element_class_add_static_pad_template(element_class, &sink_template);
    gst_element_class_set_static_metadata(element_class, "Fake audio sink", "Sink/Audio", "Counts device opens", "Gizlet");

    sink_class->open = fake_open;
    sink_class->close = fake_close;
    sink_class->prepare = fake_prepare;
    sink_class->unprepare = fake_unprepare;
    sink_class->write = fake_write;
    sink_class->delay = fake_delay;
    sink_class->reset = fake_reset;
}

static void fake_audio_sink_init(FakeAudioSink *self) {
    self->bytes_per_second = 0;
}

/*
 * Helpers
 */

static bool wait_until(gint *counter, gint at_least, GstElement *pipeline) {
    GstBus *bus = gst_element_get_bus(pipeline);
    bool reached = false;

    for (int i = 0; i < 300; i++) {
        GstMessage *error = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
        if (error != NULL) {
            GError *err = NULL;
            gst_message_parse_error(error, &err, NULL);
            TEST_FAIL_MESSAGE(err != NULL ? err->message : "pipeline error");
        }
        if (g_atomic_int_get(counter) >= at_least) {
            reached = true;
            break;
        }
        g_usleep(10 * 1000);
    }

    gst_object_unref(bus);
    return reached;
}

static GstElement *upstream_of(GstElement *element) {
    GstPad *pad = gst_element_get_static_pad(element, "sink");
    GstPad *peer = gst_pad_get_peer(pad);
    GstElement *parent = peer != NULL ? gst_pad_get_parent_element(peer) : NULL;
    if (peer != NULL) {
        gst_object_unref(peer);
    }
    gst_object_unref(pad);
    return parent;
}

void setUp(void) {
    g_atomic_int_set(&g_opens, 0);
    g_atomic_int_set(&g_closes, 0);
    g_atomic_int_set(&g_writes, 0);
    gizlet_audio_set_music_volume(1.0);
}

void tearDown(void) {
}

/*
 * Tests
 */

static void test_volume_element_is_inserted_and_multiplied(void) {
    GstElement *pipeline = gst_parse_launch("audiotestsrc ! audioconvert name=convert ! fakeaudiosink_gizlet name=sink", NULL);
    TEST_ASSERT_NOT_NULL(pipeline);
    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");

    struct gizlet_audio_player *player = gizlet_audio_player_new(pipeline);
    TEST_ASSERT_NOT_NULL(player);
    TEST_ASSERT_EQUAL_UINT(1, gizlet_audio_player_get_n_volume_targets(player));

    GstElement *volume = upstream_of(sink);
    TEST_ASSERT_NOT_NULL(volume);
    TEST_ASSERT_EQUAL_STRING("volume", GST_OBJECT_NAME(gst_element_get_factory(volume)));
    GstElement *convert = upstream_of(volume);
    TEST_ASSERT_EQUAL_STRING("convert", GST_ELEMENT_NAME(convert));

    double value = -1;
    g_object_get(volume, "volume", &value, NULL);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 1.0, value);

    gizlet_audio_player_set_volume(player, 0.8);
    gizlet_audio_set_music_volume(0.5);
    g_object_get(volume, "volume", &value, NULL);
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.4, value);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.5, gizlet_audio_get_music_volume());

    // Out of range values are clamped.
    gizlet_audio_player_set_volume(player, 3.0);
    gizlet_audio_set_music_volume(-1.0);
    g_object_get(volume, "volume", &value, NULL);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.0, value);

    // Players registered later get the current music volume too.
    gizlet_audio_set_music_volume(0.25);
    GstElement *pipeline2 = gst_parse_launch("audiotestsrc ! audioconvert ! fakeaudiosink_gizlet name=sink", NULL);
    struct gizlet_audio_player *player2 = gizlet_audio_player_new(pipeline2);
    GstElement *sink2 = gst_bin_get_by_name(GST_BIN(pipeline2), "sink");
    GstElement *volume2 = upstream_of(sink2);
    g_object_get(volume2, "volume", &value, NULL);
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.25, value);

    // A pipeline without audio sink has nothing to apply the volume to.
    GstElement *video_only = gst_parse_launch("videotestsrc ! fakesink", NULL);
    struct gizlet_audio_player *player3 = gizlet_audio_player_new(video_only);
    TEST_ASSERT_EQUAL_UINT(0, gizlet_audio_player_get_n_volume_targets(player3));

    gizlet_audio_player_destroy(player3);
    gizlet_audio_player_destroy(player2);
    gizlet_audio_player_destroy(player);
    gst_object_unref(volume2);
    gst_object_unref(sink2);
    gst_object_unref(convert);
    gst_object_unref(volume);
    gst_object_unref(sink);
    gst_object_unref(video_only);
    gst_object_unref(pipeline2);
    gst_object_unref(pipeline);
}

static void test_stream_volume_pipeline_uses_its_own_volume(void) {
    GstElement *playbin = gst_element_factory_make("playbin", NULL);
    if (playbin == NULL) {
        TEST_IGNORE_MESSAGE("playbin not available");
    }
    gst_object_ref_sink(playbin);

    struct gizlet_audio_player *player = gizlet_audio_player_new(playbin);
    TEST_ASSERT_EQUAL_UINT(1, gizlet_audio_player_get_n_volume_targets(player));

    gizlet_audio_set_music_volume(0.5);
    gizlet_audio_player_set_volume(player, 0.5);
    double value = -1;
    g_object_get(playbin, "volume", &value, NULL);
    TEST_ASSERT_DOUBLE_WITHIN(1e-6, 0.25, value);

    gizlet_audio_player_destroy(player);
    gst_object_unref(playbin);
}

static void test_output_reopens_device_of_playing_pipeline(void) {
    GstElement *pipeline =
        gst_parse_launch("audiotestsrc is-live=true samplesperbuffer=441 ! audioconvert ! fakeaudiosink_gizlet name=sink", NULL);
    TEST_ASSERT_NOT_NULL(pipeline);
    struct gizlet_audio_player *player = gizlet_audio_player_new(pipeline);

    // Not open yet: nothing to reopen.
    gizlet_audio_reopen_outputs();
    TEST_ASSERT_EQUAL_INT(0, g_atomic_int_get(&g_opens));

    TEST_ASSERT_NOT_EQUAL(GST_STATE_CHANGE_FAILURE, gst_element_set_state(pipeline, GST_STATE_PLAYING));
    TEST_ASSERT_TRUE(wait_until(&g_writes, 5, pipeline));
    TEST_ASSERT_EQUAL_INT(1, g_atomic_int_get(&g_opens));

    gizlet_audio_reopen_outputs();
    TEST_ASSERT_TRUE_MESSAGE(wait_until(&g_opens, 2, pipeline), "device was not reopened");
    TEST_ASSERT_EQUAL_INT(1, g_atomic_int_get(&g_closes));

    // Playback goes on on the reopened device and the pipeline gets back to PLAYING.
    gint writes = g_atomic_int_get(&g_writes);
    TEST_ASSERT_TRUE_MESSAGE(wait_until(&g_writes, writes + 10, pipeline), "no audio after reopening");
    GstState state = GST_STATE_NULL;
    gst_element_get_state(pipeline, &state, NULL, 2 * GST_SECOND);
    TEST_ASSERT_EQUAL_INT(GST_STATE_PLAYING, state);

    // It still reaches the sink through the volume element.
    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    GstElement *volume = upstream_of(sink);
    TEST_ASSERT_EQUAL_STRING("volume", GST_OBJECT_NAME(gst_element_get_factory(volume)));

    gst_element_set_state(pipeline, GST_STATE_NULL);
    gizlet_audio_player_destroy(player);
    gst_object_unref(volume);
    gst_object_unref(sink);
    gst_object_unref(pipeline);
}

static void test_output_reopens_device_of_ready_pipeline_right_away(void) {
    GstElement *pipeline = gst_parse_launch("audiotestsrc ! audioconvert ! fakeaudiosink_gizlet name=sink", NULL);
    struct gizlet_audio_player *player = gizlet_audio_player_new(pipeline);

    gst_element_set_state(pipeline, GST_STATE_READY);
    TEST_ASSERT_EQUAL_INT(1, g_atomic_int_get(&g_opens));

    gizlet_audio_reopen_outputs();
    TEST_ASSERT_EQUAL_INT(2, g_atomic_int_get(&g_opens));
    TEST_ASSERT_EQUAL_INT(1, g_atomic_int_get(&g_closes));

    GstElement *sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    GstState state = GST_STATE_NULL;
    gst_element_get_state(sink, &state, NULL, 0);
    TEST_ASSERT_EQUAL_INT(GST_STATE_READY, state);

    // An unregistered pipeline is left alone.
    gizlet_audio_player_destroy(player);
    gizlet_audio_reopen_outputs();
    TEST_ASSERT_EQUAL_INT(2, g_atomic_int_get(&g_opens));

    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(sink);
    gst_object_unref(pipeline);
}

int main(int argc, char **argv) {
    gst_init(&argc, &argv);
    gst_element_register(NULL, "fakeaudiosink_gizlet", GST_RANK_NONE, fake_audio_sink_get_type());

    UNITY_BEGIN();
    RUN_TEST(test_volume_element_is_inserted_and_multiplied);
    RUN_TEST(test_stream_volume_pipeline_uses_its_own_volume);
    RUN_TEST(test_output_reopens_device_of_playing_pipeline);
    RUN_TEST(test_output_reopens_device_of_ready_pipeline_right_away);
    return UNITY_END();
}

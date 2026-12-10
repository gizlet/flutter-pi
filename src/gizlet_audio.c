// SPDX-License-Identifier: MIT
/*
 * Gizlet audio output registry
 *
 * See gizlet_audio.h.
 */

#define _GNU_SOURCE

#include "gizlet_audio.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <gst/audio/streamvolume.h>

#include "util/logging.h"

struct gizlet_audio_player {
    GstElement *pipeline;
    /// Elements whose "volume" property carries app volume x music volume.
    GPtrArray *volume_targets;
    double volume;
};

static pthread_mutex_t registry_lock = PTHREAD_MUTEX_INITIALIZER;
static GPtrArray *registry = NULL;
static double music_volume = 1.0;

static double clamp01(double value) {
    if (!isfinite(value) || value < 0.0) {
        return 0.0;
    }
    return value > 1.0 ? 1.0 : value;
}

static bool is_audio_sink(GstElement *element) {
    const char *klass = gst_element_class_get_metadata(GST_ELEMENT_GET_CLASS(element), GST_ELEMENT_METADATA_KLASS);
    return klass != NULL && strstr(klass, "Sink") != NULL && strstr(klass, "Audio") != NULL;
}

/// True if no element between @p element and @p pipeline is an audio sink (autoaudiosink's
/// alsasink child is not "outermost", autoaudiosink is).
static bool is_outermost(GstElement *element, GstElement *pipeline) {
    GstObject *parent = gst_object_get_parent(GST_OBJECT(element));
    bool outermost = true;

    while (parent != NULL && parent != GST_OBJECT(pipeline)) {
        if (GST_IS_ELEMENT(parent) && is_audio_sink(GST_ELEMENT(parent))) {
            outermost = false;
        }
        GstObject *next = gst_object_get_parent(parent);
        gst_object_unref(parent);
        parent = next;
    }
    if (parent != NULL) {
        gst_object_unref(parent);
    }
    return outermost;
}

/// The outermost audio sinks anywhere in @p pipeline, each with a reference.
static GPtrArray *find_audio_sinks(GstElement *pipeline) {
    GPtrArray *sinks = g_ptr_array_new_with_free_func(gst_object_unref);

    if (!GST_IS_BIN(pipeline)) {
        if (is_audio_sink(pipeline)) {
            g_ptr_array_add(sinks, gst_object_ref(pipeline));
        }
        return sinks;
    }

    GstIterator *it = gst_bin_iterate_recurse(GST_BIN(pipeline));
    GValue item = G_VALUE_INIT;
    bool done = false;

    while (!done) {
        switch (gst_iterator_next(it, &item)) {
            case GST_ITERATOR_OK: {
                GstElement *element = g_value_get_object(&item);
                if (is_audio_sink(element) && is_outermost(element, pipeline)) {
                    g_ptr_array_add(sinks, gst_object_ref(element));
                }
                g_value_reset(&item);
                break;
            }
            case GST_ITERATOR_RESYNC:
                g_ptr_array_set_size(sinks, 0);
                gst_iterator_resync(it);
                break;
            case GST_ITERATOR_ERROR:
            case GST_ITERATOR_DONE:
            default: done = true; break;
        }
    }

    g_value_unset(&item);
    gst_iterator_free(it);
    return sinks;
}

/// Puts a `volume` element between @p sink and whatever feeds it. Returns it (with a reference) or NULL.
static GstElement *insert_volume_before(GstElement *sink) {
    GstPad *sinkpad = NULL, *peer = NULL, *volume_sink = NULL, *volume_src = NULL;
    GstObject *parent = NULL;
    GstElement *volume = NULL;

    sinkpad = gst_element_get_static_pad(sink, "sink");
    if (sinkpad == NULL) {
        LOG_ERROR("Audio sink %s has no \"sink\" pad, so the music volume can't be applied to it.\n", GST_ELEMENT_NAME(sink));
        goto out;
    }

    peer = gst_pad_get_peer(sinkpad);
    if (peer == NULL) {
        LOG_ERROR(
            "Audio sink %s is not linked yet, so the music volume can't be applied to it. Put a converter like "
            "audioconvert in front of it.\n",
            GST_ELEMENT_NAME(sink)
        );
        goto out;
    }

    parent = gst_object_get_parent(GST_OBJECT(sink));
    if (parent == NULL || !GST_IS_BIN(parent)) {
        goto out;
    }

    volume = gst_element_factory_make("volume", NULL);
    if (volume == NULL) {
        LOG_ERROR("Couldn't create a GStreamer volume element (gst-plugins-base missing?). Music volume won't apply.\n");
        goto out;
    }

    gst_object_ref_sink(volume);
    if (!gst_bin_add(GST_BIN(parent), volume)) {
        gst_object_unref(volume);
        volume = NULL;
        goto out;
    }

    volume_sink = gst_element_get_static_pad(volume, "sink");
    volume_src = gst_element_get_static_pad(volume, "src");

    gst_pad_unlink(peer, sinkpad);
    if (gst_pad_link(peer, volume_sink) != GST_PAD_LINK_OK || gst_pad_link(volume_src, sinkpad) != GST_PAD_LINK_OK) {
        LOG_ERROR("Couldn't insert a volume element in front of audio sink %s.\n", GST_ELEMENT_NAME(sink));
        gst_pad_unlink(peer, volume_sink);
        gst_pad_unlink(volume_src, sinkpad);
        gst_bin_remove(GST_BIN(parent), volume);
        gst_object_unref(volume);
        volume = NULL;
        gst_pad_link(peer, sinkpad);
        goto out;
    }

    // Follow the pipeline if it already left NULL.
    gst_element_sync_state_with_parent(volume);

out:
    if (volume_src != NULL) {
        gst_object_unref(volume_src);
    }
    if (volume_sink != NULL) {
        gst_object_unref(volume_sink);
    }
    if (parent != NULL) {
        gst_object_unref(parent);
    }
    if (peer != NULL) {
        gst_object_unref(peer);
    }
    if (sinkpad != NULL) {
        gst_object_unref(sinkpad);
    }
    return volume;
}

static void apply_volume_locked(struct gizlet_audio_player *player) {
    double effective = clamp01(player->volume) * music_volume;

    for (unsigned int i = 0; i < player->volume_targets->len; i++) {
        GstElement *target = g_ptr_array_index(player->volume_targets, i);
        if (GST_IS_STREAM_VOLUME(target)) {
            gst_stream_volume_set_volume(GST_STREAM_VOLUME(target), GST_STREAM_VOLUME_FORMAT_LINEAR, effective);
        } else {
            g_object_set(G_OBJECT(target), "volume", effective, NULL);
        }
    }
}

struct gizlet_audio_player *gizlet_audio_player_new(GstElement *pipeline) {
    struct gizlet_audio_player *player;

    g_return_val_if_fail(GST_IS_ELEMENT(pipeline), NULL);

    player = calloc(1, sizeof *player);
    if (player == NULL) {
        return NULL;
    }

    player->pipeline = gst_object_ref(pipeline);
    player->volume_targets = g_ptr_array_new_with_free_func(gst_object_unref);
    player->volume = 1.0;

    if (GST_IS_STREAM_VOLUME(pipeline)) {
        g_ptr_array_add(player->volume_targets, gst_object_ref(pipeline));
    } else {
        GPtrArray *sinks = find_audio_sinks(pipeline);
        for (unsigned int i = 0; i < sinks->len; i++) {
            GstElement *sink = g_ptr_array_index(sinks, i);
            if (GST_IS_STREAM_VOLUME(sink)) {
                g_ptr_array_add(player->volume_targets, gst_object_ref(sink));
            } else {
                GstElement *volume = insert_volume_before(sink);
                if (volume != NULL) {
                    g_ptr_array_add(player->volume_targets, volume);
                }
            }
        }
        g_ptr_array_unref(sinks);
    }

    pthread_mutex_lock(&registry_lock);
    if (registry == NULL) {
        registry = g_ptr_array_new();
    }
    g_ptr_array_add(registry, player);
    apply_volume_locked(player);
    pthread_mutex_unlock(&registry_lock);

    return player;
}

void gizlet_audio_player_destroy(struct gizlet_audio_player *player) {
    if (player == NULL) {
        return;
    }

    pthread_mutex_lock(&registry_lock);
    if (registry != NULL) {
        g_ptr_array_remove_fast(registry, player);
    }
    pthread_mutex_unlock(&registry_lock);

    g_ptr_array_unref(player->volume_targets);
    gst_object_unref(player->pipeline);
    free(player);
}

void gizlet_audio_player_set_volume(struct gizlet_audio_player *player, double volume) {
    if (player == NULL) {
        return;
    }
    pthread_mutex_lock(&registry_lock);
    player->volume = clamp01(volume);
    apply_volume_locked(player);
    pthread_mutex_unlock(&registry_lock);
}

void gizlet_audio_player_on_bus_message(struct gizlet_audio_player *player, GstMessage *msg) {
    if (player == NULL || msg == NULL || GST_MESSAGE_TYPE(msg) != GST_MESSAGE_CLOCK_LOST) {
        return;
    }

    GstState target = GST_STATE_TARGET(player->pipeline);
    if (target != GST_STATE_PLAYING) {
        // A new clock is selected anyway when the pipeline next goes to PLAYING.
        return;
    }

    GstClock *lost = NULL;
    gst_message_parse_clock_lost(msg, &lost);
    GstClock *current = gst_element_get_clock(player->pipeline);
    bool in_use = current != NULL && current == lost;
    if (current != NULL) {
        gst_object_unref(current);
    }
    if (!in_use) {
        // Some other element's clock, not the one running the pipeline.
        return;
    }

    LOG_DEBUG("Pipeline clock lost (audio sink reopened?), selecting a new one.\n");
    gst_element_set_state(player->pipeline, GST_STATE_PAUSED);
    gst_element_set_state(player->pipeline, GST_STATE_PLAYING);
}

unsigned int gizlet_audio_player_get_n_volume_targets(struct gizlet_audio_player *player) {
    return player != NULL ? player->volume_targets->len : 0;
}

void gizlet_audio_set_music_volume(double volume) {
    pthread_mutex_lock(&registry_lock);
    music_volume = clamp01(volume);
    if (registry != NULL) {
        for (unsigned int i = 0; i < registry->len; i++) {
            apply_volume_locked(g_ptr_array_index(registry, i));
        }
    }
    pthread_mutex_unlock(&registry_lock);
}

double gizlet_audio_get_music_volume(void) {
    pthread_mutex_lock(&registry_lock);
    double volume = music_volume;
    pthread_mutex_unlock(&registry_lock);
    return volume;
}

/*
 * Reopening the output
 */

struct sink_restart {
    GstElement *sink;
    GstPad *sinkpad;
    gint done;
};

static void sink_restart_free(gpointer data) {
    struct sink_restart *restart = data;
    gst_object_unref(restart->sinkpad);
    gst_object_unref(restart->sink);
    free(restart);
}

static void restart_sink(GstElement *sink) {
    // NULL closes the device (alsasink opens it on NULL -> READY, autoaudiosink picks its child
    // there too), so READY would not be enough to follow a new default PCM.
    gst_element_set_state(sink, GST_STATE_NULL);
    gst_element_sync_state_with_parent(sink);
}

static GstPadProbeReturn on_upstream_blocked(GstPad *pad, GstPadProbeInfo *info, gpointer userdata) {
    struct sink_restart *restart = userdata;
    (void) info;

    if (!g_atomic_int_compare_and_exchange(&restart->done, 0, 1)) {
        return GST_PAD_PROBE_REMOVE;
    }

    // Unlink and relink so the sticky events (stream-start, caps, segment) are sent to the
    // reopened sink again before the buffer we're holding.
    gst_pad_unlink(pad, restart->sinkpad);
    gst_element_set_state(restart->sink, GST_STATE_NULL);
    if (gst_pad_link(pad, restart->sinkpad) != GST_PAD_LINK_OK) {
        LOG_ERROR("Couldn't relink audio sink %s after reopening it.\n", GST_ELEMENT_NAME(restart->sink));
    }
    gst_element_sync_state_with_parent(restart->sink);

    return GST_PAD_PROBE_REMOVE;
}

static void reopen_sink(GstElement *sink) {
    GstState state = GST_STATE_VOID_PENDING, pending = GST_STATE_VOID_PENDING;
    GstPad *sinkpad, *peer;

    gst_element_get_state(sink, &state, &pending, 0);
    if (state == GST_STATE_NULL && pending == GST_STATE_VOID_PENDING) {
        // The device isn't open; it will be opened on the new output.
        return;
    }

    sinkpad = gst_element_get_static_pad(sink, "sink");
    peer = sinkpad != NULL ? gst_pad_get_peer(sinkpad) : NULL;

    if (peer == NULL || (state <= GST_STATE_READY && pending <= GST_STATE_READY)) {
        // No data can be flowing into it, so it's safe to cycle it right here.
        restart_sink(sink);
    } else {
        struct sink_restart *restart = calloc(1, sizeof *restart);
        if (restart != NULL) {
            restart->sink = gst_object_ref(sink);
            restart->sinkpad = gst_object_ref(sinkpad);
            gst_pad_add_probe(
                peer,
                GST_PAD_PROBE_TYPE_BLOCK | GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
                on_upstream_blocked,
                restart,
                sink_restart_free
            );
        }
    }

    if (peer != NULL) {
        gst_object_unref(peer);
    }
    if (sinkpad != NULL) {
        gst_object_unref(sinkpad);
    }
}

void gizlet_audio_reopen_outputs(void) {
    GPtrArray *pipelines = g_ptr_array_new_with_free_func(gst_object_unref);

    pthread_mutex_lock(&registry_lock);
    if (registry != NULL) {
        for (unsigned int i = 0; i < registry->len; i++) {
            struct gizlet_audio_player *player = g_ptr_array_index(registry, i);
            g_ptr_array_add(pipelines, gst_object_ref(player->pipeline));
        }
    }
    pthread_mutex_unlock(&registry_lock);

    for (unsigned int i = 0; i < pipelines->len; i++) {
        GPtrArray *sinks = find_audio_sinks(g_ptr_array_index(pipelines, i));
        for (unsigned int j = 0; j < sinks->len; j++) {
            reopen_sink(g_ptr_array_index(sinks, j));
        }
        g_ptr_array_unref(sinks);
    }

    g_ptr_array_unref(pipelines);
}

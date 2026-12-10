// SPDX-License-Identifier: MIT
/*
 * Gizlet audio output registry
 *
 * Every GStreamer pipeline flutter-pi owns (video player, audioplayers) registers here, so the
 * system's music volume (app.sock `volume`) can be multiplied into it and its audio device can be
 * reopened when the output changes (app.sock `output`).
 */

#ifndef _FLUTTERPI_SRC_GIZLET_AUDIO_H
#define _FLUTTERPI_SRC_GIZLET_AUDIO_H

#include <stdbool.h>

#include <gst/gst.h>

struct gizlet_audio_player;

/**
 * @brief Registers @p pipeline (which this takes a reference to).
 *
 * Call it before the pipeline leaves the NULL state. If the pipeline implements GstStreamVolume
 * (playbin), its volume is used. Otherwise a `volume` element is inserted in front of every audio
 * sink that is already linked.
 */
struct gizlet_audio_player *gizlet_audio_player_new(GstElement *pipeline);

/// Unregisters the pipeline and drops the reference. NULL is ignored.
void gizlet_audio_player_destroy(struct gizlet_audio_player *player);

/// The player's own volume (0..1, from the app). The pipeline plays at this times the music volume.
void gizlet_audio_player_set_volume(struct gizlet_audio_player *player, double volume);

/**
 * @brief Call from the pipeline's bus handler, on the thread that owns the pipeline.
 *
 * Handles what reopening an audio sink can cause: when the sink provided the pipeline clock
 * (autoaudiosink makes a new child, and with it a new clock), the pipeline posts CLOCK_LOST and
 * has to go through PAUSED to PLAYING to select a new one.
 */
void gizlet_audio_player_on_bus_message(struct gizlet_audio_player *player, GstMessage *msg);

/// The number of elements the volume is applied to (tests).
unsigned int gizlet_audio_player_get_n_volume_targets(struct gizlet_audio_player *player);

/// Sets the system's music volume (0..1) and applies it to every registered pipeline.
void gizlet_audio_set_music_volume(double volume);

double gizlet_audio_get_music_volume(void);

/**
 * @brief Reopens the audio device of every registered pipeline.
 *
 * Each audio sink is taken to NULL (closing the ALSA device) and back to its pipeline's state,
 * while its upstream pad is blocked, so streaming and position are kept. A sink whose pipeline is
 * paused is reopened when data flows again.
 */
void gizlet_audio_reopen_outputs(void);

#endif  // _FLUTTERPI_SRC_GIZLET_AUDIO_H

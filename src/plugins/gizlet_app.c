// SPDX-License-Identifier: MIT
/*
 * Gizlet app plugin
 *
 * Connects to /run/gizlet/app.sock (gizlet-system-ui on Gizlet OS) and:
 *  - maps the FN menu and background mode to Flutter's AppLifecycleState,
 *  - gives up the display (DRM master, input) in the background and takes it back,
 *  - multiplies the system's music volume into every GStreamer player and reopens their
 *    audio device when the output changes,
 *  - exposes the media session as the `gizlet/media` method channel and the
 *    `gizlet/media/events` event channel (used by package:flutter_gizlet/media.dart).
 *
 * Without the socket (not on Gizlet OS) everything here is a no-op; the connection is retried
 * every second and the whole session is sent again after reconnecting.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <systemd/sd-event.h>

#include "flutter-pi.h"
#include "gizlet_app_client.h"
#include "platformchannel.h"
#include "pluginregistry.h"
#include "util/logging.h"

#include "config.h"

#ifdef HAVE_GIZLET_AUDIO
    #include "gizlet_audio.h"
#endif
#ifdef BUILD_GIZLET_INPUT_PLUGIN
    #include "plugins/gizlet_input.h"
#endif

#define GIZLET_MEDIA_CHANNEL "gizlet/media"
#define GIZLET_MEDIA_EVENTS_CHANNEL "gizlet/media/events"
#define LIFECYCLE_CHANNEL "flutter/lifecycle"

#define RECONNECT_INTERVAL_SEC 1

/// drmSetMaster can race with the process that is handing the display back; retry for up to a second.
#define SET_MASTER_ATTEMPTS 20
#define SET_MASTER_RETRY_US (50 * 1000)

struct gizlet_app_plugin {
    struct flutterpi *flutterpi;
    struct gizlet_app_client *client;

    sd_event_source *socket_source;
    int timer_fd;
    sd_event_source *timer_source;

    bool events_listening;
    bool other_audio_playing;
    double volume;
    bool in_background;
};

static struct gizlet_app_plugin *g_gizlet_app = NULL;

/*
 * Events to Dart
 */

static void send_event(struct gizlet_app_plugin *plugin, struct std_value *event) {
    if (!plugin->events_listening) {
        return;
    }
    int ok = platch_send_success_event_std(GIZLET_MEDIA_EVENTS_CHANNEL, event);
    if (ok != 0) {
        LOG_ERROR("Could not send gizlet/media event: %s\n", strerror(ok));
    }
}

static void send_connected_event(struct gizlet_app_plugin *plugin, bool connected) {
    send_event(plugin, &STDMAP2(STDSTRING("type"), STDSTRING("connected"), STDSTRING("connected"), STDBOOL(connected)));
}

static void send_other_audio_event(struct gizlet_app_plugin *plugin) {
    send_event(
        plugin,
        &STDMAP2(STDSTRING("type"), STDSTRING("otherAudio"), STDSTRING("playing"), STDBOOL(plugin->other_audio_playing))
    );
}

static void send_volume_event(struct gizlet_app_plugin *plugin) {
    send_event(plugin, &STDMAP2(STDSTRING("type"), STDSTRING("volume"), STDSTRING("value"), STDFLOAT64(plugin->volume)));
}

static void send_command_event(struct gizlet_app_plugin *plugin, const struct gizlet_app_msg *msg) {
    const char *name = gizlet_app_msg_command_name(msg->kind);
    if (name == NULL) {
        return;
    }

    send_event(
        plugin,
        &STDMAP4(
            STDSTRING("type"),
            STDSTRING("command"),
            STDSTRING("command"),
            STDSTRING((char *) name),
            STDSTRING("seconds"),
            msg->kind == GIZLET_APP_MSG_SEEK ? STDFLOAT64(msg->seconds) : STDNULL,
            STDSTRING("index"),
            msg->kind == GIZLET_APP_MSG_SKIPTO ? STDINT32(msg->index) : STDNULL
        )
    );
}

/*
 * Lifecycle and display
 */

static void send_lifecycle(const char *state) {
    // flutter/lifecycle uses the string codec: the message is just "AppLifecycleState.<name>".
    int ok = platch_send(LIFECYCLE_CHANNEL, &PLATCH_OBJ_STRING((char *) state), kBinaryCodec, NULL, NULL);
    if (ok != 0) {
        LOG_ERROR("Could not send %s on flutter/lifecycle: %s\n", state, strerror(ok));
    }
}

static void reply(struct gizlet_app_plugin *plugin, const char *line) {
    int ok = gizlet_app_client_send_raw(plugin->client, line);
    if (ok != 0) {
        LOG_ERROR("Could not reply \"%s\" on app.sock: %s\n", line, strerror(ok));
    }
}

static void go_background(struct gizlet_app_plugin *plugin) {
    if (plugin->in_background) {
        reply(plugin, "background ok");
        return;
    }

    // Stop drawing and give up the display and input; Dart and GStreamer keep running.
    int ok = flutterpi_suspend_display(plugin->flutterpi);
    if (ok != 0) {
        // Not replying makes the system end the app, which gives the display back for sure.
        LOG_ERROR("Could not give up the display for background mode: %s\n", strerror(ok));
        return;
    }

#ifdef BUILD_GIZLET_INPUT_PLUGIN
    gizlet_input_set_suspended(true);
#endif

    plugin->in_background = true;
    send_lifecycle("AppLifecycleState.hidden");
    reply(plugin, "background ok");
}

static void go_foreground(struct gizlet_app_plugin *plugin) {
    int ok = 0;

    if (!plugin->in_background) {
        reply(plugin, "foreground ok");
        return;
    }

    for (int attempt = 0; attempt < SET_MASTER_ATTEMPTS; attempt++) {
        ok = flutterpi_resume_display(plugin->flutterpi);
        if (ok == 0) {
            break;
        }
        usleep(SET_MASTER_RETRY_US);
    }
    if (ok != 0) {
        LOG_ERROR("Could not take the display back from background mode: %s\n", strerror(ok));
        return;
    }

#ifdef BUILD_GIZLET_INPUT_PLUGIN
    gizlet_input_set_suspended(false);
#endif

    plugin->in_background = false;
    send_lifecycle("AppLifecycleState.resumed");
    reply(plugin, "foreground ok");
}

/*
 * app.sock
 */

static void on_message(void *userdata, const struct gizlet_app_msg *msg) {
    struct gizlet_app_plugin *plugin = userdata;

    switch (msg->kind) {
        case GIZLET_APP_MSG_FOCUS_OFF:
            if (!plugin->in_background) {
                send_lifecycle("AppLifecycleState.inactive");
            }
            break;
        case GIZLET_APP_MSG_FOCUS_ON:
            if (!plugin->in_background) {
                send_lifecycle("AppLifecycleState.resumed");
            }
            break;
        case GIZLET_APP_MSG_BACKGROUND: go_background(plugin); break;
        case GIZLET_APP_MSG_FOREGROUND: go_foreground(plugin); break;
        case GIZLET_APP_MSG_VOLUME:
            plugin->volume = msg->volume;
#ifdef HAVE_GIZLET_AUDIO
            gizlet_audio_set_music_volume(msg->volume);
#endif
            send_volume_event(plugin);
            break;
        case GIZLET_APP_MSG_OUTPUT:
#ifdef HAVE_GIZLET_AUDIO
            gizlet_audio_reopen_outputs();
#endif
            break;
        case GIZLET_APP_MSG_OTHER_AUDIO_ON:
        case GIZLET_APP_MSG_OTHER_AUDIO_OFF: {
            bool playing = msg->kind == GIZLET_APP_MSG_OTHER_AUDIO_ON;
            if (plugin->other_audio_playing != playing) {
                plugin->other_audio_playing = playing;
                send_other_audio_event(plugin);
            }
            break;
        }
        default: send_command_event(plugin, msg); break;
    }
}

static void update_socket_events(struct gizlet_app_plugin *plugin) {
    if (plugin->socket_source == NULL) {
        return;
    }
    uint32_t events = EPOLLIN;
    if (gizlet_app_client_wants_write(plugin->client)) {
        events |= EPOLLOUT;
    }
    sd_event_source_set_io_events(plugin->socket_source, events);
}

static void arm_reconnect_timer(struct gizlet_app_plugin *plugin, bool armed) {
    if (plugin->timer_fd < 0) {
        return;
    }
    struct itimerspec spec = { 0 };
    if (armed) {
        spec.it_value.tv_sec = RECONNECT_INTERVAL_SEC;
        spec.it_interval.tv_sec = RECONNECT_INTERVAL_SEC;
    }
    timerfd_settime(plugin->timer_fd, 0, &spec, NULL);
}

static int on_socket_ready(sd_event_source *source, int fd, uint32_t revents, void *userdata) {
    struct gizlet_app_plugin *plugin = userdata;
    (void) source;
    (void) fd;

    if (revents & (EPOLLIN | EPOLLERR | EPOLLHUP)) {
        gizlet_app_client_on_readable(plugin->client);
    }
    if (gizlet_app_client_is_connected(plugin->client) && (revents & EPOLLOUT)) {
        gizlet_app_client_flush(plugin->client);
    }
    update_socket_events(plugin);
    return 0;
}

static void on_connection_changed(void *userdata, bool connected) {
    struct gizlet_app_plugin *plugin = userdata;

    if (plugin->socket_source != NULL) {
        sd_event_source_set_enabled(plugin->socket_source, SD_EVENT_OFF);
        sd_event_source_unref(plugin->socket_source);
        plugin->socket_source = NULL;
    }

    if (connected) {
        int ok = flutterpi_sd_event_add_io(
            &plugin->socket_source,
            gizlet_app_client_get_fd(plugin->client),
            EPOLLIN,
            on_socket_ready,
            plugin
        );
        if (ok != 0) {
            LOG_ERROR("Could not listen on app.sock: %s\n", strerror(ok));
        }
        arm_reconnect_timer(plugin, false);
        LOG_DEBUG("Connected to %s.\n", gizlet_app_client_get_path(plugin->client));
    } else {
        LOG_DEBUG("Lost connection to %s, retrying every second.\n", gizlet_app_client_get_path(plugin->client));
        arm_reconnect_timer(plugin, true);
        if (plugin->other_audio_playing) {
            plugin->other_audio_playing = false;
            send_other_audio_event(plugin);
        }
    }

    send_connected_event(plugin, connected);
}

static void try_connect(struct gizlet_app_plugin *plugin) {
    if (gizlet_app_client_connect(plugin->client) == 0) {
        update_socket_events(plugin);
    }
}

static int on_reconnect_timer(sd_event_source *source, int fd, uint32_t revents, void *userdata) {
    struct gizlet_app_plugin *plugin = userdata;
    uint64_t expirations;
    (void) source;
    (void) revents;

    while (read(fd, &expirations, sizeof expirations) > 0) {
    }

    if (!gizlet_app_client_is_connected(plugin->client)) {
        try_connect(plugin);
    }
    return 0;
}

/*
 * gizlet/media
 */

static struct std_value *arg(struct platch_obj *object, char *key) {
    if (object->std_arg.type != kStdMap) {
        return NULL;
    }
    return stdmap_get_str(&object->std_arg, key);
}

/// Reads an optional string argument. Returns false if it's there but not a string.
static bool optional_string(struct platch_obj *object, char *key, const char **value_out) {
    struct std_value *value = arg(object, key);
    *value_out = NULL;
    if (value == NULL || STDVALUE_IS_NULL(*value)) {
        return true;
    }
    if (!STDVALUE_IS_STRING(*value)) {
        return false;
    }
    *value_out = STDVALUE_AS_STRING(*value);
    return true;
}

/// Reads an optional number argument (NaN when absent). Returns false if it's there but not a number.
static bool optional_number(struct platch_obj *object, char *key, double *value_out) {
    struct std_value *value = arg(object, key);
    *value_out = NAN;
    if (value == NULL || STDVALUE_IS_NULL(*value)) {
        return true;
    }
    if (!STDVALUE_IS_NUM(*value)) {
        return false;
    }
    *value_out = (double) STDVALUE_AS_NUM(*value);
    return true;
}

static int on_set_actions(struct gizlet_app_plugin *plugin, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    static const struct {
        const char *name;
        unsigned int bit;
    } names[] = {
        { "play", GIZLET_APP_ACTION_PLAY },         { "pause", GIZLET_APP_ACTION_PAUSE }, { "next", GIZLET_APP_ACTION_NEXT },
        { "previous", GIZLET_APP_ACTION_PREVIOUS }, { "seek", GIZLET_APP_ACTION_SEEK },   { "skipto", GIZLET_APP_ACTION_SKIPTO },
        { "stop", GIZLET_APP_ACTION_STOP },
    };
    struct std_value *actions = arg(object, "actions");
    unsigned int mask = 0;

    if (actions == NULL || !STDVALUE_IS_LIST(*actions)) {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['actions']` to be a list of strings.");
    }

    for (size_t i = 0; i < actions->size; i++) {
        if (!STDVALUE_IS_STRING(actions->list[i])) {
            return platch_respond_illegal_arg_std(handle, "Expected `arg['actions']` to be a list of strings.");
        }
        for (size_t j = 0; j < sizeof names / sizeof names[0]; j++) {
            if (strcmp(STDVALUE_AS_STRING(actions->list[i]), names[j].name) == 0) {
                mask |= names[j].bit;
            }
        }
    }

    gizlet_app_client_set_actions(plugin->client, mask);
    return platch_respond_success_std(handle, NULL);
}

static int on_set_info(struct gizlet_app_plugin *plugin, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    const char *title, *artist, *album, *art_path;
    double duration;

    if (!optional_string(object, "title", &title) || !optional_string(object, "artist", &artist) ||
        !optional_string(object, "album", &album) || !optional_string(object, "artPath", &art_path)) {
        return platch_respond_illegal_arg_std(handle, "Expected `title`, `artist`, `album` and `artPath` to be strings or null.");
    }
    if (!optional_number(object, "duration", &duration)) {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['duration']` to be a number or null.");
    }

    gizlet_app_client_set_info(plugin->client, title, artist, album, art_path, duration);
    return platch_respond_success_std(handle, NULL);
}

static int on_set_list(struct gizlet_app_plugin *plugin, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    struct gizlet_app_media_item *items = NULL;
    const char *heading;
    struct std_value *list;
    size_t n_items = 0;

    if (!optional_string(object, "heading", &heading)) {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['heading']` to be a string.");
    }

    list = arg(object, "items");
    if (list != NULL && !STDVALUE_IS_NULL(*list)) {
        if (!STDVALUE_IS_LIST(*list)) {
            return platch_respond_illegal_arg_std(handle, "Expected `arg['items']` to be a list of maps.");
        }
        n_items = list->size;
    }

    if (n_items > GIZLET_APP_MAX_ITEMS) {
        n_items = GIZLET_APP_MAX_ITEMS;
    }

    if (n_items > 0) {
        items = calloc(n_items, sizeof *items);
        if (items == NULL) {
            return platch_respond_native_error_std(handle, ENOMEM);
        }
    }

    for (size_t i = 0; i < n_items; i++) {
        struct std_value *item = &list->list[i];
        struct std_value *title = STDVALUE_IS_MAP(*item) ? stdmap_get_str(item, "title") : NULL;
        struct std_value *subtitle = STDVALUE_IS_MAP(*item) ? stdmap_get_str(item, "subtitle") : NULL;

        if (title == NULL || !STDVALUE_IS_STRING(*title) ||
            (subtitle != NULL && !STDVALUE_IS_NULL(*subtitle) && !STDVALUE_IS_STRING(*subtitle))) {
            free(items);
            return platch_respond_illegal_arg_std(handle, "Expected each item to be {'title': String, 'subtitle': String?}.");
        }

        items[i].title = STDVALUE_AS_STRING(*title);
        items[i].subtitle = subtitle != NULL && STDVALUE_IS_STRING(*subtitle) ? STDVALUE_AS_STRING(*subtitle) : NULL;
    }

    gizlet_app_client_set_list(plugin->client, heading, items, n_items);
    free(items);
    return platch_respond_success_std(handle, NULL);
}

static int on_set_current(struct gizlet_app_plugin *plugin, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    struct std_value *index = arg(object, "index");
    int64_t value = -1;

    if (index != NULL && !STDVALUE_IS_NULL(*index)) {
        if (!STDVALUE_IS_INT(*index)) {
            return platch_respond_illegal_arg_std(handle, "Expected `arg['index']` to be an integer.");
        }
        value = STDVALUE_AS_INT(*index);
    }

    gizlet_app_client_set_current(plugin->client, value < 0 || value > INT32_MAX ? -1 : (int) value);
    return platch_respond_success_std(handle, NULL);
}

static int on_set_state(struct gizlet_app_plugin *plugin, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    enum gizlet_app_media_state state;
    const char *name;
    double position;

    if (!optional_string(object, "state", &name) || name == NULL) {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['state']` to be 'playing', 'paused' or 'stopped'.");
    }
    if (strcmp(name, "playing") == 0) {
        state = GIZLET_APP_MEDIA_PLAYING;
    } else if (strcmp(name, "paused") == 0) {
        state = GIZLET_APP_MEDIA_PAUSED;
    } else if (strcmp(name, "stopped") == 0) {
        state = GIZLET_APP_MEDIA_STOPPED;
    } else {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['state']` to be 'playing', 'paused' or 'stopped'.");
    }
    if (!optional_number(object, "position", &position)) {
        return platch_respond_illegal_arg_std(handle, "Expected `arg['position']` to be a number or null.");
    }

    gizlet_app_client_set_state(plugin->client, state, position);
    return platch_respond_success_std(handle, NULL);
}

static int on_get_status(struct gizlet_app_plugin *plugin, FlutterPlatformMessageResponseHandle *handle) {
    return platch_respond_success_std(
        handle,
        &STDMAP3(
            STDSTRING("connected"),
            STDBOOL(gizlet_app_client_is_connected(plugin->client)),
            STDSTRING("otherAudioPlaying"),
            STDBOOL(plugin->other_audio_playing),
            STDSTRING("volume"),
            STDFLOAT64(plugin->volume)
        )
    );
}

static int on_media_call(char *channel, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    struct gizlet_app_plugin *plugin = g_gizlet_app;
    const char *method;
    int ok;
    (void) channel;

    if (plugin == NULL || object->codec != kStandardMethodCall || object->method == NULL) {
        ok = platch_respond_not_implemented(handle);
    } else {
        method = object->method;
        if (strcmp(method, "setActions") == 0) {
            ok = on_set_actions(plugin, object, handle);
        } else if (strcmp(method, "setInfo") == 0) {
            ok = on_set_info(plugin, object, handle);
        } else if (strcmp(method, "setList") == 0) {
            ok = on_set_list(plugin, object, handle);
        } else if (strcmp(method, "setCurrent") == 0) {
            ok = on_set_current(plugin, object, handle);
        } else if (strcmp(method, "setState") == 0) {
            ok = on_set_state(plugin, object, handle);
        } else if (strcmp(method, "end") == 0) {
            gizlet_app_client_end(plugin->client);
            ok = platch_respond_success_std(handle, NULL);
        } else if (strcmp(method, "getStatus") == 0) {
            ok = on_get_status(plugin, handle);
        } else {
            ok = platch_respond_not_implemented(handle);
        }
        update_socket_events(plugin);
    }

    if (ok != 0) {
        LOG_ERROR("Could not respond on gizlet/media: %s\n", strerror(ok));
    }
    return 0;
}

static int on_events_call(char *channel, struct platch_obj *object, FlutterPlatformMessageResponseHandle *handle) {
    struct gizlet_app_plugin *plugin = g_gizlet_app;
    int ok;
    (void) channel;

    if (plugin == NULL || object->codec != kStandardMethodCall || object->method == NULL) {
        ok = platch_respond_not_implemented(handle);
    } else if (strcmp(object->method, "listen") == 0) {
        plugin->events_listening = true;
        ok = platch_respond_success_std(handle, NULL);
        // Start every listener from the current state.
        send_connected_event(plugin, gizlet_app_client_is_connected(plugin->client));
        send_other_audio_event(plugin);
        send_volume_event(plugin);
    } else if (strcmp(object->method, "cancel") == 0) {
        plugin->events_listening = false;
        ok = platch_respond_success_std(handle, NULL);
    } else {
        ok = platch_respond_not_implemented(handle);
    }

    if (ok != 0) {
        LOG_ERROR("Could not respond on gizlet/media/events: %s\n", strerror(ok));
    }
    return 0;
}

/*
 * Plugin
 */

static void plugin_free(struct gizlet_app_plugin *plugin) {
    if (plugin->socket_source != NULL) {
        sd_event_source_set_enabled(plugin->socket_source, SD_EVENT_OFF);
        sd_event_source_unref(plugin->socket_source);
        plugin->socket_source = NULL;
    }
    if (plugin->timer_source != NULL) {
        sd_event_source_set_enabled(plugin->timer_source, SD_EVENT_OFF);
        sd_event_source_unref(plugin->timer_source);
        plugin->timer_source = NULL;
    }
    if (plugin->timer_fd >= 0) {
        close(plugin->timer_fd);
        plugin->timer_fd = -1;
    }
    if (plugin->client != NULL) {
        gizlet_app_client_destroy(plugin->client);
        plugin->client = NULL;
    }
    free(plugin);
}

static enum plugin_init_result gizlet_app_init(struct flutterpi *flutterpi, void **userdata_out) {
    static const struct gizlet_app_client_callbacks callbacks = {
        .on_message = on_message,
        .on_connection_changed = on_connection_changed,
    };
    struct gizlet_app_plugin *plugin;
    int ok;

    plugin = calloc(1, sizeof *plugin);
    if (plugin == NULL) {
        return PLUGIN_INIT_RESULT_ERROR;
    }

    plugin->flutterpi = flutterpi;
    plugin->timer_fd = -1;
    plugin->volume = 1.0;

    plugin->client = gizlet_app_client_new(NULL, &callbacks, plugin);
    if (plugin->client == NULL) {
        plugin_free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    plugin->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (plugin->timer_fd < 0) {
        LOG_ERROR("Could not create the app.sock reconnect timer: %s\n", strerror(errno));
        plugin_free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    ok = flutterpi_sd_event_add_io(&plugin->timer_source, plugin->timer_fd, EPOLLIN, on_reconnect_timer, plugin);
    if (ok != 0) {
        plugin_free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    ok = plugin_registry_set_receiver_locked(GIZLET_MEDIA_CHANNEL, kStandardMethodCall, on_media_call);
    if (ok != 0) {
        plugin_free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    ok = plugin_registry_set_receiver_locked(GIZLET_MEDIA_EVENTS_CHANNEL, kStandardMethodCall, on_events_call);
    if (ok != 0) {
        plugin_registry_remove_receiver_v2_locked(flutterpi_get_plugin_registry(flutterpi), GIZLET_MEDIA_CHANNEL);
        plugin_free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    g_gizlet_app = plugin;

    // Connecting to a Unix socket doesn't block. Without a server, retry every second.
    arm_reconnect_timer(plugin, true);
    try_connect(plugin);

    *userdata_out = plugin;
    return PLUGIN_INIT_RESULT_INITIALIZED;
}

static void gizlet_app_deinit(struct flutterpi *flutterpi, void *userdata) {
    struct gizlet_app_plugin *plugin = userdata;

    plugin_registry_remove_receiver_v2_locked(flutterpi_get_plugin_registry(flutterpi), GIZLET_MEDIA_CHANNEL);
    plugin_registry_remove_receiver_v2_locked(flutterpi_get_plugin_registry(flutterpi), GIZLET_MEDIA_EVENTS_CHANNEL);

    if (g_gizlet_app == plugin) {
        g_gizlet_app = NULL;
    }
    if (plugin != NULL) {
        plugin_free(plugin);
    }
}

FLUTTERPI_PLUGIN("gizlet app", gizlet_app, gizlet_app_init, gizlet_app_deinit)

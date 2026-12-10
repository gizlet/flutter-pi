#define _GNU_SOURCE

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <systemd/sd-event.h>

#include "flutter-pi.h"
#include "gizlet_device_input.h"
#include "plugins/gizlet_input.h"
#include "platformchannel.h"
#include "pluginregistry.h"
#include "util/logging.h"

#define GIZLET_INPUT_CHANNEL "gizlet/input"
#define GIZLET_INPUT_POLL_NS (16L * 1000L * 1000L)

struct gizlet_input_plugin {
    gizlet_input *input;
    int timer_fd;
    sd_event_source *timer_source;
    bool listening;
    /// In the background: Dart asked to listen, reading starts again on resume.
    bool suspended;
    bool listen_on_resume;
    bool has_sent;
    gizlet_input_state last_state;
};

static struct gizlet_input_plugin *g_gizlet_input = NULL;

static double monotonic_seconds(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0.0;
    }
    return (double) ts.tv_sec + (double) ts.tv_nsec * 1e-9;
}

static bool state_changed(const gizlet_input_state *a, const gizlet_input_state *b) {
    if ((a->buttons & 0xffffu) != (b->buttons & 0xffffu) ||
        (a->presses & 0xffffu) != (b->presses & 0xffffu)) {
        return true;
    }
    for (int i = 0; i < 4; ++i) {
        if (a->sticks[i] != b->sticks[i] || a->raw[i] != b->raw[i]) {
            return true;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (a->triggers[i] != b->triggers[i]) {
            return true;
        }
    }
    return false;
}

static int send_state(const gizlet_input_state *state) {
    double sticks[4] = {
        (double) state->sticks[0],
        (double) state->sticks[1],
        (double) state->sticks[2],
        (double) state->sticks[3],
    };
    double raw[4] = {
        (double) state->raw[0],
        (double) state->raw[1],
        (double) state->raw[2],
        (double) state->raw[3],
    };
    double triggers[2] = {
        (double) state->triggers[0],
        (double) state->triggers[1],
    };
    struct std_value keys[6] = {
        STDSTRING("buttons"),
        STDSTRING("presses"),
        STDSTRING("sticks"),
        STDSTRING("raw"),
        STDSTRING("triggers"),
        STDSTRING("active"),
    };
    struct std_value values[6] = {
        STDINT32((int32_t) (state->buttons & 0xffffu)),
        STDINT32((int32_t) (state->presses & 0xffffu)),
        { .type = kStdFloat64Array, .size = 4, .float64array = sticks },
        { .type = kStdFloat64Array, .size = 4, .float64array = raw },
        { .type = kStdFloat64Array, .size = 2, .float64array = triggers },
        STDBOOL(true),
    };
    struct std_value event = {
        .type = kStdMap,
        .size = 6,
        .keys = keys,
        .values = values,
    };
    return platch_send_success_event_std(GIZLET_INPUT_CHANNEL, &event);
}

static void poll_and_send(struct gizlet_input_plugin *plugin) {
    if (!plugin->listening || plugin->input == NULL) {
        return;
    }

    gizlet_input_state state;
    memset(&state, 0, sizeof(state));
    gizlet_input_read(plugin->input, monotonic_seconds(), &state);

    if (plugin->has_sent && (state.presses & 0xffffu) == 0 && !state_changed(&plugin->last_state, &state)) {
        return;
    }

    plugin->last_state = state;
    plugin->has_sent = true;

    int ok = send_state(&state);
    if (ok != 0) {
        LOG_ERROR("Could not send gizlet/input event: %s\n", strerror(ok));
    }
}

static void stop_listening(struct gizlet_input_plugin *plugin) {
    plugin->listening = false;
    plugin->has_sent = false;
    memset(&plugin->last_state, 0, sizeof(plugin->last_state));

    if (plugin->timer_source != NULL) {
        sd_event_source_set_enabled(plugin->timer_source, SD_EVENT_OFF);
        sd_event_source_unref(plugin->timer_source);
        plugin->timer_source = NULL;
    }
    if (plugin->timer_fd >= 0) {
        close(plugin->timer_fd);
        plugin->timer_fd = -1;
    }
    if (plugin->input != NULL) {
        gizlet_input_free(plugin->input);
        plugin->input = NULL;
    }
}

static int on_timer_ready(sd_event_source *source, int fd, uint32_t revents, void *userdata) {
    struct gizlet_input_plugin *plugin = userdata;
    uint64_t expirations;

    if (revents & (EPOLLERR | EPOLLHUP)) {
        sd_event_source_set_enabled(source, SD_EVENT_OFF);
        return 0;
    }

    for (;;) {
        ssize_t n = read(fd, &expirations, sizeof(expirations));
        if (n == (ssize_t) sizeof(expirations)) {
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    poll_and_send(plugin);
    return 0;
}

static int start_listening(struct gizlet_input_plugin *plugin) {
    stop_listening(plugin);

    plugin->input = gizlet_input_new();
    if (plugin->input == NULL) {
        return ENOMEM;
    }

    plugin->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (plugin->timer_fd < 0) {
        int err = errno;
        stop_listening(plugin);
        return err;
    }

    struct itimerspec its = {
        .it_interval = { .tv_sec = 0, .tv_nsec = GIZLET_INPUT_POLL_NS },
        .it_value = { .tv_sec = 0, .tv_nsec = GIZLET_INPUT_POLL_NS },
    };
    if (timerfd_settime(plugin->timer_fd, 0, &its, NULL) < 0) {
        int err = errno;
        stop_listening(plugin);
        return err;
    }

    int ok = flutterpi_sd_event_add_io(&plugin->timer_source, plugin->timer_fd, EPOLLIN, on_timer_ready, plugin);
    if (ok != 0) {
        stop_listening(plugin);
        return ok;
    }

    plugin->listening = true;
    plugin->has_sent = false;
    return 0;
}

static int on_receive(char *channel, struct platch_obj *object, FlutterPlatformMessageResponseHandle *responsehandle) {
    (void) channel;
    struct gizlet_input_plugin *plugin = g_gizlet_input;
    int ok;

    if (plugin == NULL || object->codec != kStandardMethodCall || object->method == NULL) {
        ok = platch_respond_not_implemented(responsehandle);
    } else if (strcmp(object->method, "listen") == 0 && plugin->suspended) {
        plugin->listen_on_resume = true;
        ok = platch_respond_success_std(responsehandle, NULL);
    } else if (strcmp(object->method, "listen") == 0) {
        ok = start_listening(plugin);
        if (ok != 0) {
            LOG_ERROR("Could not start gizlet/input listener: %s\n", strerror(ok));
            ok = platch_respond_native_error_std(responsehandle, ok);
        } else {
            ok = platch_respond_success_std(responsehandle, NULL);
            if (ok == 0) {
                poll_and_send(plugin);
            } else {
                stop_listening(plugin);
            }
        }
    } else if (strcmp(object->method, "cancel") == 0) {
        plugin->listen_on_resume = false;
        stop_listening(plugin);
        ok = platch_respond_success_std(responsehandle, NULL);
    } else {
        ok = platch_respond_not_implemented(responsehandle);
    }

    if (ok != 0) {
        LOG_ERROR("Could not respond on gizlet/input: %s\n", strerror(ok));
    }
    return 0;
}

void gizlet_input_set_suspended(bool suspended) {
    struct gizlet_input_plugin *plugin = g_gizlet_input;

    if (plugin == NULL || plugin->suspended == suspended) {
        return;
    }

    plugin->suspended = suspended;
    if (suspended) {
        plugin->listen_on_resume = plugin->listening;
        stop_listening(plugin);
    } else if (plugin->listen_on_resume) {
        plugin->listen_on_resume = false;
        int ok = start_listening(plugin);
        if (ok != 0) {
            LOG_ERROR("Could not restart gizlet/input listener: %s\n", strerror(ok));
        }
    }
}

static enum plugin_init_result gizlet_input_init(struct flutterpi *flutterpi, void **userdata_out) {
    (void) flutterpi;

    struct gizlet_input_plugin *plugin = calloc(1, sizeof(*plugin));
    if (plugin == NULL) {
        return PLUGIN_INIT_RESULT_ERROR;
    }
    plugin->timer_fd = -1;
    g_gizlet_input = plugin;

    int ok = plugin_registry_set_receiver_locked(GIZLET_INPUT_CHANNEL, kStandardMethodCall, on_receive);
    if (ok != 0) {
        g_gizlet_input = NULL;
        free(plugin);
        return PLUGIN_INIT_RESULT_ERROR;
    }

    *userdata_out = plugin;
    return PLUGIN_INIT_RESULT_INITIALIZED;
}

static void gizlet_input_deinit(struct flutterpi *flutterpi, void *userdata) {
    struct gizlet_input_plugin *plugin = userdata;
    plugin_registry_remove_receiver_v2_locked(flutterpi_get_plugin_registry(flutterpi), GIZLET_INPUT_CHANNEL);
    if (plugin != NULL) {
        stop_listening(plugin);
        if (g_gizlet_input == plugin) {
            g_gizlet_input = NULL;
        }
        free(plugin);
    }
}

FLUTTERPI_PLUGIN("gizlet input", gizlet_input, gizlet_input_init, gizlet_input_deinit)

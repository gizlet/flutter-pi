// SPDX-License-Identifier: MIT
/*
 * Gizlet app.sock client
 *
 * See gizlet_app_client.h.
 */

#define _GNU_SOURCE

#include "gizlet_app_client.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
    #define MSG_NOSIGNAL 0
#endif

/// The client gives up on a server that stops reading once this much output is pending.
#define MAX_PENDING_OUTPUT (1024 * 1024)

struct gizlet_app_client {
    char *path;
    int fd;

    struct gizlet_app_client_callbacks callbacks;
    void *userdata;
    uint64_t (*now_ns)(void);

    struct gizlet_app_line_reader reader;

    char *out;
    size_t out_len;
    size_t out_cap;

    // The media session, kept so it can be sent again after a reconnect.
    bool has_actions;
    unsigned int actions;

    char *title;
    char *artist;
    char *album;
    char *art;
    bool has_duration;
    double duration;

    bool has_list;
    char *list_heading;
    char **list_items;
    size_t n_list_items;

    bool has_current;
    int current;

    bool has_state;
    enum gizlet_app_media_state state;
    double position;
    uint64_t state_time_ns;
};

/*
 * Parsing
 */

static bool word_equals(const char *word, size_t len, const char *literal) {
    size_t literal_len = strlen(literal);
    return len == literal_len && memcmp(word, literal, len) == 0;
}

bool gizlet_app_parse_decimal(const char *str, size_t len, double *value_out) {
    double integer_part = 0.0, fraction = 0.0, scale = 1.0;
    bool negative = false, seen_digit = false, seen_dot = false;
    size_t i = 0;

    if (str == NULL || len == 0) {
        return false;
    }

    if (str[0] == '-') {
        negative = true;
        i = 1;
    }

    for (; i < len; i++) {
        char c = str[i];
        if (c >= '0' && c <= '9') {
            seen_digit = true;
            if (seen_dot) {
                scale /= 10.0;
                fraction += (c - '0') * scale;
            } else {
                integer_part = integer_part * 10.0 + (c - '0');
            }
        } else if (c == '.' && !seen_dot) {
            seen_dot = true;
        } else {
            return false;
        }
    }

    if (!seen_digit) {
        return false;
    }

    double value = integer_part + fraction;
    if (!isfinite(value)) {
        return false;
    }

    *value_out = negative ? -value : value;
    return true;
}

static bool parse_int(const char *str, size_t len, int *value_out) {
    long long value = 0;
    bool negative = false;
    size_t i = 0;

    if (str == NULL || len == 0) {
        return false;
    }
    if (str[0] == '-') {
        negative = true;
        i = 1;
        if (len == 1) {
            return false;
        }
    }
    for (; i < len; i++) {
        if (str[i] < '0' || str[i] > '9') {
            return false;
        }
        value = value * 10 + (str[i] - '0');
        if (value > 0x7fffffffLL) {
            return false;
        }
    }

    *value_out = (int) (negative ? -value : value);
    return true;
}

void gizlet_app_format_decimal(double value, char *buf, size_t size) {
    if (size == 0) {
        return;
    }
    if (!isfinite(value) || fabs(value) > 1e12) {
        value = 0.0;
    }

    long long millis = llround(value * 1000.0);
    bool negative = millis < 0;
    unsigned long long abs_millis = negative ? (unsigned long long) (-millis) : (unsigned long long) millis;
    unsigned long long whole = abs_millis / 1000ULL;
    unsigned int frac = (unsigned int) (abs_millis % 1000ULL);

    if (frac == 0) {
        snprintf(buf, size, "%s%llu", negative ? "-" : "", whole);
        return;
    }

    char frac_buf[4];
    snprintf(frac_buf, sizeof frac_buf, "%03u", frac);
    for (int i = 2; i > 0 && frac_buf[i] == '0'; i--) {
        frac_buf[i] = '\0';
    }
    snprintf(buf, size, "%s%llu.%s", negative ? "-" : "", whole, frac_buf);
}

bool gizlet_app_parse_line(const char *line, size_t len, struct gizlet_app_msg *msg_out) {
    const char *word, *arg;
    size_t word_len, arg_len;
    bool has_arg;

    if (line == NULL || msg_out == NULL) {
        return false;
    }

    if (len > 0 && line[len - 1] == '\r') {
        len--;
    }

    const char *space = memchr(line, ' ', len);
    word = line;
    if (space != NULL) {
        word_len = (size_t) (space - line);
        arg = space + 1;
        arg_len = len - word_len - 1;
        has_arg = true;
    } else {
        word_len = len;
        arg = line + len;
        arg_len = 0;
        has_arg = false;
    }

    memset(msg_out, 0, sizeof *msg_out);
    msg_out->index = -1;

#define NO_ARG (!has_arg || arg_len == 0)

    if (word_equals(word, word_len, "focus")) {
        if (word_equals(arg, arg_len, "off")) {
            msg_out->kind = GIZLET_APP_MSG_FOCUS_OFF;
        } else if (word_equals(arg, arg_len, "on")) {
            msg_out->kind = GIZLET_APP_MSG_FOCUS_ON;
        } else {
            return false;
        }
    } else if (word_equals(word, word_len, "background") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_BACKGROUND;
    } else if (word_equals(word, word_len, "foreground") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_FOREGROUND;
    } else if (word_equals(word, word_len, "play") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_PLAY;
    } else if (word_equals(word, word_len, "pause") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_PAUSE;
    } else if (word_equals(word, word_len, "next") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_NEXT;
    } else if (word_equals(word, word_len, "previous") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_PREVIOUS;
    } else if (word_equals(word, word_len, "stop") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_STOP;
    } else if (word_equals(word, word_len, "output") && NO_ARG) {
        msg_out->kind = GIZLET_APP_MSG_OUTPUT;
    } else if (word_equals(word, word_len, "seek")) {
        double seconds;
        if (!gizlet_app_parse_decimal(arg, arg_len, &seconds)) {
            return false;
        }
        msg_out->kind = GIZLET_APP_MSG_SEEK;
        msg_out->seconds = seconds < 0.0 ? 0.0 : seconds;
    } else if (word_equals(word, word_len, "skipto")) {
        int index;
        if (!parse_int(arg, arg_len, &index) || index < 0) {
            return false;
        }
        msg_out->kind = GIZLET_APP_MSG_SKIPTO;
        msg_out->index = index;
    } else if (word_equals(word, word_len, "volume")) {
        double volume;
        if (!gizlet_app_parse_decimal(arg, arg_len, &volume)) {
            return false;
        }
        msg_out->kind = GIZLET_APP_MSG_VOLUME;
        msg_out->volume = volume < 0.0 ? 0.0 : volume > 1.0 ? 1.0 : volume;
    } else if (word_equals(word, word_len, "other-audio")) {
        if (word_equals(arg, arg_len, "on")) {
            msg_out->kind = GIZLET_APP_MSG_OTHER_AUDIO_ON;
        } else if (word_equals(arg, arg_len, "off")) {
            msg_out->kind = GIZLET_APP_MSG_OTHER_AUDIO_OFF;
        } else {
            return false;
        }
    } else {
        return false;
    }

#undef NO_ARG

    return true;
}

const char *gizlet_app_msg_command_name(enum gizlet_app_msg_kind kind) {
    switch (kind) {
        case GIZLET_APP_MSG_PLAY: return "play";
        case GIZLET_APP_MSG_PAUSE: return "pause";
        case GIZLET_APP_MSG_NEXT: return "next";
        case GIZLET_APP_MSG_PREVIOUS: return "previous";
        case GIZLET_APP_MSG_STOP: return "stop";
        case GIZLET_APP_MSG_SEEK: return "seek";
        case GIZLET_APP_MSG_SKIPTO: return "skipto";
        default: return NULL;
    }
}

/*
 * Line reader
 */

void gizlet_app_line_reader_reset(struct gizlet_app_line_reader *reader) {
    reader->len = 0;
    reader->discarding = false;
}

void gizlet_app_line_reader_feed(
    struct gizlet_app_line_reader *reader,
    const char *data,
    size_t size,
    gizlet_app_line_cb_t on_line,
    void *userdata
) {
    while (size > 0) {
        const char *newline = memchr(data, '\n', size);
        size_t chunk = newline != NULL ? (size_t) (newline - data) : size;

        if (!reader->discarding) {
            // A line may hold at most GIZLET_APP_MAX_LINE - 1 bytes before its newline.
            if (reader->len + chunk > GIZLET_APP_MAX_LINE - 1) {
                reader->discarding = true;
                reader->len = 0;
            } else {
                memcpy(reader->buf + reader->len, data, chunk);
                reader->len += chunk;
            }
        }

        if (newline == NULL) {
            return;
        }

        if (!reader->discarding) {
            on_line(reader->buf, reader->len, userdata);
        }
        reader->len = 0;
        reader->discarding = false;

        data = newline + 1;
        size -= chunk + 1;
    }
}

/*
 * Text helpers
 */

/// Copies @p src (NULL = ""), replacing newlines (and tabs if @p replace_tabs) with spaces and
/// cutting it at a UTF-8 character boundary so it is at most @p max_bytes long.
static char *sanitize_text(const char *src, size_t max_bytes, bool replace_tabs) {
    size_t len;
    char *dst;

    if (src == NULL) {
        src = "";
    }

    len = strlen(src);
    if (len > max_bytes) {
        len = max_bytes;
        // Don't cut a multi-byte character in half.
        while (len > 0 && (((unsigned char) src[len]) & 0xC0) == 0x80) {
            len--;
        }
    }

    dst = malloc(len + 1);
    if (dst == NULL) {
        return NULL;
    }

    for (size_t i = 0; i < len; i++) {
        char c = src[i];
        if (c == '\n' || c == '\r' || (replace_tabs && c == '\t')) {
            c = ' ';
        }
        dst[i] = c;
    }
    dst[len] = '\0';
    return dst;
}

static bool str_equals(const char *a, const char *b) {
    if (a == NULL) {
        a = "";
    }
    if (b == NULL) {
        b = "";
    }
    return strcmp(a, b) == 0;
}

static bool is_empty(const char *str) {
    return str == NULL || str[0] == '\0';
}

static uint64_t default_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

/*
 * Output
 */

static int reserve_output(struct gizlet_app_client *client, size_t extra) {
    if (client->out_len + extra <= client->out_cap) {
        return 0;
    }

    size_t cap = client->out_cap ? client->out_cap : 4096;
    while (cap < client->out_len + extra) {
        cap *= 2;
    }

    char *out = realloc(client->out, cap);
    if (out == NULL) {
        return ENOMEM;
    }
    client->out = out;
    client->out_cap = cap;
    return 0;
}

/// Queues "KEYWORD" or "KEYWORD TEXT" plus newline; TEXT is cut to fit the line limit.
static int queue_line(struct gizlet_app_client *client, const char *keyword, const char *text) {
    size_t keyword_len = strlen(keyword);
    size_t text_len = 0;

    if (client->fd < 0) {
        return ENOTCONN;
    }

    if (text != NULL) {
        text_len = strlen(text);
        size_t max_text = GIZLET_APP_MAX_LINE - 2 - keyword_len;
        if (text_len > max_text) {
            text_len = max_text;
            while (text_len > 0 && (((unsigned char) text[text_len]) & 0xC0) == 0x80) {
                text_len--;
            }
        }
    }

    size_t line_len = keyword_len + (text != NULL ? 1 + text_len : 0) + 1;
    if (client->out_len + line_len > MAX_PENDING_OUTPUT) {
        // The server stopped reading. Start over with a fresh connection.
        gizlet_app_client_disconnect(client);
        return EIO;
    }

    int ok = reserve_output(client, line_len);
    if (ok != 0) {
        return ok;
    }

    char *dst = client->out + client->out_len;
    memcpy(dst, keyword, keyword_len);
    dst += keyword_len;
    if (text != NULL) {
        *dst++ = ' ';
        memcpy(dst, text, text_len);
        dst += text_len;
    }
    *dst = '\n';

    client->out_len += line_len;
    return 0;
}

static void queue_actions(struct gizlet_app_client *client) {
    static const struct {
        unsigned int bit;
        const char *name;
    } names[] = {
        { GIZLET_APP_ACTION_PLAY, "play" },     { GIZLET_APP_ACTION_PAUSE, "pause" },   { GIZLET_APP_ACTION_NEXT, "next" },
        { GIZLET_APP_ACTION_PREVIOUS, "previous" }, { GIZLET_APP_ACTION_SEEK, "seek" }, { GIZLET_APP_ACTION_SKIPTO, "skipto" },
        { GIZLET_APP_ACTION_STOP, "stop" },
    };
    char buf[128] = "";
    size_t len = 0;

    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (client->actions & names[i].bit) {
            len += (size_t) snprintf(buf + len, sizeof buf - len, "%s%s", len ? " " : "", names[i].name);
        }
    }

    queue_line(client, "commands", buf);
}

static void queue_duration(struct gizlet_app_client *client) {
    char buf[32];
    gizlet_app_format_decimal(client->duration, buf, sizeof buf);
    queue_line(client, "duration", buf);
}

static void queue_list(struct gizlet_app_client *client) {
    queue_line(client, "list-begin", client->list_heading);
    for (size_t i = 0; i < client->n_list_items; i++) {
        queue_line(client, "list-item", client->list_items[i]);
    }
    queue_line(client, "list-end", NULL);
}

static void queue_current(struct gizlet_app_client *client) {
    char buf[16];
    snprintf(buf, sizeof buf, "%d", client->current);
    queue_line(client, "current", buf);
}

static void queue_state(struct gizlet_app_client *client, bool advance) {
    const char *name = client->state == GIZLET_APP_MEDIA_PLAYING ? "playing" :
                       client->state == GIZLET_APP_MEDIA_PAUSED  ? "paused" :
                                                                   "stopped";
    char buf[48];

    if (client->position >= 0.0) {
        double position = client->position;
        if (advance && client->state == GIZLET_APP_MEDIA_PLAYING) {
            uint64_t now = client->now_ns();
            if (now > client->state_time_ns) {
                position += (double) (now - client->state_time_ns) / 1e9;
            }
        }
        char pos[32];
        gizlet_app_format_decimal(position, pos, sizeof pos);
        snprintf(buf, sizeof buf, "%s %s", name, pos);
    } else {
        snprintf(buf, sizeof buf, "%s", name);
    }

    queue_line(client, "state", buf);
}

/// Queues the whole stored session, for a fresh connection.
static void queue_session(struct gizlet_app_client *client) {
    if (client->has_actions) {
        queue_actions(client);
    }
    if (!is_empty(client->title)) {
        queue_line(client, "title", client->title);
    }
    if (!is_empty(client->artist)) {
        queue_line(client, "artist", client->artist);
    }
    if (!is_empty(client->album)) {
        queue_line(client, "album", client->album);
    }
    if (!is_empty(client->art)) {
        queue_line(client, "art", client->art);
    }
    if (client->has_duration) {
        queue_duration(client);
    }
    if (client->has_list) {
        queue_list(client);
    }
    if (client->has_current) {
        queue_current(client);
    }
    // The state line creates the session, so it goes last.
    if (client->has_state) {
        queue_state(client, true);
    }
}

/*
 * Connection
 */

struct gizlet_app_client *
gizlet_app_client_new(const char *path, const struct gizlet_app_client_callbacks *callbacks, void *userdata) {
    struct gizlet_app_client *client;

    if (path == NULL || path[0] == '\0') {
        path = getenv(GIZLET_APP_SOCKET_ENV);
    }
    if (path == NULL || path[0] == '\0') {
        path = GIZLET_APP_SOCKET_PATH;
    }

    client = calloc(1, sizeof *client);
    if (client == NULL) {
        return NULL;
    }

    client->path = strdup(path);
    if (client->path == NULL) {
        free(client);
        return NULL;
    }

    client->fd = -1;
    if (callbacks != NULL) {
        client->callbacks = *callbacks;
    }
    client->userdata = userdata;
    client->now_ns = default_now_ns;
    client->current = -1;
    client->position = -1.0;
    gizlet_app_line_reader_reset(&client->reader);
    return client;
}

static void clear_list(struct gizlet_app_client *client) {
    for (size_t i = 0; i < client->n_list_items; i++) {
        free(client->list_items[i]);
    }
    free(client->list_items);
    free(client->list_heading);
    client->list_items = NULL;
    client->n_list_items = 0;
    client->list_heading = NULL;
    client->has_list = false;
}

static void clear_session(struct gizlet_app_client *client) {
    client->has_actions = false;
    client->actions = 0;
    free(client->title);
    free(client->artist);
    free(client->album);
    free(client->art);
    client->title = client->artist = client->album = client->art = NULL;
    client->has_duration = false;
    client->duration = 0.0;
    clear_list(client);
    client->has_current = false;
    client->current = -1;
    client->has_state = false;
    client->state = GIZLET_APP_MEDIA_STOPPED;
    client->position = -1.0;
    client->state_time_ns = 0;
}

void gizlet_app_client_destroy(struct gizlet_app_client *client) {
    if (client == NULL) {
        return;
    }
    if (client->fd >= 0) {
        close(client->fd);
        client->fd = -1;
    }
    clear_session(client);
    free(client->out);
    free(client->path);
    free(client);
}

const char *gizlet_app_client_get_path(const struct gizlet_app_client *client) {
    return client->path;
}

void gizlet_app_client_set_clock(struct gizlet_app_client *client, uint64_t (*now_ns)(void)) {
    client->now_ns = now_ns != NULL ? now_ns : default_now_ns;
}

int gizlet_app_client_connect(struct gizlet_app_client *client) {
    struct sockaddr_un addr;
    int fd, ok;

    if (client->fd >= 0) {
        return 0;
    }

    if (strlen(client->path) >= sizeof addr.sun_path) {
        return ENAMETOOLONG;
    }

    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return errno;
    }

    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        ok = errno;
        close(fd);
        return ok;
    }

#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif

    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, client->path);

    // Connecting to a Unix socket never waits for the peer to accept: it succeeds right away,
    // or fails (ENOENT, ECONNREFUSED, or EAGAIN when the backlog is full). Retry later on failure.
    if (connect(fd, (struct sockaddr *) &addr, sizeof addr) != 0) {
        ok = errno;
        close(fd);
        return ok;
    }

    client->fd = fd;
    client->out_len = 0;
    gizlet_app_line_reader_reset(&client->reader);

    if (client->callbacks.on_connection_changed != NULL) {
        client->callbacks.on_connection_changed(client->userdata, true);
    }

    if (client->fd < 0) {
        return ECONNRESET;
    }

    queue_session(client);
    return gizlet_app_client_flush(client);
}

void gizlet_app_client_disconnect(struct gizlet_app_client *client) {
    if (client->fd < 0) {
        return;
    }

    close(client->fd);
    client->fd = -1;
    client->out_len = 0;
    gizlet_app_line_reader_reset(&client->reader);

    if (client->callbacks.on_connection_changed != NULL) {
        client->callbacks.on_connection_changed(client->userdata, false);
    }
}

bool gizlet_app_client_is_connected(const struct gizlet_app_client *client) {
    return client->fd >= 0;
}

int gizlet_app_client_get_fd(const struct gizlet_app_client *client) {
    return client->fd;
}

static void on_line(const char *line, size_t len, void *userdata) {
    struct gizlet_app_client *client = userdata;
    struct gizlet_app_msg msg;

    // A callback may have closed the connection while lines of the same read were pending.
    if (client->fd < 0) {
        return;
    }

    if (gizlet_app_parse_line(line, len, &msg) && client->callbacks.on_message != NULL) {
        client->callbacks.on_message(client->userdata, &msg);
    }
}

int gizlet_app_client_on_readable(struct gizlet_app_client *client) {
    char buf[4096];

    while (client->fd >= 0) {
        ssize_t n = read(client->fd, buf, sizeof buf);
        if (n > 0) {
            gizlet_app_line_reader_feed(&client->reader, buf, (size_t) n, on_line, client);
        } else if (n == 0) {
            gizlet_app_client_disconnect(client);
            return ECONNRESET;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        } else {
            int ok = errno;
            gizlet_app_client_disconnect(client);
            return ok;
        }
    }

    return 0;
}

int gizlet_app_client_flush(struct gizlet_app_client *client) {
    size_t offset = 0;

    if (client->fd < 0) {
        return ENOTCONN;
    }

    while (offset < client->out_len) {
        ssize_t n = send(client->fd, client->out + offset, client->out_len - offset, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            offset += (size_t) n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            int ok = n < 0 ? errno : EIO;
            gizlet_app_client_disconnect(client);
            return ok;
        }
    }

    if (offset > 0) {
        memmove(client->out, client->out + offset, client->out_len - offset);
        client->out_len -= offset;
    }
    return 0;
}

bool gizlet_app_client_wants_write(const struct gizlet_app_client *client) {
    return client->fd >= 0 && client->out_len > 0;
}

int gizlet_app_client_send_raw(struct gizlet_app_client *client, const char *line) {
    if (client->fd < 0) {
        return ENOTCONN;
    }

    char *text = sanitize_text(line, GIZLET_APP_MAX_LINE - 1, false);
    if (text == NULL) {
        return ENOMEM;
    }

    // queue_line() puts a space between keyword and text; a raw line has neither.
    int ok = queue_line(client, text, NULL);
    free(text);
    if (ok != 0) {
        return ok;
    }
    return gizlet_app_client_flush(client);
}

/*
 * Media session
 */

static void flush_if_connected(struct gizlet_app_client *client) {
    if (client->fd >= 0) {
        gizlet_app_client_flush(client);
    }
}

void gizlet_app_client_set_actions(struct gizlet_app_client *client, unsigned int actions) {
    actions &= GIZLET_APP_ACTION_ALL;
    if (client->has_actions && client->actions == actions) {
        return;
    }
    client->has_actions = true;
    client->actions = actions;
    if (client->fd >= 0) {
        queue_actions(client);
        flush_if_connected(client);
    }
}

/// Stores @p value into @p field and queues "KEYWORD value" when it changed.
static void update_text(struct gizlet_app_client *client, char **field, const char *keyword, char *value) {
    if (value == NULL) {
        return;
    }
    if (str_equals(*field, value)) {
        free(value);
        return;
    }
    free(*field);
    *field = value;
    if (client->fd >= 0) {
        queue_line(client, keyword, value);
    }
}

void gizlet_app_client_set_info(
    struct gizlet_app_client *client,
    const char *title,
    const char *artist,
    const char *album,
    const char *art_path,
    double duration
) {
    update_text(client, &client->title, "title", sanitize_text(title, GIZLET_APP_MAX_TEXT, false));
    update_text(client, &client->artist, "artist", sanitize_text(artist, GIZLET_APP_MAX_TEXT, false));
    update_text(client, &client->album, "album", sanitize_text(album, GIZLET_APP_MAX_TEXT, false));

    // A path that doesn't fit on one line can't be sent; clear the art instead of sending half a path.
    char *art = sanitize_text(art_path, GIZLET_APP_MAX_LINE, false);
    if (art != NULL && strlen(art) > GIZLET_APP_MAX_LINE - 2 - strlen("art")) {
        art[0] = '\0';
    }
    update_text(client, &client->art, "art", art);

    if (isfinite(duration) && duration >= 0.0) {
        if (!client->has_duration || client->duration != duration) {
            client->has_duration = true;
            client->duration = duration;
            if (client->fd >= 0) {
                queue_duration(client);
            }
        }
    } else if (client->has_duration) {
        // Unknown for this track: `duration` alone clears the last track's length.
        client->has_duration = false;
        if (client->fd >= 0) {
            queue_line(client, "duration", "");
        }
    }

    flush_if_connected(client);
}

void gizlet_app_client_set_list(
    struct gizlet_app_client *client,
    const char *heading,
    const struct gizlet_app_media_item *items,
    size_t n_items
) {
    char *new_heading;
    char **new_items = NULL;

    if (n_items > GIZLET_APP_MAX_ITEMS) {
        n_items = GIZLET_APP_MAX_ITEMS;
    }
    if (items == NULL) {
        n_items = 0;
    }

    new_heading = sanitize_text(heading, GIZLET_APP_MAX_TEXT, false);
    if (new_heading == NULL) {
        return;
    }

    if (n_items > 0) {
        new_items = calloc(n_items, sizeof *new_items);
        if (new_items == NULL) {
            free(new_heading);
            return;
        }
    }

    for (size_t i = 0; i < n_items; i++) {
        char *title = sanitize_text(items[i].title, GIZLET_APP_MAX_TEXT, true);
        char *subtitle = sanitize_text(items[i].subtitle, GIZLET_APP_MAX_TEXT, true);
        char *line = NULL;

        if (title != NULL && subtitle != NULL) {
            size_t title_len = strlen(title), subtitle_len = strlen(subtitle);
            line = malloc(title_len + 1 + subtitle_len + 1);
            if (line != NULL) {
                memcpy(line, title, title_len);
                if (subtitle_len > 0) {
                    line[title_len] = '\t';
                    memcpy(line + title_len + 1, subtitle, subtitle_len + 1);
                } else {
                    line[title_len] = '\0';
                }
            }
        }
        free(title);
        free(subtitle);

        if (line == NULL) {
            for (size_t j = 0; j < i; j++) {
                free(new_items[j]);
            }
            free(new_items);
            free(new_heading);
            return;
        }
        new_items[i] = line;
    }

    bool same = client->has_list && client->n_list_items == n_items && str_equals(client->list_heading, new_heading);
    for (size_t i = 0; same && i < n_items; i++) {
        same = strcmp(client->list_items[i], new_items[i]) == 0;
    }

    if (same) {
        for (size_t i = 0; i < n_items; i++) {
            free(new_items[i]);
        }
        free(new_items);
        free(new_heading);
        return;
    }

    clear_list(client);
    client->has_list = true;
    client->list_heading = new_heading;
    client->list_items = new_items;
    client->n_list_items = n_items;

    if (client->fd >= 0) {
        queue_list(client);
        flush_if_connected(client);
    }
}

void gizlet_app_client_set_current(struct gizlet_app_client *client, int index) {
    if (index < -1) {
        index = -1;
    }
    if (client->has_current && client->current == index) {
        return;
    }
    client->has_current = true;
    client->current = index;
    if (client->fd >= 0) {
        queue_current(client);
        flush_if_connected(client);
    }
}

void gizlet_app_client_set_state(struct gizlet_app_client *client, enum gizlet_app_media_state state, double position) {
    if (state != GIZLET_APP_MEDIA_PLAYING && state != GIZLET_APP_MEDIA_PAUSED) {
        state = GIZLET_APP_MEDIA_STOPPED;
    }
    client->has_state = true;
    client->state = state;
    client->position = isfinite(position) && position >= 0.0 ? position : -1.0;
    client->state_time_ns = client->now_ns();
    if (client->fd >= 0) {
        queue_state(client, false);
        flush_if_connected(client);
    }
}

void gizlet_app_client_end(struct gizlet_app_client *client) {
    clear_session(client);
    if (client->fd >= 0) {
        queue_line(client, "end", NULL);
        flush_if_connected(client);
    }
}

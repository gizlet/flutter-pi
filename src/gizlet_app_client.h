// SPDX-License-Identifier: MIT
/*
 * Gizlet app.sock client
 *
 * Talks the line protocol of /run/gizlet/app.sock (served by gizlet-system-ui on Gizlet OS):
 * parses system -> app lines, formats app -> system lines, keeps the media session the app
 * has reported so it can be sent again after a reconnect, and owns the non-blocking socket.
 *
 * This file has no flutter-pi or engine dependencies, so it can be unit tested on its own.
 * The event loop integration lives in src/plugins/gizlet_app.c.
 */

#ifndef _FLUTTERPI_SRC_GIZLET_APP_CLIENT_H
#define _FLUTTERPI_SRC_GIZLET_APP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GIZLET_APP_SOCKET_PATH "/run/gizlet/app.sock"
#define GIZLET_APP_SOCKET_ENV "GIZLET_APP_SOCKET"

/// Longest line, including the trailing newline.
#define GIZLET_APP_MAX_LINE 1024
/// Longest title, artist, album, list heading, item title or item subtitle, in bytes.
#define GIZLET_APP_MAX_TEXT 200
/// Most list items the system accepts; more are not sent.
#define GIZLET_APP_MAX_ITEMS 200

#define GIZLET_APP_ACTION_PLAY (1u << 0)
#define GIZLET_APP_ACTION_PAUSE (1u << 1)
#define GIZLET_APP_ACTION_NEXT (1u << 2)
#define GIZLET_APP_ACTION_PREVIOUS (1u << 3)
#define GIZLET_APP_ACTION_SEEK (1u << 4)
#define GIZLET_APP_ACTION_SKIPTO (1u << 5)
#define GIZLET_APP_ACTION_STOP (1u << 6)
#define GIZLET_APP_ACTION_ALL 0x7fu

enum gizlet_app_msg_kind {
    GIZLET_APP_MSG_UNKNOWN = 0,
    GIZLET_APP_MSG_FOCUS_OFF,
    GIZLET_APP_MSG_FOCUS_ON,
    GIZLET_APP_MSG_BACKGROUND,
    GIZLET_APP_MSG_FOREGROUND,
    GIZLET_APP_MSG_PLAY,
    GIZLET_APP_MSG_PAUSE,
    GIZLET_APP_MSG_NEXT,
    GIZLET_APP_MSG_PREVIOUS,
    GIZLET_APP_MSG_STOP,
    GIZLET_APP_MSG_SEEK,
    GIZLET_APP_MSG_SKIPTO,
    GIZLET_APP_MSG_VOLUME,
    GIZLET_APP_MSG_OUTPUT,
    GIZLET_APP_MSG_OTHER_AUDIO_ON,
    GIZLET_APP_MSG_OTHER_AUDIO_OFF,
};

/// A parsed system -> app line.
struct gizlet_app_msg {
    enum gizlet_app_msg_kind kind;
    /// GIZLET_APP_MSG_SEEK: absolute position in seconds.
    double seconds;
    /// GIZLET_APP_MSG_SKIPTO: list index.
    int index;
    /// GIZLET_APP_MSG_VOLUME: 0..1.
    double volume;
};

/**
 * @brief Parses one system -> app line, without its newline (a trailing '\r' is ignored).
 *
 * @returns true and fills @p msg_out for a known, well-formed line; false for anything else,
 *          which the caller ignores.
 */
bool gizlet_app_parse_line(const char *line, size_t len, struct gizlet_app_msg *msg_out);

/// Name of a command message ("play", "seek", ...), or NULL if @p kind is not a media command.
const char *gizlet_app_msg_command_name(enum gizlet_app_msg_kind kind);

/**
 * @brief Parses a locale-independent decimal number: optional '-', digits, optional '.' and digits.
 *
 * The whole of [str, str + len) must be the number.
 */
bool gizlet_app_parse_decimal(const char *str, size_t len, double *value_out);

/// Formats @p value with at most three decimals and no trailing zeros ("0", "12.5", "-1").
void gizlet_app_format_decimal(double value, char *buf, size_t size);

/// Splits a byte stream into lines of at most GIZLET_APP_MAX_LINE bytes; longer lines are dropped whole.
struct gizlet_app_line_reader {
    char buf[GIZLET_APP_MAX_LINE];
    size_t len;
    bool discarding;
};

typedef void (*gizlet_app_line_cb_t)(const char *line, size_t len, void *userdata);

void gizlet_app_line_reader_reset(struct gizlet_app_line_reader *reader);

void gizlet_app_line_reader_feed(
    struct gizlet_app_line_reader *reader,
    const char *data,
    size_t size,
    gizlet_app_line_cb_t on_line,
    void *userdata
);

enum gizlet_app_media_state {
    GIZLET_APP_MEDIA_STOPPED = 0,
    GIZLET_APP_MEDIA_PLAYING = 1,
    GIZLET_APP_MEDIA_PAUSED = 2,
};

struct gizlet_app_media_item {
    const char *title;
    const char *subtitle;  // NULL or "" = none
};

struct gizlet_app_client_callbacks {
    /// A known system -> app line arrived.
    void (*on_message)(void *userdata, const struct gizlet_app_msg *msg);
    /// The connection was established (true) or lost (false).
    void (*on_connection_changed)(void *userdata, bool connected);
};

struct gizlet_app_client;

/**
 * @brief Creates a client for the socket at @p path (NULL: $GIZLET_APP_SOCKET, else /run/gizlet/app.sock).
 *
 * Does not connect; call @ref gizlet_app_client_connect.
 */
struct gizlet_app_client *
gizlet_app_client_new(const char *path, const struct gizlet_app_client_callbacks *callbacks, void *userdata);

void gizlet_app_client_destroy(struct gizlet_app_client *client);

const char *gizlet_app_client_get_path(const struct gizlet_app_client *client);

/**
 * @brief Tries to connect without blocking. On success sends the whole stored session.
 *
 * @returns 0 when connected (or already connected), otherwise an errno value. The caller retries later.
 */
int gizlet_app_client_connect(struct gizlet_app_client *client);

/// Closes the connection, if any. Calls on_connection_changed(false) if it was connected.
void gizlet_app_client_disconnect(struct gizlet_app_client *client);

bool gizlet_app_client_is_connected(const struct gizlet_app_client *client);

/// The socket fd, or -1 when not connected.
int gizlet_app_client_get_fd(const struct gizlet_app_client *client);

/**
 * @brief Reads everything available and dispatches complete lines.
 *
 * Disconnects (and returns the error) on EOF or a socket error.
 */
int gizlet_app_client_on_readable(struct gizlet_app_client *client);

/// Writes as much of the pending output as the socket accepts. Disconnects on error.
int gizlet_app_client_flush(struct gizlet_app_client *client);

/// True when output is pending, i.e. the caller should wait for the socket to become writable.
bool gizlet_app_client_wants_write(const struct gizlet_app_client *client);

/// Sends a raw line (without newline) when connected; not stored. Used for "background ok".
int gizlet_app_client_send_raw(struct gizlet_app_client *client, const char *line);

/*
 * Media session. Each call stores the value (so it is sent again after a reconnect) and,
 * when connected, sends it right away.
 */

/// Bit mask of GIZLET_APP_ACTION_*.
void gizlet_app_client_set_actions(struct gizlet_app_client *client, unsigned int actions);

/**
 * @brief Track info. NULL or "" clears a field.
 *
 * @param duration seconds; 0 = live stream; NaN or < 0 = unknown, which clears a
 *                 length sent before (`duration` alone).
 */
void gizlet_app_client_set_info(
    struct gizlet_app_client *client,
    const char *title,
    const char *artist,
    const char *album,
    const char *art_path,
    double duration
);

/// Replaces the list. @p n_items 0 = no list. Items past GIZLET_APP_MAX_ITEMS are dropped.
void gizlet_app_client_set_list(
    struct gizlet_app_client *client,
    const char *heading,
    const struct gizlet_app_media_item *items,
    size_t n_items
);

/// Index into the list of what plays now, -1 = none.
void gizlet_app_client_set_current(struct gizlet_app_client *client, int index);

/// Playback state; @p position in seconds, NaN or < 0 = unknown.
void gizlet_app_client_set_state(struct gizlet_app_client *client, enum gizlet_app_media_state state, double position);

/// Ends the session and forgets everything that was set.
void gizlet_app_client_end(struct gizlet_app_client *client);

/// Overrides the monotonic clock used to advance a playing position on reconnect (tests).
void gizlet_app_client_set_clock(struct gizlet_app_client *client, uint64_t (*now_ns)(void));

#endif  // _FLUTTERPI_SRC_GIZLET_APP_CLIENT_H

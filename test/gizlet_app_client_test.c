// SPDX-License-Identifier: MIT
/*
 * Tests for the app.sock line protocol and client (src/gizlet_app_client.c),
 * including a fake gizlet-system-ui server on a Unix socket in a temp directory.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <unity.h>

#include "gizlet_app_client.h"

/*
 * Parser
 */

static struct gizlet_app_msg parse(const char *line) {
    struct gizlet_app_msg msg;
    TEST_ASSERT_TRUE_MESSAGE(gizlet_app_parse_line(line, strlen(line), &msg), line);
    return msg;
}

static void assert_ignored(const char *line) {
    struct gizlet_app_msg msg;
    TEST_ASSERT_FALSE_MESSAGE(gizlet_app_parse_line(line, strlen(line), &msg), line);
}

static void test_parse_system_lines(void) {
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_FOCUS_OFF, parse("focus off").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_FOCUS_ON, parse("focus on").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_BACKGROUND, parse("background").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_FOREGROUND, parse("foreground").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_PLAY, parse("play").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_PAUSE, parse("pause").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_NEXT, parse("next").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_PREVIOUS, parse("previous").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_STOP, parse("stop").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_OUTPUT, parse("output").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_OTHER_AUDIO_ON, parse("other-audio on").kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_OTHER_AUDIO_OFF, parse("other-audio off").kind);

    struct gizlet_app_msg seek = parse("seek 83.25");
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_SEEK, seek.kind);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 83.25, seek.seconds);

    struct gizlet_app_msg skipto = parse("skipto 3");
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_SKIPTO, skipto.kind);
    TEST_ASSERT_EQUAL_INT(3, skipto.index);

    struct gizlet_app_msg volume = parse("volume 0.80");
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_VOLUME, volume.kind);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.8, volume.volume);

    // Clamped into 0..1.
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 1.0, parse("volume 1.50").volume);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.0, parse("volume -0.5").volume);

    // A CR before the newline is tolerated.
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_PLAY, parse("play\r").kind);
    // A trailing space with no argument is the same as no argument.
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_BACKGROUND, parse("background ").kind);
}

static void test_parse_ignores_unknown_and_malformed_lines(void) {
    assert_ignored("");
    assert_ignored("hello");
    assert_ignored("focus");
    assert_ignored("focus maybe");
    assert_ignored("seek");
    assert_ignored("seek abc");
    assert_ignored("seek 1,5");
    assert_ignored("skipto -1");
    assert_ignored("skipto 1.5");
    assert_ignored("skipto 99999999999");
    assert_ignored("volume");
    assert_ignored("volume loud");
    assert_ignored("other-audio");
    assert_ignored("play now");
    assert_ignored("PLAY");
    assert_ignored("background ok");
}

static void test_decimal_format_and_parse(void) {
    char buf[32];
    double value;

    gizlet_app_format_decimal(0.0, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("0", buf);
    gizlet_app_format_decimal(215.5, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("215.5", buf);
    gizlet_app_format_decimal(12.3456, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("12.346", buf);
    gizlet_app_format_decimal(3.0001, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("3", buf);
    gizlet_app_format_decimal(-1.25, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("-1.25", buf);
    gizlet_app_format_decimal(NAN, buf, sizeof buf);
    TEST_ASSERT_EQUAL_STRING("0", buf);

    TEST_ASSERT_TRUE(gizlet_app_parse_decimal("0.80", 4, &value));
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.8, value);
    TEST_ASSERT_TRUE(gizlet_app_parse_decimal("12", 2, &value));
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 12.0, value);
    TEST_ASSERT_TRUE(gizlet_app_parse_decimal(".5", 2, &value));
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.5, value);
    TEST_ASSERT_FALSE(gizlet_app_parse_decimal(".", 1, &value));
    TEST_ASSERT_FALSE(gizlet_app_parse_decimal("1.2.3", 5, &value));
    TEST_ASSERT_FALSE(gizlet_app_parse_decimal("1e3", 3, &value));
    TEST_ASSERT_FALSE(gizlet_app_parse_decimal(" 1", 2, &value));
}

/*
 * Line reader
 */

struct collected_lines {
    char lines[8][GIZLET_APP_MAX_LINE + 1];
    size_t n;
};

static void collect_line(const char *line, size_t len, void *userdata) {
    struct collected_lines *collected = userdata;
    if (collected->n < 8) {
        memcpy(collected->lines[collected->n], line, len);
        collected->lines[collected->n][len] = '\0';
    }
    collected->n++;
}

static void test_line_reader_splits_and_drops_long_lines(void) {
    struct gizlet_app_line_reader reader;
    struct collected_lines collected = { 0 };

    gizlet_app_line_reader_reset(&reader);

    // Lines split across reads are joined.
    gizlet_app_line_reader_feed(&reader, "vol", 3, collect_line, &collected);
    gizlet_app_line_reader_feed(&reader, "ume 0.5\nplay\npa", 15, collect_line, &collected);
    TEST_ASSERT_EQUAL_UINT(2, collected.n);
    TEST_ASSERT_EQUAL_STRING("volume 0.5", collected.lines[0]);
    TEST_ASSERT_EQUAL_STRING("play", collected.lines[1]);

    // A 1024-byte line (1023 bytes + newline) is the longest that is kept.
    char *longest = malloc(GIZLET_APP_MAX_LINE);
    memset(longest, 'a', GIZLET_APP_MAX_LINE - 1);
    longest[GIZLET_APP_MAX_LINE - 1] = '\n';
    gizlet_app_line_reader_feed(&reader, "use\n", 4, collect_line, &collected);
    gizlet_app_line_reader_feed(&reader, longest, GIZLET_APP_MAX_LINE, collect_line, &collected);
    TEST_ASSERT_EQUAL_UINT(4, collected.n);
    TEST_ASSERT_EQUAL_STRING("pause", collected.lines[2]);
    TEST_ASSERT_EQUAL_UINT(GIZLET_APP_MAX_LINE - 1, strlen(collected.lines[3]));

    // One byte more and the whole line is dropped, even when it arrives in pieces;
    // the next line is read normally.
    char *too_long = malloc(GIZLET_APP_MAX_LINE + 1);
    memset(too_long, 'b', GIZLET_APP_MAX_LINE);
    too_long[GIZLET_APP_MAX_LINE] = '\n';
    gizlet_app_line_reader_feed(&reader, too_long, 600, collect_line, &collected);
    gizlet_app_line_reader_feed(&reader, too_long + 600, GIZLET_APP_MAX_LINE + 1 - 600, collect_line, &collected);
    gizlet_app_line_reader_feed(&reader, "stop\n", 5, collect_line, &collected);
    TEST_ASSERT_EQUAL_UINT(5, collected.n);
    TEST_ASSERT_EQUAL_STRING("stop", collected.lines[4]);

    free(longest);
    free(too_long);
}

/*
 * Fake gizlet-system-ui
 */

struct fake_server {
    char dir[64];
    char path[128];
    int listen_fd;
    int conn_fd;
    char buf[64 * 1024];
    size_t len;
};

static void fake_server_listen(struct fake_server *server) {
    struct sockaddr_un addr = { .sun_family = AF_UNIX };

    server->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    TEST_ASSERT_TRUE(server->listen_fd >= 0);
    strcpy(addr.sun_path, server->path);
    unlink(server->path);
    TEST_ASSERT_EQUAL_INT(0, bind(server->listen_fd, (struct sockaddr *) &addr, sizeof addr));
    TEST_ASSERT_EQUAL_INT(0, listen(server->listen_fd, 4));
}

static void fake_server_init(struct fake_server *server) {
    memset(server, 0, sizeof *server);
    strcpy(server->dir, "/tmp/gizlet-app-test-XXXXXX");
    TEST_ASSERT_NOT_NULL(mkdtemp(server->dir));
    snprintf(server->path, sizeof server->path, "%s/app.sock", server->dir);
    server->listen_fd = -1;
    server->conn_fd = -1;
}

static void fake_server_accept(struct fake_server *server) {
    struct pollfd pfd = { .fd = server->listen_fd, .events = POLLIN };
    TEST_ASSERT_EQUAL_INT(1, poll(&pfd, 1, 2000));
    server->conn_fd = accept(server->listen_fd, NULL, NULL);
    TEST_ASSERT_TRUE(server->conn_fd >= 0);
    server->len = 0;
}

static void fake_server_close(struct fake_server *server) {
    if (server->conn_fd >= 0) {
        close(server->conn_fd);
        server->conn_fd = -1;
    }
    if (server->listen_fd >= 0) {
        close(server->listen_fd);
        server->listen_fd = -1;
    }
    unlink(server->path);
}

static void fake_server_destroy(struct fake_server *server) {
    fake_server_close(server);
    rmdir(server->dir);
}

/// Reads whatever the client sent until @p expected is in the buffer (or 2 s pass).
static void fake_server_expect(struct fake_server *server, const char *expected) {
    for (int i = 0; i < 200 && strstr(server->buf, expected) == NULL; i++) {
        struct pollfd pfd = { .fd = server->conn_fd, .events = POLLIN };
        if (poll(&pfd, 1, 10) == 1) {
            ssize_t n = read(server->conn_fd, server->buf + server->len, sizeof server->buf - server->len - 1);
            if (n > 0) {
                server->len += (size_t) n;
                server->buf[server->len] = '\0';
            }
        }
    }
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(server->buf, expected), server->buf);
}

static void fake_server_clear(struct fake_server *server) {
    server->len = 0;
    server->buf[0] = '\0';
}

static void fake_server_send(struct fake_server *server, const char *text) {
    TEST_ASSERT_EQUAL_INT((int) strlen(text), (int) write(server->conn_fd, text, strlen(text)));
}

struct client_events {
    int connected;
    int disconnected;
    struct gizlet_app_msg messages[16];
    int n_messages;
};

static void on_message(void *userdata, const struct gizlet_app_msg *msg) {
    struct client_events *events = userdata;
    if (events->n_messages < 16) {
        events->messages[events->n_messages] = *msg;
    }
    events->n_messages++;
}

static void on_connection_changed(void *userdata, bool connected) {
    struct client_events *events = userdata;
    if (connected) {
        events->connected++;
    } else {
        events->disconnected++;
    }
}

static const struct gizlet_app_client_callbacks callbacks = {
    .on_message = on_message,
    .on_connection_changed = on_connection_changed,
};

/// Lets the client read until it has seen @p n messages or the connection drops.
static void pump_client(struct gizlet_app_client *client, struct client_events *events, int n) {
    for (int i = 0; i < 200 && events->n_messages < n && gizlet_app_client_is_connected(client); i++) {
        struct pollfd pfd = { .fd = gizlet_app_client_get_fd(client), .events = POLLIN };
        if (poll(&pfd, 1, 10) == 1) {
            gizlet_app_client_on_readable(client);
        }
    }
}

static uint64_t fake_now_ns = 0;
static uint64_t fake_clock(void) {
    return fake_now_ns;
}

static void test_client_without_server_is_a_noop(void) {
    struct fake_server server;
    struct client_events events = { 0 };

    fake_server_init(&server);

    struct gizlet_app_client *client = gizlet_app_client_new(server.path, &callbacks, &events);
    TEST_ASSERT_NOT_NULL(client);

    int ok = gizlet_app_client_connect(client);
    TEST_ASSERT_TRUE(ok == ENOENT || ok == ECONNREFUSED);
    TEST_ASSERT_FALSE(gizlet_app_client_is_connected(client));
    TEST_ASSERT_EQUAL_INT(-1, gizlet_app_client_get_fd(client));

    // Session calls just store the session.
    gizlet_app_client_set_actions(client, GIZLET_APP_ACTION_PLAY);
    gizlet_app_client_set_state(client, GIZLET_APP_MEDIA_PLAYING, -1);
    TEST_ASSERT_EQUAL_INT(ENOTCONN, gizlet_app_client_send_raw(client, "background ok"));
    TEST_ASSERT_EQUAL_INT(0, events.connected);

    gizlet_app_client_destroy(client);
    fake_server_destroy(&server);
}

static void test_client_session_roundtrip_with_fake_server(void) {
    struct fake_server server;
    struct client_events events = { 0 };

    fake_server_init(&server);
    fake_server_listen(&server);

    // The path comes from GIZLET_APP_SOCKET when none is given.
    setenv(GIZLET_APP_SOCKET_ENV, server.path, 1);
    struct gizlet_app_client *client = gizlet_app_client_new(NULL, &callbacks, &events);
    unsetenv(GIZLET_APP_SOCKET_ENV);
    TEST_ASSERT_NOT_NULL(client);
    TEST_ASSERT_EQUAL_STRING(server.path, gizlet_app_client_get_path(client));
    gizlet_app_client_set_clock(client, fake_clock);

    TEST_ASSERT_EQUAL_INT(0, gizlet_app_client_connect(client));
    TEST_ASSERT_EQUAL_INT(1, events.connected);
    fake_server_accept(&server);

    // The Live example from the design.
    gizlet_app_client_set_actions(
        client,
        GIZLET_APP_ACTION_PLAY | GIZLET_APP_ACTION_PAUSE | GIZLET_APP_ACTION_NEXT | GIZLET_APP_ACTION_PREVIOUS |
            GIZLET_APP_ACTION_SKIPTO | GIZLET_APP_ACTION_STOP
    );
    gizlet_app_client_set_info(client, "城市夜跑电台", "Lofi · 24 小时", NULL, "/data/art/1.png", 0.0);
    const struct gizlet_app_media_item items[] = {
        { "城市夜跑电台", "Lofi · 24 小时" },
        { "海边慢摇", "Chill · 厦门" },
        { "深夜新闻", NULL },
    };
    gizlet_app_client_set_list(client, "频道", items, 3);
    gizlet_app_client_set_current(client, 0);
    fake_now_ns = 1000000000ULL;
    gizlet_app_client_set_state(client, GIZLET_APP_MEDIA_PLAYING, -1);

    fake_server_expect(&server, "state playing\n");
    TEST_ASSERT_EQUAL_STRING(
        "commands play pause next previous skipto stop\n"
        "title 城市夜跑电台\n"
        "artist Lofi · 24 小时\n"
        "art /data/art/1.png\n"
        "duration 0\n"
        "list-begin 频道\n"
        "list-item 城市夜跑电台\tLofi · 24 小时\n"
        "list-item 海边慢摇\tChill · 厦门\n"
        "list-item 深夜新闻\n"
        "list-end\n"
        "current 0\n"
        "state playing\n",
        server.buf
    );
    fake_server_clear(&server);

    // Unchanged values are not sent again; changed ones are, and clearing sends an empty text.
    gizlet_app_client_set_list(client, "频道", items, 3);
    gizlet_app_client_set_current(client, 0);
    gizlet_app_client_set_info(client, "深夜新闻", NULL, NULL, "/data/art/1.png", 0.0);
    gizlet_app_client_set_current(client, 2);
    gizlet_app_client_set_state(client, GIZLET_APP_MEDIA_PAUSED, 12.5);
    fake_server_expect(&server, "state paused 12.5\n");
    TEST_ASSERT_EQUAL_STRING("title 深夜新闻\nartist \ncurrent 2\nstate paused 12.5\n", server.buf);
    fake_server_clear(&server);

    // A track of unknown length clears the last one's, once; a known one sets it again.
    gizlet_app_client_set_info(client, "深夜新闻", NULL, NULL, "/data/art/1.png", NAN);
    gizlet_app_client_set_info(client, "深夜新闻", NULL, NULL, "/data/art/1.png", -1.0);
    gizlet_app_client_set_info(client, "深夜新闻", NULL, NULL, "/data/art/1.png", 0.0);
    gizlet_app_client_set_state(client, GIZLET_APP_MEDIA_PAUSED, 20.0);
    fake_server_expect(&server, "state paused 20\n");
    TEST_ASSERT_EQUAL_STRING("duration \nduration 0\nstate paused 20\n", server.buf);
    fake_server_clear(&server);

    // Newlines and tabs can't break the protocol; long text is cut at a character boundary.
    char long_title[400];
    strcpy(long_title, "a\nb");
    for (size_t i = 3; i + 3 < sizeof long_title; i += 3) {
        memcpy(long_title + i, "频", 3);
        long_title[i + 3] = '\0';
    }
    gizlet_app_client_set_info(client, long_title, NULL, NULL, "/data/art/1.png", 0.0);
    const struct gizlet_app_media_item tabbed[] = { { "a\tb", "c\nd" } };
    gizlet_app_client_set_list(client, "", tabbed, 1);
    fake_server_expect(&server, "list-end\n");
    char *title_line = strstr(server.buf, "title a b");
    TEST_ASSERT_NOT_NULL(title_line);
    size_t title_len = strcspn(title_line + 6, "\n");
    TEST_ASSERT_TRUE(title_len <= GIZLET_APP_MAX_TEXT);
    TEST_ASSERT_EQUAL_INT(0, (int) ((title_len - 3) % 3));
    TEST_ASSERT_NOT_NULL(strstr(server.buf, "list-begin \nlist-item a b\tc d\nlist-end\n"));
    fake_server_clear(&server);

    // System -> app lines reach the callback; unknown and partial lines don't.
    fake_server_send(&server, "volume 0.80\nfocus off\nunknown thing\nskipto 3\nseek 42.5\nback");
    pump_client(client, &events, 4);
    TEST_ASSERT_EQUAL_INT(4, events.n_messages);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_VOLUME, events.messages[0].kind);
    TEST_ASSERT_DOUBLE_WITHIN(1e-9, 0.8, events.messages[0].volume);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_FOCUS_OFF, events.messages[1].kind);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_SKIPTO, events.messages[2].kind);
    TEST_ASSERT_EQUAL_INT(3, events.messages[2].index);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_SEEK, events.messages[3].kind);
    fake_server_send(&server, "ground\n");
    pump_client(client, &events, 5);
    TEST_ASSERT_EQUAL_INT(5, events.n_messages);
    TEST_ASSERT_EQUAL_INT(GIZLET_APP_MSG_BACKGROUND, events.messages[4].kind);

    // Replies are not part of the session.
    TEST_ASSERT_EQUAL_INT(0, gizlet_app_client_send_raw(client, "background ok"));
    fake_server_expect(&server, "background ok\n");
    fake_server_clear(&server);

    // Server goes away: the client notices and works on without it.
    fake_server_close(&server);
    pump_client(client, &events, 100);
    TEST_ASSERT_FALSE(gizlet_app_client_is_connected(client));
    TEST_ASSERT_EQUAL_INT(1, events.disconnected);
    gizlet_app_client_set_state(client, GIZLET_APP_MEDIA_PLAYING, 30.0);
    fake_now_ns += 5000000000ULL;

    // Server comes back: the whole session is sent again, with the position moved on.
    fake_server_listen(&server);
    TEST_ASSERT_EQUAL_INT(0, gizlet_app_client_connect(client));
    TEST_ASSERT_EQUAL_INT(2, events.connected);
    fake_server_accept(&server);
    fake_server_expect(&server, "state playing 35\n");
    TEST_ASSERT_EQUAL_STRING_LEN("commands play pause next previous skipto stop\ntitle a b", server.buf, 55);
    TEST_ASSERT_NOT_NULL(strstr(server.buf, "\nart /data/art/1.png\nduration 0\nlist-begin \nlist-item a b\tc d\nlist-end\ncurrent 2\nstate playing 35\n"));
    TEST_ASSERT_NULL(strstr(server.buf, "artist"));
    fake_server_clear(&server);

    // end forgets the session; a reconnect after it sends nothing.
    gizlet_app_client_end(client);
    fake_server_expect(&server, "end\n");
    TEST_ASSERT_EQUAL_STRING("end\n", server.buf);
    fake_server_clear(&server);
    close(server.conn_fd);
    server.conn_fd = -1;
    pump_client(client, &events, 100);
    TEST_ASSERT_EQUAL_INT(2, events.disconnected);
    TEST_ASSERT_EQUAL_INT(0, gizlet_app_client_connect(client));
    fake_server_accept(&server);
    gizlet_app_client_set_actions(client, 0);
    fake_server_expect(&server, "commands \n");
    TEST_ASSERT_EQUAL_STRING("commands \n", server.buf);

    gizlet_app_client_destroy(client);
    fake_server_destroy(&server);
}

void setUp(void) {
}

void tearDown(void) {
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_system_lines);
    RUN_TEST(test_parse_ignores_unknown_and_malformed_lines);
    RUN_TEST(test_decimal_format_and_parse);
    RUN_TEST(test_line_reader_splits_and_drops_long_lines);
    RUN_TEST(test_client_without_server_is_a_noop);
    RUN_TEST(test_client_session_roundtrip_with_fake_server);
    return UNITY_END();
}

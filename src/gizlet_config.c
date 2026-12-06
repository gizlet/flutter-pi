// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include "gizlet_config.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GIZLET_MAX_LOGICAL_DIM 16384

static const char *skip_ws(const char *p) {
    while (*p != '\0' && isspace((unsigned char) *p)) {
        p++;
    }
    return p;
}

static void trim_trailing_ws(char *s) {
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char) s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool str_ieq(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char) *a) != tolower((unsigned char) *b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

bool gizlet_parse_size_string(const char *str, struct vec2i *out) {
    if (str == NULL || out == NULL) {
        return false;
    }

    const char *p = skip_ws(str);
    if (!isdigit((unsigned char) *p)) {
        return false;
    }

    errno = 0;
    char *end = NULL;
    long w = strtol(p, &end, 10);
    if (errno != 0 || end == p || w <= 0 || w > GIZLET_MAX_LOGICAL_DIM) {
        return false;
    }

    if (*end != 'x' && *end != 'X' && *end != ',') {
        return false;
    }

    const char *hp = end + 1;
    if (!isdigit((unsigned char) *hp)) {
        return false;
    }

    errno = 0;
    char *hend = NULL;
    long h = strtol(hp, &hend, 10);
    if (errno != 0 || hend == hp || h <= 0 || h > GIZLET_MAX_LOGICAL_DIM) {
        return false;
    }

    const char *tail = skip_ws(hend);
    if (*tail != '\0') {
        return false;
    }

    out->x = (int) w;
    out->y = (int) h;
    return true;
}

bool gizlet_load_logical_size_from_bundle(const char *bundle_path, struct vec2i *out) {
    if (bundle_path == NULL || bundle_path[0] == '\0' || out == NULL) {
        return false;
    }

    char *conf_path = NULL;
    if (asprintf(&conf_path, "%s/flutter-pi.conf", bundle_path) < 0 || conf_path == NULL) {
        return false;
    }

    FILE *fp = fopen(conf_path, "r");
    free(conf_path);
    if (fp == NULL) {
        return false;
    }

    bool found = false;
    char line[256];
    while (fgets(line, sizeof line, fp) != NULL) {
        const char *p = skip_ws(line);
        if (*p == '\0' || *p == '#') {
            continue;
        }
        const char *eq = strchr(p, '=');
        if (eq == NULL) {
            continue;
        }

        size_t key_len = (size_t) (eq - p);
        while (key_len > 0 && isspace((unsigned char) p[key_len - 1])) {
            key_len--;
        }

        if (key_len == strlen("logical_size") && strncmp(p, "logical_size", key_len) == 0) {
            char val[128];
            const char *vp = skip_ws(eq + 1);
            size_t vlen = strlen(vp);
            if (vlen >= sizeof val) {
                vlen = sizeof val - 1;
            }
            memcpy(val, vp, vlen);
            val[vlen] = '\0';
            char *hash = strchr(val, '#');
            if (hash != NULL) {
                *hash = '\0';
            }
            trim_trailing_ws(val);

            struct vec2i parsed;
            if (gizlet_parse_size_string(val, &parsed)) {
                *out = parsed;
                found = true;
            }
        }
    }

    fclose(fp);
    return found;
}

bool gizlet_resolve_logical_size(
    bool has_cli_size,
    struct vec2i cli_size,
    const char *env_value,
    const char *bundle_path,
    struct vec2i *out
) {
    if (out == NULL) {
        return false;
    }

    if (has_cli_size && cli_size.x > 0 && cli_size.y > 0) {
        *out = cli_size;
        return true;
    }

    if (env_value != NULL) {
        const char *trimmed = skip_ws(env_value);
        if (*trimmed != '\0') {
            char buf[64];
            size_t len = strlen(trimmed);
            if (len >= sizeof buf) {
                len = sizeof buf - 1;
            }
            memcpy(buf, trimmed, len);
            buf[len] = '\0';
            trim_trailing_ws(buf);

            if (str_ieq(buf, "native") || str_ieq(buf, "off") || str_ieq(buf, "none") || strcmp(buf, "0") == 0) {
                return false;
            }
            if (gizlet_parse_size_string(buf, out)) {
                return true;
            }
        }
    }

    return gizlet_load_logical_size_from_bundle(bundle_path, out);
}

struct aa_rect gizlet_compute_aspect_fit_rect(struct vec2i src_size, struct vec2i dst_size) {
    if (dst_size.x <= 0 || dst_size.y <= 0) {
        return AA_RECT_FROM_COORDS(0, 0, 0, 0);
    }
    if (src_size.x <= 0 || src_size.y <= 0) {
        return AA_RECT_FROM_COORDS(0, 0, dst_size.x, dst_size.y);
    }

    int64_t lhs = (int64_t) src_size.x * (int64_t) dst_size.y;
    int64_t rhs = (int64_t) dst_size.x * (int64_t) src_size.y;

    if (lhs == rhs) {
        return AA_RECT_FROM_COORDS(0, 0, dst_size.x, dst_size.y);
    }

    if (lhs > rhs) {
        // Source is wider than destination -> fit width, letterbox top/bottom.
        int out_w = dst_size.x;
        int out_h = (int) (((int64_t) dst_size.x * (int64_t) src_size.y + src_size.x / 2) / src_size.x);
        if (out_h < 1) {
            out_h = 1;
        }
        if (out_h > dst_size.y) {
            out_h = dst_size.y;
        }
        int out_y = (dst_size.y - out_h) / 2;
        return AA_RECT_FROM_COORDS(0, out_y, out_w, out_h);
    } else {
        // Source is taller than destination -> fit height, pillarbox left/right.
        int out_h = dst_size.y;
        int out_w = (int) (((int64_t) dst_size.y * (int64_t) src_size.x + src_size.y / 2) / src_size.y);
        if (out_w < 1) {
            out_w = 1;
        }
        if (out_w > dst_size.x) {
            out_w = dst_size.x;
        }
        int out_x = (dst_size.x - out_w) / 2;
        return AA_RECT_FROM_COORDS(out_x, 0, out_w, out_h);
    }
}

struct aa_rect gizlet_map_layer_rect_to_display(
    struct aa_rect layer_rect,
    struct vec2f view_size,
    struct aa_rect presentation_rect
) {
    if (view_size.x <= 0.0 || view_size.y <= 0.0 ||
        presentation_rect.size.x <= 0.0 || presentation_rect.size.y <= 0.0) {
        return layer_rect;
    }

    if (view_size.x == presentation_rect.size.x &&
        view_size.y == presentation_rect.size.y &&
        presentation_rect.offset.x == 0.0 &&
        presentation_rect.offset.y == 0.0) {
        return layer_rect;
    }

    double sx = presentation_rect.size.x / view_size.x;
    double sy = presentation_rect.size.y / view_size.y;

    double x0 = round(presentation_rect.offset.x + layer_rect.offset.x * sx);
    double y0 = round(presentation_rect.offset.y + layer_rect.offset.y * sy);
    double x1 = round(presentation_rect.offset.x + (layer_rect.offset.x + layer_rect.size.x) * sx);
    double y1 = round(presentation_rect.offset.y + (layer_rect.offset.y + layer_rect.size.y) * sy);

    double w = x1 - x0;
    double h = y1 - y0;
    if (w < 1.0 && layer_rect.size.x > 0.0) {
        w = 1.0;
    }
    if (h < 1.0 && layer_rect.size.y > 0.0) {
        h = 1.0;
    }

    return AA_RECT_FROM_COORDS(x0, y0, w, h);
}

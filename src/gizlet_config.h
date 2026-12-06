// SPDX-License-Identifier: MIT
#ifndef _FLUTTERPI_SRC_GIZLET_CONFIG_H
#define _FLUTTERPI_SRC_GIZLET_CONFIG_H

#include <stdbool.h>

#include "util/geometry.h"

/**
 * Parse a resolution string such as "640x480", "640X480", or "640,480".
 * Rejects empty, non-positive, oversized (> 16384), or malformed values.
 */
bool gizlet_parse_size_string(const char *str, struct vec2i *out);

/**
 * Load an optional logical_size=<W>x<H> setting from <bundle_path>/flutter-pi.conf.
 * Returns true if a valid logical_size entry was found, false otherwise.
 */
bool gizlet_load_logical_size_from_bundle(const char *bundle_path, struct vec2i *out);

/**
 * Resolve the effective logical render size in precedence order:
 *   1. Explicit CLI flag (--logical-size)
 *   2. Environment variable (GIZLET_LOGICAL_SIZE; "native", "off", or "0" disables)
 *   3. Optional <bundle_path>/flutter-pi.conf ("logical_size=WxH")
 *
 * Returns true if a logical size should be applied and stores it in *out.
 */
bool gizlet_resolve_logical_size(
    bool has_cli_size,
    struct vec2i cli_size,
    const char *env_value,
    const char *bundle_path,
    struct vec2i *out
);

/**
 * Compute an integer-aligned, aspect-ratio-preserving destination rectangle
 * fitting src_size inside dst_size (centered letterbox / pillarbox).
 */
struct aa_rect gizlet_compute_aspect_fit_rect(struct vec2i src_size, struct vec2i dst_size);

/**
 * Map a view-space layer rectangle into display-space presentation coordinates.
 */
struct aa_rect gizlet_map_layer_rect_to_display(
    struct aa_rect layer_rect,
    struct vec2f view_size,
    struct aa_rect presentation_rect
);

#endif  // _FLUTTERPI_SRC_GIZLET_CONFIG_H

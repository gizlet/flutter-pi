// SPDX-License-Identifier: MIT
/*
 * gizlet/input gamepad plugin
 */

#ifndef _FLUTTERPI_SRC_PLUGINS_GIZLET_INPUT_H
#define _FLUTTERPI_SRC_PLUGINS_GIZLET_INPUT_H

#include <stdbool.h>

/**
 * @brief Stops reading the gamepad while the app is in the background and starts again,
 * with freshly opened devices so no press made meanwhile arrives late, when it comes back.
 */
void gizlet_input_set_suspended(bool suspended);

#endif  // _FLUTTERPI_SRC_PLUGINS_GIZLET_INPUT_H

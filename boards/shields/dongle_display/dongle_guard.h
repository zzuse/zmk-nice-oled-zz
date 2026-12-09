/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <lvgl.h>

// Covers the screen with the reason for the last recovery, if there was one.
// Call after every widget is created so it ends up on top.
void zmk_dongle_guard_show(lv_obj_t *screen);

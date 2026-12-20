// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <libretro.h>

namespace lr::video {

bool configure(unsigned command, void *data);
bool open(unsigned width, unsigned height);
bool start();
bool waitForGuest();
void beforeOptionChange();
void stop();
void close();
bool failed();
bool present(retro_video_refresh_t cb, float& aspect);
const char *syncMode();

} // namespace lr::video

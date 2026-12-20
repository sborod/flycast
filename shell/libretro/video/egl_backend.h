// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <libretro.h>

namespace fcvideo
{
// Frontend, with the rendering queue stopped. Neither call leaves our context current.
bool open(unsigned maxWidth, unsigned maxHeight);
void close();
bool ready();
bool failed();
const char *syncMode();

// Pair on the same thread, including around context_reset and context_destroy.
// Only one thread may own GL at a time. Nested binds are allowed.
bool bind();
void unbind();
uintptr_t framebuffer();
retro_proc_address_t proc(const char *symbol);

// SH4: acquire the single target before publishing a screen job. After
// waitReserve(), check ready() before continuing; failure also wakes the caller.
bool tryReserve();
void waitReserve();

// Complete each reservation exactly once. Cancel an unpublished job on SH4;
// after issuing GL commands, cancel on the GL owner before unbinding.
void cancelReservation();
void submit(unsigned width, unsigned height, float aspect, bool bottomLeft);

// After stopping the rendering queue, wait for the fence and CPU access.
// drain(false) leaves the latest unread frame available to present().
void drain(bool discard);

// Frontend only. Updates all outputs before cb; on false leaves them untouched.
// The packed XRGB8888 pixels are protected for the duration of the callback.
bool present(retro_video_refresh_t cb, unsigned& width, unsigned& height, float& aspect);
}

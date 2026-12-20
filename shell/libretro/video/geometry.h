// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>

namespace lr::video {

struct FrameSize
{
	int width, height;
};

constexpr FrameSize outputLimits(int resolution, bool canWiden, bool scanoutOnly)
{
	// Range of the libretro internal_resolution choices. Reject bad input
	// before multiplying; the backend also checks the actual driver limit.
	if (resolution < 240 || resolution > 9600)
		return {};

	// The largest standard DC mode (KOS DM_768x576_PAL_IL) reads two
	// fields from VRAM at native size, even at half render resolution.
	constexpr FrameSize scanout{768, 2 * 288};
	if (scanoutOnly)
		return scanout;

	// Guest FSAA doubles the tile columns (KOS pvr_allocate_buffers).
	// getScaledFramebufferSize keeps that width even with hscale set.
	// Vertical scaling can expose all 16 rows of TA_GLOB_TILE_CLIP.
	constexpr int taWidth = 2 * scanout.width;
	constexpr int taHeight = 16 * 32;
	const int width = canWiden ? taWidth * 4 / 3 : taWidth;
	// Round to the nearest pixel pair horizontally and single row vertically.
	constexpr int base = 480;
	const int pairs = (width * resolution + base) / (2 * base);
	const int rows = (taHeight * resolution + base / 2) / base;
	return {std::max(scanout.width, 2 * pairs), std::max(scanout.height, rows)};
}

} // namespace lr::video

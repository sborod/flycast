// SPDX-License-Identifier: GPL-2.0-or-later
// Link with core/rend/transform_matrix.cpp using the libretro flags in pvr/run.py.
#include "rend/transform_matrix.h"
#include "video/geometry.h"
#define HAVE_NO_LANGEXTRA 1
#include "libretro_core_options.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace config {
Option<bool> EmulateFramebuffer(""), RenderToTextureBuffer(""), Widescreen(""), SuperWidescreen("");
Option<bool> Rotate90(""), IntegerScale("");
Option<int> RenderResolution("", 480), ScreenStretching("", 100);
Option<float> ExtraDepthScale("", 1);
}
settings_t settings{};
alignas(4) u8 pvr_regs[pvr_RegSize];
void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}
void fatal_error(const char *, ...) { std::abort(); }
[[noreturn]] void os_DebugBreak() { std::abort(); }

static void checkScanout(int width, int height, bool interlace, bool vga)
{
	for (auto depth : {fbde_0555, fbde_565, fbde_888, fbde_C888})
	{
		const int pitch = width * (depth == fbde_C888 ? 4 : depth == fbde_888 ? 3 : 2);
		FramebufferInfo info{};
		info.fb_r_ctrl.fb_depth = depth;
		info.fb_r_ctrl.vclk_div = vga;
		info.spg_control.interlace = interlace;
		info.spg_control.PAL = height == 576;
		info.fb_r_size.fb_x_size = pitch / 4 - 1;
		info.fb_r_size.fb_y_size = (interlace ? height / 2 : height) - 1;
		info.fb_r_size.fb_modulus = interlace ? pitch / 4 + 1 : 1;
		info.fb_r_sof2 = pitch;
		int w, h;
		getDCFramebufferReadSize(info, w, h);
		assert(w == width && h == (interlace || vga ? height : std::min(height, 240)));
		const auto limits = lr::video::outputLimits(240, false, true);
		assert(w <= limits.width && h <= limits.height);
		if (interlace)
		{
			info.fb_r_sof2 = 0;
			getDCFramebufferReadSize(info, w, h);
			assert(w == width && h == height / 2);
		}
	}
}

static void checkRender(int resolution)
{
	config::RenderResolution = resolution;
	FB_R_CTRL.vclk_div = 1;
	rend_context ctx{};
	for (bool wide : {false, true})
	{
		config::Widescreen = wide;
		const auto limits = lr::video::outputLimits(resolution, wide, false);
		for (int pixels : {320, 640, 768})
			for (bool fsaa : {false, true})
			{
				FB_R_CTRL.fb_line_double = pixels == 320;
				ctx.scaler_ctl.hscale = fsaa;
				ctx.scaler_ctl.vscalefactor = 1024;
				ctx.globClip = {pixels * (fsaa ? 2 : 1), pixels == 320 ? 256 : 480};
				int w, h;
				getScaledFramebufferSize(ctx, w, h);
				assert(w <= limits.width && h <= limits.height);
				assert(h == (pixels == 320 ? resolution / 2 : resolution));
				if (wide && !fsaa && pixels == 640 && resolution <= 480)
					assert(w == (resolution == 480 ? 854 : 426));
			}
		// The largest double-width screen and last tile row must fit exactly
		// unless a native scanout needs more space along that axis.
		ctx.globClip = {1536, 512};
		ctx.scaler_ctl.hscale = 1;
		ctx.scaler_ctl.vscalefactor = 2048;
		int w, h;
		getScaledFramebufferSize(ctx, w, h);
		assert(limits.width == std::max(768, w) && limits.height == std::max(576, h));
	}
}

int main()
{
	static_assert(lr::video::outputLimits(9600, true, true).width == 768);
	static_assert(lr::video::outputLimits(9600, true, true).height == 576);
	static_assert(lr::video::outputLimits(-1, true, false).width == 0);
	checkScanout(768, 576, true, false);
	checkScanout(768, 480, true, false);
	checkScanout(640, 480, false, true);
	checkScanout(320, 288, false, false);
	unsigned tested = 0;
	for (const auto& option : option_defs_us)
		if (option.key && !std::strcmp(option.key, CORE_OPTION_NAME "_internal_resolution"))
			for (const auto& choice : option.values)
			{
				if (!choice.value)
					break;
				const char *sep = std::strchr(choice.value, 'x');
				assert(sep);
				checkRender(std::atoi(sep + 1));
				++tested;
			}
	assert(tested > 0);
	std::printf("PASS: direct scanout and %u render resolutions\n", tested);
}

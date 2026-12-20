// SPDX-License-Identifier: GPL-2.0-or-later
#include "presentation.h"
#include "egl_backend.h"
#include "hw/pvr/Renderer_if.h"
#include <atomic>
#include <exception>
#include <future>
#include <thread>
#include <glsm/glsm.h>

namespace {
retro_hw_render_callback hardware{};
bool opened = false;
std::atomic<bool> workerFailed{false};
std::thread worker;

struct Geometry
{
	unsigned width = 0, height = 0;
	float aspect = 0;
};
thread_local Geometry draw;

void renderLoop(std::promise<bool> started)
{
	if (!fcvideo::bind())
	{
		workerFailed = true;
		rend_worker_fail();
		started.set_value(false);
		return;
	}
	started.set_value(true);
	try
	{
		glsm_ctl(GLSM_CTL_STATE_BIND, nullptr);
		while (rend_worker_step()) {}
		glsm_ctl(GLSM_CTL_STATE_UNBIND, nullptr);
	}
	catch (...)
	{
		workerFailed = true;
		fcvideo::cancelReservation();
		rend_worker_fail();
	}
	fcvideo::unbind();
}
} // namespace

// Called only by the PVR producer. A reservation covers command submission,
// the fence, and the final DMA read, even for direct framebuffer draws.
bool retro_reserve_screen(bool required)
{
	if (lr::video::failed())
		return false;
	if (!required)
		return fcvideo::tryReserve();
	fcvideo::waitReserve();
	return fcvideo::ready() && !lr::video::failed();
}

void retro_resize_renderer(int w, int h, float aspect)
{
	draw = {unsigned(w), unsigned(h), aspect};
}

void retro_submit_screen()
{
	fcvideo::submit(draw.width, draw.height, draw.aspect, hardware.bottom_left_origin);
}

void retro_cancel_screen()
{
	fcvideo::cancelReservation();
}

namespace lr::video {

// Only GLSM negotiates with this private GLES provider. The frontend keeps
// its normal libretro environment callback and receives XRGB8888 frames.
bool configure(unsigned command, void *data)
{
	if (command != RETRO_ENVIRONMENT_SET_HW_RENDER || !data)
		return false;
	auto& hw = *static_cast<retro_hw_render_callback *>(data);
	if (!hw.context_reset || (hw.context_type != RETRO_HW_CONTEXT_OPENGLES2
			&& hw.context_type != RETRO_HW_CONTEXT_OPENGLES3))
		return false;
	hw.get_current_framebuffer = fcvideo::framebuffer;
	hw.get_proc_address = fcvideo::proc;
	hardware = hw;
	return true;
}

bool open(unsigned width, unsigned height)
{
	workerFailed = false;
	if (!hardware.context_reset || !fcvideo::open(width, height) || !fcvideo::bind())
	{
		fcvideo::close();
		return false;
	}
	hardware.context_reset();
	opened = true;
	fcvideo::unbind();
	if (!renderer)
	{
		close();
		return false;
	}
	return true;
}

bool start()
{
	if (worker.joinable())
		return !failed();
	if (!opened || failed())
		return false;
	rend_worker_reset();
	std::promise<bool> started;
	auto answer = started.get_future();
	worker = std::thread(renderLoop, std::move(started));
	return answer.get();
}

bool waitForGuest()
{
	// A save depends on guest memory, not on completion of a screen-only
	// fence. The DMA reader owns its storage independently until presentation.
	if (worker.joinable() && !workerFailed)
		rend_worker_wait();
	return !failed();
}

void beforeOptionChange()
{
	if (worker.joinable() && !workerFailed)
		rend_worker_barrier();
}

void stop()
{
	if (worker.joinable())
	{
		if (!workerFailed)
		{
			// Discard the pending base on GL without decoding it on reset/load.
			rend_invalidate_screen();
			rend_worker_barrier();
		}
		rend_worker_stop();
		worker.join();
	}
	if (opened)
		fcvideo::drain(true);
}

void close()
{
	stop();
	if (opened && fcvideo::bind())
	{
		if (hardware.context_destroy)
			hardware.context_destroy();
		fcvideo::unbind();
	}
	if (opened)
		fcvideo::close();
	opened = false;
	hardware = {};
}

bool failed() { return workerFailed || fcvideo::failed(); }

bool present(retro_video_refresh_t cb, float& aspect)
{
	unsigned w, h;
	return fcvideo::present(cb, w, h, aspect);
}

const char *syncMode() { return fcvideo::syncMode(); }

} // namespace lr::video

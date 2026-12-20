#include "Renderer_if.h"
#include "spg.h"
#include "rend/texconv.h"
#include "rend/transform_matrix.h"
#include "cfg/option.h"
#include "emulator.h"
#include "serialize.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_sched.h"
#include "profiler/fc_profiler.h"
#include "network/ggpo.h"

#include <mutex>
#include <deque>

#ifdef LIBRETRO_FRAME_CLOCK
#include "frame_worker.h"
#include "pvr_mem.h"
#include "ta.h"
#include <bitset>
#include <chrono>
#include <memory>
#include <utility>

extern bool retro_reserve_screen(bool required);
extern void retro_submit_screen();
extern void retro_cancel_screen();
extern u32 fskip;
#endif

#ifdef LIBRETRO
void retro_rend_present();
void retro_resize_renderer(int w, int h, float aspectRatio);
#endif

u32 FrameCount=1;

Renderer* renderer;

u32 fb_w_cur = 1;
#ifndef LIBRETRO_FRAME_CLOCK
static cResetEvent renderEnd;
static cResetEvent vramRollback;
static bool pend_rend;
#endif

// direct framebuffer write detection
static bool render_called = false;
u32 fb_watch_addr_start;
u32 fb_watch_addr_end;
bool fb_dirty;

static bool rendererEnabled = true;
static u32 fbAddrHistory[2] { 1, 1 };

#ifdef LIBRETRO_FRAME_CLOCK
namespace {
FrameWorker worker;
FrameWorkStats stats;
using WorkClock = std::chrono::steady_clock;
u64 elapsedUs(WorkClock::time_point start)
{
	return std::chrono::duration_cast<std::chrono::microseconds>(WorkClock::now() - start).count();
}

// GLES keeps one scene color buffer across draws. A deferred screen has
// not overwritten it: A -> deferred B -> patch A must still find A.
struct ScreenBase
{
	u32 address = ~0u;
	u32 width = 0, height = 0, stride = 0, format = 0;

	bool matches(const rend_context& ctx) const
	{
		return address == ctx.fb_W_SOF1 && width == ctx.framebufferWidth
				&& height == ctx.framebufferHeight && stride == ctx.fb_W_LINESTRIDE
				&& format == ctx.fb_W_CTRL.fb_packmode;
	}
};

struct ScreenHistory
{
	ScreenBase drawn, pending;
	bool deferred = false;

	void resolve(bool draw)
	{
		if (!deferred)
			return;
		const ScreenBase base = std::exchange(pending, {});
		deferred = false;
		draw = draw && base.address != ~0u;
		renderer->ResolveScreen(draw);
		if (draw)
			drawn = base;
	}
} screens;

// The producer can hold one raw replacement while the GL worker is busy.
// With GPU-only RTT the texture destination is the sole changing entry.
using SceneOwner = std::unique_ptr<TA_context, decltype(&tactx_Recycle)>;
SceneOwner residentScene{nullptr, tactx_Recycle};
struct CaptureWindow {
	bool open = false;
	BaseTextureCacheData *destination = nullptr;
} captureWindow;

void retainResidentOnGL()
{
	if (!residentScene)
		return;
	const auto& rc = residentScene->rend;
	// A complete replacement captured during RTT supersedes the old base.
	// Its bindings had to survive the pass. Release them on GL before
	// pinning the new versions, including any overlapping destination.
	screens.resolve(false);
	if (!renderer->DeferCommands(residentScene.get()))
		throw RendererException("Renderer rejected captured screen");
	residentScene.release();
	screens.pending = {rc.fb_W_SOF1, rc.framebufferWidth, rc.framebufferHeight,
			rc.fb_W_LINESTRIDE, rc.fb_W_CTRL.fb_packmode};
	screens.deferred = true;
}

// Only the frontend reserves. Transfer cancellation to GL as soon as the
// command is claimed: a failed draw may itself need a fence. If the worker
// stops before claiming, the frontend cancels the untouched reservation.
struct ScreenReservation
{
	bool reserved = false;

	~ScreenReservation()
	{
		if (reserved)
			retro_cancel_screen();
	}

	void submit()
	{
		reserved = false;
		retro_submit_screen();
	}
};

void presentAfterTexture(SceneOwner owner, ScreenReservation& pending)
{
	// The draw cannot outlive its context, and cancellation returns the
	// screen even if the texture pass throws before the draw is claimed.
	struct Draw {
		SceneOwner scene{nullptr, tactx_Recycle};
		ScreenReservation screen;
		float aspect;
	};
	auto draw = std::make_shared<Draw>();
	draw->aspect = getOutputFramebufferAspectRatio();
	draw->scene = std::move(owner);
	draw->screen.reserved = std::exchange(pending.reserved, false);
	++FrameCount;
	worker.finishWithScreen([draw = std::move(draw)] {
		auto& rc = draw->scene->rend;
		screens.resolve(false); // captured complete replacement
		retro_resize_renderer(rc.framebufferWidth, rc.framebufferHeight, draw->aspect);
		renderer->FinishScene(draw->scene.get());
		if (!renderer->Render())
			throw RendererException("Framebuffer render failed after RTT");
		screens.drawn = {rc.fb_W_SOF1, rc.framebufferWidth, rc.framebufferHeight,
				rc.fb_W_LINESTRIDE, rc.fb_W_CTRL.fb_packmode};
		draw->screen.submit();
	});
}

bool fullScreen(const rend_context& ctx)
{
	// Require a complete, unscaled field and an opaque background covering
	// the viewport. FillBGP sets depth=always, and ta_parse disables blending
	// on the first opaque pass. Do not infer coverage from a clear request.
	if (ctx.scaler_ctl.interlace || ctx.scaler_ctl.fieldselect || ctx.scaler_ctl.hscale
			|| (ctx.scaler_ctl.vscalefactor != 1024 && ctx.scaler_ctl.vscalefactor != 1025)
			|| ctx.fbClip.origin != glm::ivec2(0) || ctx.tileClip.origin != glm::ivec2(0)
			|| ctx.tileClip.size != ctx.globClip || ctx.fbClip.size.x < ctx.globClip.x
			|| ctx.fbClip.size.y < ctx.globClip.y || config::Widescreen)
		return false;
	const Vertex *v = ctx.verts.data();
	for (int i = 0; i < 4; ++i)
		if (!std::isfinite(v[i].x) || !std::isfinite(v[i].y) || !std::isfinite(v[i].z) || v[i].z <= 0)
			return false;
	if (!(v[0].x <= 0 && v[2].x <= 0 && v[1].x >= ctx.globClip.x && v[3].x >= ctx.globClip.x
			&& v[0].y <= 0 && v[1].y <= 0 && v[2].y >= ctx.globClip.y && v[3].y >= ctx.globClip.y))
		return false;

	// setTileClipping only returns the bounding rectangle. A sparse region
	// list, or repeated passes over the same tile, need not fill that box.
	u32 addr, step;
	getRegionTileAddrAndSize(addr, step);
	std::bitset<64 * 16> covered;
	const unsigned columns = ctx.globClip.x / 32, rows = ctx.globClip.y / 32;
	for (int i = 0; i <= 3000; ++i, addr += step)
	{
		RegionArrayTile tile;
		tile.full = pvr_read32p<u32>(addr);
		if (tile.X >= columns || tile.Y >= rows)
			return false;
		covered.set(tile.Y * columns + tile.X);
		if (tile.LastRegion)
			return covered.count() == columns * rows;
	}
	return false;
}

void renderTA(TA_context *ctx)
{
	// Keep the full nextContext chain alive through Process and Render.
	SceneOwner owner(ctx, tactx_Recycle);
	rend_context& rc = ctx->rend;
	const bool screen = !rc.isRTT && !config::EmulateFramebuffer;
	if (!worker.running() || (screen && !rend_is_enabled()))
		return;

	setTileClipping(rc);
	ScreenReservation pending;
	bool complete = false;
	if (screen)
	{
		complete = renderer->CanDeferScreen() && fullScreen(rc);
		++stats.screens;
		stats.full += complete;
		const auto start = WorkClock::now();
		pending.reserved = retro_reserve_screen(!complete);
		stats.reserveUs += elapsedUs(start);
		stats.omitted += !pending.reserved;
		if (!pending.reserved && !complete)
			return; // required reservation interrupted by frontend failure
	}
	else
		stats.textures += rc.isRTT;
	palette_update();

	// Borrow memory from STARTRENDER until the last guest read. A screen
	// with immutable draw state can then finish on GL while SH4 continues.
	const auto sent = WorkClock::now();
	const bool omitted = screen && !pending.reserved;
	const auto window = std::exchange(captureWindow, {});
	if (complete)
		residentScene.reset();
	// With the screen still busy we often arrive while the GL worker is
	// finishing the previous draw. Scan the incoming list on SH4 in parallel.
	const bool afterTexture = complete && pending.reserved && window.destination;
	if ((omitted || afterTexture) && ta_collect_inputs(ctx) && window.open
			&& renderer->CaptureResident(ctx, window.destination))
	{
		int w, h;
		getScaledFramebufferSize(rc, w, h);
		rc.framebufferWidth = w;
		rc.framebufferHeight = h;
		rc.clearFramebuffer = true;
		if (afterTexture)
		{
			presentAfterTexture(std::move(owner), pending);
			++stats.afterTexture;
		}
		else
		{
			residentScene = std::move(owner);
			captureWindow = window;
			++stats.resident;
			++fskip;
		}
		const auto duration = elapsedUs(sent);
		stats.collectUs += duration;
		if (omitted)
			stats.omittedUs += duration;
		stats.commandUs += duration;
		return;
	}
	const auto dispatch = WorkClock::now();
	stats.collectUs += elapsedUs(sent);
	worker.run([ctx, screen, complete, &pending, &owner, dispatch] {
		stats.dispatchUs += elapsedUs(dispatch);
		decltype(owner) lifetime(nullptr, tactx_Recycle);
		auto& rc = ctx->rend;
		ScreenReservation target{ std::exchange(pending.reserved, false) };
		// Pin the old bindings before any RTT, cleanup or texture upload.
		retainResidentOnGL();
		int w, h;
		getScaledFramebufferSize(rc, w, h);
		rc.framebufferWidth = w;
		rc.framebufferHeight = h;
		if (screen)
		{
			screens.resolve(!complete && screens.pending.matches(rc));
			rc.clearFramebuffer = complete || !screens.drawn.matches(rc);
			if (target.reserved)
				retro_resize_renderer(w, h, getOutputFramebufferAspectRatio());
		}
		if (screen && !target.reserved)
			++fskip;
		else
			++FrameCount;
		const ScreenBase nextBase { rc.fb_W_SOF1, rc.framebufferWidth,
				rc.framebufferHeight, rc.fb_W_LINESTRIDE, rc.fb_W_CTRL.fb_packmode };
		const auto start = WorkClock::now();
		renderer->Process(ctx);
		stats.prepareUs += elapsedUs(start);
		// A GPU-only RTT publishes its texture on this same GL worker before
		// the next command can run. VRAM writeback must stay synchronous.
		const bool gpuOnly = rc.isRTT && !config::RenderToTextureBuffer && !config::EmulateFramebuffer;
		if ((screen || gpuOnly) && rc.draw.independent)
		{
			lifetime = std::move(owner);
			if (screen)
				++stats.async;
			else
				++stats.asyncTextures;
			if (screen && target.reserved)
				captureWindow = {true, nullptr};
			else if (gpuOnly && rc.draw.gpuTarget)
				captureWindow = {true, rc.draw.gpuTarget};
			worker.releaseInputs();
			if (screen && !target.reserved && rc.inputs.captured && renderer->DeferCommands(ctx))
			{
				lifetime.release(); // ownership transferred to the renderer
				screens.pending = nextBase;
				screens.deferred = true;
				return;
			}
			renderer->FinishScene(ctx);
		}
		if (screen && !target.reserved)
		{
			// A later complete screen supersedes this one without a draw.
			// A partial update may still consume it, even across intervening RTT.
			renderer->DeferScreen();
			screens.pending = nextBase;
			screens.deferred = true;
			return;
		}
		const bool rendered = renderer->Render();
		if (!rc.isRTT && !rendered)
			throw RendererException("Framebuffer render failed");
		if (screen)
		{
			screens.drawn = nextBase;
			target.submit();
		}
	});
	const auto duration = elapsedUs(sent);
	stats.commandUs += duration;
	if (omitted)
		stats.omittedUs += duration;
}

void renderScanout(const FramebufferInfo& info)
{
	ScreenReservation pending;
	// A direct VRAM write may have no further dirty event. Preserve it and
	// field changes; progressive full-FB emulation scans again every VBlank.
	if (!worker.running())
		return;
	pending.reserved = retro_reserve_screen(!config::EmulateFramebuffer || info.spg_control.interlace);
	if (!pending.reserved)
		return;
	worker.run([&] {
		ScreenReservation target{ std::exchange(pending.reserved, false) };
		captureWindow = {};
		residentScene.reset();
		screens.resolve(false);
		screens = {};
		int w, h;
		getDCFramebufferReadSize(info, w, h);
		retro_resize_renderer(w, h, getDCFramebufferAspectRatio());
		renderer->RenderFramebuffer(info);
		target.submit();
	});
}
} // namespace

bool rend_worker_step()
{
	return worker.step();
}

FrameWorkStats rend_take_work_stats()
{
	// All writes by the worker happen before releasing guest inputs.
	return std::exchange(stats, {});
}

void rend_worker_wait()
{
	// A snapshot must not turn a pending screen into the current color
	// buffer. A later patch may still target the previously drawn base.
	worker.barrier();
}

void rend_worker_barrier()
{
	rend_worker_wait();
	captureWindow = {};
	if (residentScene || screens.deferred)
		// Before changing renderer options, finish the private color buffer
		// using the old settings. This never writes the DMA-BUF.
		worker.run([] {
			retainResidentOnGL();
			screens.resolve(true);
		});
}

void rend_worker_stop()
{
	worker.stop();
}

void rend_worker_fail()
{
	worker.stop();
}

void rend_worker_reset()
{
	// Any retained GL resources from an interrupted session must still be
	// released on GL (without drawing) before the next screen or barrier.
	rend_invalidate_screen();
	worker.reset();
}

void rend_invalidate_screen()
{
	worker.barrier();
	captureWindow = {};
	residentScene.reset();
	screens.drawn = {};
	screens.pending = {};
}

bool rend_single_frame(const bool&)
{
	// GL is driven exclusively by rend_worker_step().
	return false;
}
#else
static bool presented;
static bool vblankSeen;

class PvrMessageQueue
{
	using lock_guard = std::lock_guard<std::mutex>;

public:
	enum MessageType { NoMessage = -1, Render, RenderFramebuffer, Present, Stop, VBlank };
	struct Message
	{
		Message() = default;
		Message(MessageType type, FramebufferInfo config)
			: type(type), config(config) {}

		MessageType type = NoMessage;
		FramebufferInfo config;
	};

	void enqueue(MessageType type, FramebufferInfo config = FramebufferInfo())
	{
		Message msg { type, config };
		if (config::ThreadedRendering)
		{
			// FIXME need some synchronization to avoid blinking in densha de go
			// or use !threaded rendering for emufb?
			// or read framebuffer vram on emu thread
			bool dupe;
			do {
				dupe = false;
				{
					const lock_guard lock(mutex);
					for (const auto& m : queue)
						if (m.type == type) {
							dupe = true;
							break;
						}
					if (!dupe || type == Present) {
						// Bound the queue to keep the emu-thread producer and
						// the renderer-thread consumer from drifting apart.
						// Render/RenderFramebuffer/Stop are already deduplicated
						// above, but Present is intentionally allowed to repeat
						// and can stack up indefinitely if the consumer stalls
						// (notably under libretro frontends, which drive the
						// swap from their own video callback). Unbounded growth
						// here is the producer side of progressive audio/video
						// drift in long sessions: the SH4 keeps running ahead
						// while pending Presents pile up. Drop the oldest
						// pending Present to keep latency bounded.
						constexpr size_t MAX_QUEUE_DEPTH = 4;
						if (queue.size() >= MAX_QUEUE_DEPTH)
						{
							for (auto it = queue.begin(); it != queue.end(); ++it)
							{
								if (it->type == Present)
								{
									queue.erase(it);
									break;
								}
							}
						}
						queue.push_back(msg);
						dupe = false;
					}
				}
				if (dupe)
				{
					if (type == Stop)
						return;
					dequeueEvent.Wait();
				}
			} while (dupe);
			enqueueEvent.Set();
		}
		else
		{
			setDefaultRoundingMode();
			// drain the queue after switching to !threaded rendering
			while (!queue.empty())
				waitAndExecute();
			execute(msg);
			Sh4cntx.restoreHostRoundingMode();
		}
	}

	bool waitAndExecute(int timeoutMs = -1)
	{
		return execute(dequeue(timeoutMs));
	}

	void reset() {
		const lock_guard lock(mutex);
		queue.clear();
	}

	void cancelEnqueue()
	{
		const lock_guard lock(mutex);
		for (auto it = queue.begin(); it != queue.end(); )
		{
			if (it->type != Render)
				it = queue.erase(it);
			else
				++it;
		}
		dequeueEvent.Set();
	}
private:
	Message dequeue(int timeoutMs = -1)
	{
		FC_PROFILE_SCOPE;

		Message msg;
		while (true)
		{
			{
				const lock_guard lock(mutex);
				if (!queue.empty())
				{
					msg = queue.front();
					queue.pop_front();
				}
			}
			if (msg.type != NoMessage) {
				dequeueEvent.Set();
				break;
			}
			if (timeoutMs == -1)
				enqueueEvent.Wait();
			else if (!enqueueEvent.Wait(timeoutMs))
				break;
		}
		return msg;
	}

	bool execute(Message msg)
	{
		switch (msg.type)
		{
		case Render:
			render();
			return true;
		case RenderFramebuffer:
			renderFramebuffer(msg.config);
			return true;
		case Present:
			present();
			return true;
		case VBlank:
			vblankSeen = true;
			return true;
		case Stop:
		case NoMessage:
		default:
			return false;
		}
	}

	void render()
	{
		FC_PROFILE_SCOPE;

		TA_context *taContext = DequeueRender();
		if (taContext == nullptr)
			return;

		// tile clipping is used to calculate framebuffer size in RTT below
		setTileClipping(taContext->rend);
		int width, height;
		getScaledFramebufferSize(taContext->rend, width, height);
		taContext->rend.framebufferWidth = width;
		taContext->rend.framebufferHeight = height;
		bool renderToScreen = !taContext->rend.isRTT && !config::EmulateFramebuffer;
#ifdef LIBRETRO
		if (renderToScreen)
			retro_resize_renderer(taContext->rend.framebufferWidth, taContext->rend.framebufferHeight,
					getOutputFramebufferAspectRatio());
#endif
		{
			FC_PROFILE_SCOPE_NAMED("Renderer::Process");
			try {
				renderer->Process(taContext);
			} catch (...) {
				renderEnd.Set();
				rend_allow_rollback();
				FinishRender(taContext);
				throw;
			}
		}

		if (renderToScreen)
			// If rendering to texture or in full framebuffer emulation, continue locking until the frame is rendered
			renderEnd.Set();
		rend_allow_rollback();
		{
			FC_PROFILE_SCOPE_NAMED("Renderer::Render");
			try {
				renderer->Render();
			} catch (...) {
				if (!renderToScreen)
					renderEnd.Set();
				FinishRender(taContext);
				throw;
			}
		}

		if (!renderToScreen)
			renderEnd.Set();
		else if (config::DelayFrameSwapping && fb_w_cur == FB_R_SOF1)
			present();

		//clear up & free data ..
		FinishRender(taContext);
	}

	void renderFramebuffer(const FramebufferInfo& config)
	{
		FC_PROFILE_SCOPE;

#ifdef LIBRETRO
		int w, h;
		getDCFramebufferReadSize(config, w, h);
		retro_resize_renderer(w, h, getDCFramebufferAspectRatio());
#endif
		renderer->RenderFramebuffer(config);
	}

	void present()
	{
		FC_PROFILE_SCOPE;

		if (renderer->Present())
		{
			presented = true;
			if (!config::ThreadedRendering && !config::VblankPacing && !ggpo::active())
				emu.getSh4Executor()->Stop();
#ifdef LIBRETRO
			retro_rend_present();
#endif
		}
	}

	std::mutex mutex;
	cResetEvent enqueueEvent;
	cResetEvent dequeueEvent;
	std::deque<Message> queue;
};

static PvrMessageQueue pvrQueue;

bool rend_single_frame(const bool& enabled)
{
	FC_PROFILE_SCOPE;

	const int timeout = SPG_CONTROL.isPAL() ? 23 : 20;
	presented = false;
	if (config::VblankPacing)
	{
		// One vblank per call, drawn or not
		vblankSeen = false;
		while (enabled && !vblankSeen)
			if (!pvrQueue.waitAndExecute(timeout))
				break;
		return presented;
	}
	while (enabled && !presented)
		if (!pvrQueue.waitAndExecute(timeout))
			return false;
	return true;
}

class SwapIntervalDetector
{
public:
	SwapIntervalDetector() {
		EventManager::listen(Event::LoadState, eventHandler, this);
		reset();
	}
	~SwapIntervalDetector() {
		EventManager::unlisten(Event::LoadState, eventHandler, this);
	}

	void render()
	{
		u64 now = sh4_sched_now64();
		if (lastRender != 0)
			renderInterval = now - lastRender;
		lastRender = now;
		renders++;
	}

	void vblank()
	{
		avgRenderInterval = 0.1f * renderInterval + 0.9f * avgRenderInterval;

		// Force transition to 60 FPS if the game swap interval is 1 for 3 consecutive frames.
		// Displaying a 60 FPS game at 30 FPS makes the game run in slo-mo and breaks audio.
		if (renders != 0)
		{
			renders = 0;
			rendersFullSpeed++;
			if (rendersFullSpeed >= 3)
			{
				// force 60/50 FPS now
				lastInterval = 1;
				currentInterval = 1;
				return;
			}
		}
		else {
			rendersFullSpeed = 0;
		}

		const float vblankPerRender = avgRenderInterval / (SPG_CONTROL.isPAL() ? 20_sh4ms : 16667_sh4us);
		int interval = std::round(vblankPerRender);
		float frac = std::abs(vblankPerRender - interval);

		if ((interval == 2 && frac <= .05f)
				|| (interval == 1 && frac <= .2f))
		{
			if (lastInterval == (int)interval)
			{
				if (++stable >= 10)
					currentInterval = std::min(lastInterval, 2);
				unstable = 0;
			}
			else
			{
				stable = 0;
				lastInterval = interval;
				unstable++;
			}
		}
		else {
			stable = 0;
			unstable++;
		}
		if (unstable >= 30 && vblankPerRender < 2.f)
			// Force swap interval to 1 if the frame rate is off over 30 frames
			// Helps with games that render slightly above 30 FPS (ECCO 33 FPS, Armada ~40 FPS)
			currentInterval = 1;
	}

	int swapInterval() const {
		return currentInterval;
	}

	void reset()
	{
		lastInterval = 1;
		stable = 0;
		unstable = 0;
		currentInterval = 1;

		lastRender = 0;
		renderInterval = 0;
		avgRenderInterval = 0.f;
		renders = 0;
		rendersFullSpeed = 0;
	}

private:
	static void eventHandler(Event event, void *arg) {
		SwapIntervalDetector *self = (SwapIntervalDetector *)arg;
		self->lastRender = 0;
		self->lastInterval = 1;
	}

	int lastInterval;
	int stable;
	int unstable;
	int currentInterval;

	u64 lastRender;
	u64 renderInterval;
	float avgRenderInterval;
	int renders;
	int rendersFullSpeed;
};
static SwapIntervalDetector swapIntervalDetector;
#endif


Renderer* rend_GLES2();
Renderer* rend_GL4();
Renderer* rend_norend();
Renderer* rend_Vulkan();
Renderer* rend_OITVulkan();
Renderer* rend_DirectX9();
Renderer* rend_DirectX11();
Renderer* rend_OITDirectX11();

static void rend_create_renderer()
{
#ifdef NO_REND
	renderer	 = rend_norend();
#else
	switch (config::RendererType)
	{
	default:
#ifdef USE_OPENGL
	case RenderType::OpenGL:
		renderer = rend_GLES2();
		break;
#if !defined(GLES2) && !defined(__APPLE__)
	case RenderType::OpenGL_OIT:
		renderer = rend_GL4();
		break;
#endif
#endif
#ifdef USE_VULKAN
	case RenderType::Vulkan:
		renderer = rend_Vulkan();
		break;
	case RenderType::Vulkan_OIT:
		renderer = rend_OITVulkan();
		break;
#endif
#ifdef USE_DX9
	case RenderType::DirectX9:
		renderer = rend_DirectX9();
		break;
#endif
#ifdef USE_DX11
	case RenderType::DirectX11:
		renderer = rend_DirectX11();
		break;
	case RenderType::DirectX11_OIT:
		renderer = rend_OITDirectX11();
		break;
#endif
	}
#endif
}

bool rend_init_renderer()
{
	rendererEnabled = true;
	if (renderer == nullptr)
		rend_create_renderer();
	bool success = renderer != nullptr && renderer->Init();
	if (!success) {
		delete renderer;
		renderer = rend_norend();
		renderer->Init();
	}
	return success;
}

void rend_term_renderer()
{
	// Drain and stop the queue first so that any in-flight Render/Present
	// messages cannot be dispatched against a renderer that is about to be
	// destroyed. This is called from many libretro entry points (context
	// reset/destroy, deinit, content load, renderer switch) where the emu
	// thread may still be holding queued work; without cancelling first
	// we can race the consumer thread into a null renderer dereference and
	// also leave the producer side wedged, which manifests as audio/video
	// drift after a renderer switch.
	rend_cancel_emu_wait();

	if (renderer != nullptr)
	{
		renderer->Term();
#ifdef LIBRETRO_FRAME_CLOCK
		residentScene.reset();
		captureWindow = {};
		screens = {};
#endif
		delete renderer;
		renderer = nullptr;
	}
}

void rend_reset()
{
#ifdef LIBRETRO_FRAME_CLOCK
	rend_invalidate_screen();
	fb_dirty = false;
#else
	FinishRender(DequeueRender());
#endif
	render_called = false;
#ifndef LIBRETRO_FRAME_CLOCK
	pend_rend = false;
#endif
	FrameCount = 1;
	fb_w_cur = 1;
#ifndef LIBRETRO_FRAME_CLOCK
	pvrQueue.reset();
#endif
	rendererEnabled = true;
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
#ifndef LIBRETRO_FRAME_CLOCK
	swapIntervalDetector.reset();
#endif
}

void rend_start_render()
{
#ifndef LIBRETRO_FRAME_CLOCK
	render_called = true;
	pend_rend = false;
#endif

	TA_context *ctx = nullptr;
	u32 addresses[MAX_PASSES];
	int count = getTAContextAddresses(addresses);
	if (count > 0)
	{
		ctx = tactx_Pop(addresses[0]);
		if (ctx != nullptr)
		{
			TA_context *linkedCtx = ctx;
			for (int i = 1; i < count; i++)
			{
				linkedCtx->nextContext = tactx_Pop(addresses[i]);
				if (linkedCtx->nextContext != nullptr)
					linkedCtx = linkedCtx->nextContext;
				else
					INFO_LOG(PVR, "rend_start_render: Context%d @ %x not found", i, addresses[i]);
			}
		}
		else
			INFO_LOG(PVR, "rend_start_render: Context0 @ %x not found", addresses[0]);
	}
	else
		INFO_LOG(PVR, "rend_start_render: No context not found");

	scheduleRenderDone(ctx);

	if (ctx == nullptr)
		return;

	FillBGP(ctx);

	ctx->rend.isRTT = (FB_W_SOF1 & 0x1000000) != 0;
	ctx->rend.fb_W_SOF1 = FB_W_SOF1;
	ctx->rend.fb_W_CTRL.full = FB_W_CTRL.full;

	ctx->rend.globClip.x = (TA_GLOB_TILE_CLIP.tile_x_num + 1) * 32;
	ctx->rend.globClip.y = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * 32;
	ctx->rend.scaler_ctl = SCALER_CTL;
	ctx->rend.fbClip.origin.x = FB_X_CLIP.min;
	ctx->rend.fbClip.origin.y = FB_Y_CLIP.min;
	ctx->rend.fbClip.size.x = FB_X_CLIP.max - FB_X_CLIP.min + 1;
	ctx->rend.fbClip.size.y = FB_Y_CLIP.max - FB_Y_CLIP.min + 1;
	ctx->rend.fb_W_LINESTRIDE = FB_W_LINESTRIDE.stride;

	ctx->rend.fog_clamp_min = FOG_CLAMP_MIN;
	ctx->rend.fog_clamp_max = FOG_CLAMP_MAX;

#ifdef LIBRETRO_FRAME_CLOCK
	// No swap-interval detector: VBlank is driven by the frontend. The
	// legacy address history is used only for the separate VRAM write FBO.
	ctx->rend.swapInterval = 0;
	if (!ctx->rend.isRTT)
	{
		render_called = true;
		ggpo::endOfFrame();
	}
	if (!ctx->rend.isRTT && config::EmulateFramebuffer)
#else
	if (!ctx->rend.isRTT)
#endif
	{
		if (FB_W_SOF1 != fbAddrHistory[0] && FB_W_SOF1 != fbAddrHistory[1])
		{
			ctx->rend.clearFramebuffer = true;
			fbAddrHistory[0] = fbAddrHistory[1];
			fbAddrHistory[1] = FB_W_SOF1;
		}
		else {
			ctx->rend.clearFramebuffer = false;
		}
#ifdef LIBRETRO_FRAME_CLOCK
	}
	renderTA(ctx);
#else
		ggpo::endOfFrame();
		swapIntervalDetector.render();
		if (!config::EmulateFramebuffer)
			ctx->rend.swapInterval = swapIntervalDetector.swapInterval();
		else
			ctx->rend.swapInterval = 1;
	}

	if (QueueRender(ctx))
	{
		palette_update();
		pend_rend = true;
		pvrQueue.enqueue(PvrMessageQueue::Render);
		if (!config::DelayFrameSwapping && !ctx->rend.isRTT && !config::EmulateFramebuffer)
			pvrQueue.enqueue(PvrMessageQueue::Present);
	}
#endif
}

int rend_end_render(int tag, int cycles, int jitter, void *arg)
{
	if (settings.platform.isNaomi2())
	{
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_isp);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_vd);
	}
	else
	{
		asic_RaiseInterrupt(holly_RENDER_DONE);
		asic_RaiseInterrupt(holly_RENDER_DONE_isp);
		asic_RaiseInterrupt(holly_RENDER_DONE_vd);
	}
#ifndef LIBRETRO_FRAME_CLOCK
	if (pend_rend && config::ThreadedRendering)
		renderEnd.Wait();
#endif

	return 0;
}

void rend_vblank()
{
	if (config::EmulateFramebuffer
			|| (!render_called && fb_dirty && FB_R_CTRL.fb_enable))
	{
		if (rend_is_enabled())
		{
			FramebufferInfo fbInfo;
			fbInfo.update();
#ifdef LIBRETRO_FRAME_CLOCK
			renderScanout(fbInfo);
#else
			pvrQueue.enqueue(PvrMessageQueue::RenderFramebuffer, fbInfo);
			pvrQueue.enqueue(PvrMessageQueue::Present);
#endif
			if (!config::EmulateFramebuffer)
				DEBUG_LOG(PVR, "Direct framebuffer write detected");
		}
		fb_dirty = false;
	}
	render_called = false;
	check_framebuffer_write();
	emu.vblank();
#ifndef LIBRETRO_FRAME_CLOCK
	swapIntervalDetector.vblank();
	if (config::VblankPacing && config::ThreadedRendering)
		// Only one can be queued, so the emu thread waits here for the frontend
		pvrQueue.enqueue(PvrMessageQueue::VBlank);
#endif
}

void check_framebuffer_write()
{
	u32 fb_size = (FB_R_SIZE.fb_y_size + 1) * (FB_R_SIZE.fb_x_size + FB_R_SIZE.fb_modulus) * 4;
	fb_watch_addr_start = (SPG_CONTROL.interlace ? FB_R_SOF2 : FB_R_SOF1) & VRAM_MASK;
	fb_watch_addr_end = fb_watch_addr_start + fb_size;
}

void rend_cancel_emu_wait()
{
#ifndef LIBRETRO_FRAME_CLOCK
	if (config::ThreadedRendering)
	{
		FinishRender(NULL);
		renderEnd.Set();
		rend_allow_rollback();
		pvrQueue.cancelEnqueue();
		// Needed for android where this function may be called
		// from a thread different from the UI one
		pvrQueue.enqueue(PvrMessageQueue::Stop);
	}
#endif
}

void rend_set_fb_write_addr(u32 fb_w_sof1)
{
	if (fb_w_sof1 & 0x1000000)
		// render to texture
		return;
	fb_w_cur = fb_w_sof1;
}

void rend_swap_frame(u32 fb_r_sof)
{
#ifndef LIBRETRO_FRAME_CLOCK
	if (!config::EmulateFramebuffer && fb_r_sof == fb_w_cur && rend_is_enabled())
		pvrQueue.enqueue(PvrMessageQueue::Present);
#endif
}

void rend_disable_rollback()
{
#ifndef LIBRETRO_FRAME_CLOCK
	vramRollback.Reset();
#endif
}

void rend_allow_rollback()
{
#ifndef LIBRETRO_FRAME_CLOCK
	vramRollback.Set();
#endif
}

void rend_start_rollback()
{
#ifdef LIBRETRO_FRAME_CLOCK
	rend_worker_wait();
#else
	if (config::ThreadedRendering)
		vramRollback.Wait();
#endif
}

void rend_enable_renderer(bool enabled) {
	rendererEnabled = enabled;
}

bool rend_is_enabled() {
	return rendererEnabled;
}

void rend_serialize(Serializer& ser)
{
	ser << fb_w_cur;
	ser << render_called;
	ser << fb_dirty;
	ser << fb_watch_addr_start;
	ser << fb_watch_addr_end;
}
void rend_deserialize(Deserializer& deser)
{
	deser >> fb_w_cur;
	if (deser.version() >= Deserializer::V20)
	{
		deser >> render_called;
		deser >> fb_dirty;
		deser >> fb_watch_addr_start;
		deser >> fb_watch_addr_end;
	}
#ifdef LIBRETRO_FRAME_CLOCK
	rend_invalidate_screen();
#else
	pend_rend = false;
#endif
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
}

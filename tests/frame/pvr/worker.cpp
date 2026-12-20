// SPDX-License-Identifier: GPL-2.0-or-later
// Real PVR dispatch, TA pool, region traversal, parser and transform code.
// The frontend, GPU and DMA reader are represented by deterministic doubles.
#include "hw/holly/holly_intc.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/frame_worker.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/ta.h"
#include "rend/gles/gles.h"
#include "serialize.h"

#include <cassert>
#include <cstdio>
#include <thread>

namespace config {
RendererOption RendererType;
Option<bool> EmulateFramebuffer(""), RenderToTextureBuffer(""), PerStripSorting("");
Option<bool> FixUpscaleBleedingEdge(""), Widescreen(""), SuperWidescreen(""), Rotate90("");
Option<bool> IntegerScale(""), UseMipmaps("", true);
Option<int> RenderResolution("", 480), ScreenStretching("", 100);
Option<float> ExtraDepthScale("", 1);
}

settings_t settings{};
Emulator emu;
u32 fskip;
alignas(4) u8 pvr_regs[pvr_RegSize];
static u32 ram[4096];
template<typename T> T DYNACALL pvr_read32p(u32 address)
{
	assert(address % 4 == 0 && address < sizeof(ram));
	T value;
	std::memcpy(&value, &ram[address / 4], sizeof(value));
	return value;
}
template u32 pvr_read32p(u32);
template float pvr_read32p(u32);

void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}
void fatal_error(const char *, ...) { std::abort(); }
[[noreturn]] void os_DebugBreak() { std::abort(); }
void EventManager::registerEvent(Event, Callback, void *) {}
void EventManager::unregisterEvent(Event, Callback, void *) {}
namespace ggpo { void endOfFrame() {} }
void palette_update() {}
Serializer::Serializer(void *p, size_t size, bool rollback)
	: SerializeBase(size, rollback), data(static_cast<u8 *>(p)) {}
Deserializer::Deserializer(const void *p, size_t size, bool rollback)
	: SerializeBase(size, rollback), _version(Current), data(static_cast<const u8 *>(p)) {}

// Exercise the GLES cache entry's real retention and binding methods with
// synthetic names. No driver is required for this part either.
GLCache glcache;
static std::vector<GLuint> deleted;
void rglDeleteTextures(GLsizei count, const GLuint *ids)
{
	deleted.insert(deleted.end(), ids, ids + count);
}
BaseTextureCacheData::BaseTextureCacheData(TSP t, TCW c, int) : tsp(t), tcw(c) {}
bool BaseTextureCacheData::Delete() { std::abort(); }
bool TextureCacheData::Delete() { std::abort(); }
void TextureCacheData::UploadToGPU(int, int, const u8 *, bool, bool) { std::abort(); }

static int scheduled, recycled, interrupts, vblanks;
static std::thread::id frontend = std::this_thread::get_id(), glThread;
static void checkGL() { assert(std::this_thread::get_id() == glThread); }
static void checkSH4() { assert(std::this_thread::get_id() == frontend); }
void Emulator::vblank() { checkSH4(); ++vblanks; }
void scheduleRenderDone(TA_context *) { checkSH4(); ++scheduled; }
void onRenderContextRecycle(TA_context *) { checkSH4(); ++recycled; }
void asic_RaiseInterrupt(HollyInterruptID id)
{
	checkSH4();
	assert(id == holly_RENDER_DONE - interrupts % 3);
	++interrupts;
}
void asic_RaiseInterruptBothCLX(HollyInterruptID) { std::abort(); }

enum class Slot { Free, Reserved, Reading };
static Slot slot;
static unsigned reservations, mandatory, submissions, cancellations;
static bool resized, written;
static int width, height;
static std::promise<void> *waiting, *release;
enum class Error { None, Process, Render, Scan, Submit };
static Error error;

bool retro_reserve_screen(bool required)
{
	checkSH4();
	++reservations;
	mandatory += required;
	assert(slot != Slot::Reserved);
	if (slot == Slot::Reading)
	{
		if (!required)
			return false;
		assert(waiting && release);
		waiting->set_value();
		release->get_future().get();
		assert(slot == Slot::Free);
	}
	resized = written = false;
	slot = Slot::Reserved;
	return true;
}

void retro_resize_renderer(int w, int h, float aspect)
{
	checkGL();
	assert(slot == Slot::Reserved && !resized && !written && aspect > 0);
	width = w;
	height = h;
	resized = true;
}

void retro_submit_screen()
{
	checkGL();
	assert(slot == Slot::Reserved && resized && written);
	slot = Slot::Reading;
	++submissions;
	if (error == Error::Submit)
		throw RendererException("submit");
}

void retro_cancel_screen()
{
	checkGL();
	assert(slot == Slot::Reserved);
	slot = Slot::Free;
	++cancellations;
}

static void finishRead()
{
	assert(slot == Slot::Reading);
	slot = Slot::Free;
}

struct TestRenderer final : Renderer
{
	bool Init() override { return true; }
	void Term() override {}
	bool Present() override { std::abort(); }
	bool CanDeferScreen() const override { return true; }
	TA_context *current = nullptr;
	rend_context saved{};
	bool deferred = false;
	unsigned rtt = 0, writeback = 0, scans = 0, draws = 0, restored = 0, dropped = 0;
	u32 base = 0, patch = 0, sampled = 0, field = 0;

	void Process(TA_context *ctx) override
	{
		checkGL();
		if (error == Error::Process)
			throw RendererException("process");
		current = ctx;
		ta_parse(ctx, true);
		assert(!ctx->rend.render_passes.empty() && ctx->rend.global_param_op[0].count == 4);
	}
	void DeferScreen() override
	{
		checkGL();
		assert(!deferred && slot == Slot::Reading);
		std::swap(saved, current->rend);
		deferred = true;
	}
	void ResolveScreen(bool draw) override
	{
		checkGL();
		assert(deferred);
		if (draw)
		{
			base = saved.fog_clamp_min.full;
			++restored;
		}
		else
			++dropped;
		saved.Clear();
		deferred = false;
	}
	bool Render() override
	{
		checkGL();
		const auto& rc = current->rend;
		if (rc.isRTT || config::EmulateFramebuffer)
		{
			assert(slot != Slot::Reserved);
			if (rc.isRTT)
				++rtt;
			if (!rc.isRTT || config::RenderToTextureBuffer)
				++writeback;
			return !rc.isRTT;
		}
		assert(slot == Slot::Reserved && resized && !written && !deferred);
		if (error == Error::Render)
			return false;
		if (rc.clearFramebuffer)
			base = 0;
		if (rc.fbClip.size.x == 640)
			base = rc.fog_clamp_min.full;
		patch = rc.fog_clamp_min.full;
		sampled = rtt;
		written = true;
		++draws;
		return true;
	}
	void RenderFramebuffer(const FramebufferInfo& info) override
	{
		checkGL();
		assert(slot == Slot::Reserved && resized && !written);
		if (error == Error::Scan)
			throw RendererException("scan");
		field = info.spg_status.fieldnum;
		++scans;
		written = true;
	}
};

// Supply a 20x15 region list, optionally repeating the first tile for
// another pass or leaving a hole in the middle of the bounding rectangle.
static void startRender(u32 address, u32 color, bool partial = false, bool hole = false, int passes = 1)
{
	const int before = recycled;
	for (int pass = 0; pass < passes; ++pass)
	{
		ram[256 + pass] = 0x800 + pass * 32;
		SetCurrentTARC(ram[256 + pass]);
	}
	unsigned ptr = REGION_BASE / 4;
	for (int i = 0; i < 300; ++i)
	{
		if (hole && i == 150)
			continue;
		for (int n = 0; n < (i == 0 ? passes : 1); ++n)
		{
			RegionArrayTile tile{};
			tile.X = i % 20;
			tile.Y = i / 20;
			tile.LastRegion = i == 299;
			ram[ptr] = tile.full;
			ram[ptr + 1] = (256 + n) * 4;
			ptr += 6;
		}
	}
	FB_W_SOF1 = address;
	FB_X_CLIP.max = partial ? 319 : 639;
	FOG_CLAMP_MIN.full = color;
	rend_start_render();
	assert(recycled == before + passes);
	rend_end_render(0, 0, 0, nullptr);
	assert(interrupts == scheduled * 3);
}

static std::thread startWorker()
{
	rend_worker_reset();
	return std::thread([] {
		glThread = std::this_thread::get_id();
		try {
			while (rend_worker_step()) {}
		} catch (const RendererException&) {
			assert(error != Error::None);
			rend_worker_fail();
		}
	});
}

static void testScreens(TestRenderer& gpu)
{
	auto worker = startWorker();
	startRender(0, 1);
	assert(width == 640 && height == 480 && submissions == 1 && mandatory == 0);
	rend_swap_frame(0);
	rend_vblank();
	assert(vblanks == 1 && submissions == 1);
	for (unsigned i = 0; i < 1000; ++i)
		startRender(0x10000, i + 2);
	assert(fskip == 1000 && gpu.draws == 1 && gpu.dropped == 999 && gpu.deferred);
	assert(FrameCount == 2 && mandatory == 0 && submissions == 1);

	// Mandatory offscreen work bypasses a busy screen and must complete
	// before STARTRENDER returns, including both VRAM writeback modes.
	const unsigned before = reservations;
	startRender(0x1000000, 0);
	config::RenderToTextureBuffer = true;
	startRender(0x1000000, 0);
	config::RenderToTextureBuffer = false;
	assert(gpu.rtt == 2 && gpu.writeback == 1 && reservations == before);

	std::promise<void> entered, released;
	waiting = &entered;
	release = &released;
	std::thread reader([&] {
		entered.get_future().get();
		finishRead();
		released.set_value();
	});
	startRender(0x10000, 2000, true);
	reader.join();
	waiting = release = nullptr;
	assert(mandatory == 1 && gpu.restored == 1 && gpu.base == 1001 && gpu.patch == 2000);
	assert(gpu.sampled == 2 && submissions == 2);
	// A deferred request for another address has not erased the current
	// physical color buffer. A patch to the latter should reuse its base.
	startRender(0, 7);
	finishRead();
	startRender(0x10000, 2001, true);
	assert(gpu.base == 1001 && gpu.patch == 2001 && gpu.restored == 1);
	finishRead();

	startRender(0x10000, 3, false, true);
	assert(mandatory == 3);
	finishRead();
	SCALER_CTL.fieldselect = 1;
	startRender(0x10000, 4);
	SCALER_CTL.fieldselect = 0;
	assert(mandatory == 4);
	finishRead();

	for (unsigned i = 0; i < 128; ++i)
	{
		startRender(0x1000000, i);
		startRender(0, i, false, false, 2);
		assert(gpu.sampled == i + 3 && mandatory == 4);
		finishRead();
	}
	rend_vblank();
	fb_dirty = true;
	FB_R_CTRL.vclk_div = 0;
	startRender(0x1000000, 0);
	rend_vblank();
	assert(gpu.scans == 1 && width == 640 && height == 240 && mandatory == 5);
	FB_R_CTRL.vclk_div = 1;
	startRender(0, 42);
	assert(gpu.deferred && gpu.scans == 1 && slot == Slot::Reading);
	rend_worker_barrier();
	assert(!gpu.deferred && gpu.base == 42 && slot == Slot::Reading);

	config::EmulateFramebuffer = true;
	const auto reserved = reservations;
	startRender(0, 4);
	assert(gpu.writeback == 2 && reservations == reserved);
	rend_vblank();
	assert(gpu.scans == 1 && slot == Slot::Reading);
	finishRead();
	SPG_CONTROL.interlace = SPG_STATUS.fieldnum = 1;
	rend_vblank();
	assert(gpu.scans == 2 && gpu.field == 1 && mandatory == 6);
	finishRead();
	SPG_CONTROL.interlace = SPG_STATUS.fieldnum = 0;
	config::EmulateFramebuffer = false;
	rend_worker_barrier();
	rend_worker_stop();
	worker.join();
}

static void testReset(TestRenderer& gpu)
{
	for (int i = 0; i < 12; ++i)
	{
		auto worker = startWorker();
		startRender(0, 9);
		startRender(0, 10);
		finishRead();
		if (i % 3 == 0)
			tactx_Term(); // soft reset
		else if (i % 3 == 1)
			rend_reset();
		else
		{
			rend_worker_barrier();
			u8 bytes[64];
			Serializer ser(bytes, sizeof(bytes));
			rend_serialize(ser);
			Deserializer deser(bytes, ser.size());
			rend_deserialize(deser);
		}
		startRender(0, 11, true);
		assert(!gpu.deferred && gpu.base == 0 && gpu.patch == 11);
		finishRead();
		rend_worker_barrier();
		rend_worker_stop();
		worker.join();
	}
}

static void testErrors()
{
	for (Error fault : { Error::Process, Error::Render, Error::Scan, Error::Submit })
	{
		error = fault;
		auto worker = startWorker();
		auto before = cancellations;
		if (fault == Error::Scan)
		{
			rend_vblank();
			fb_dirty = true;
			rend_vblank();
		}
		else
			startRender(0, 1);
		worker.join();
		rend_worker_barrier();
		assert(cancellations == before + (fault != Error::Submit));
		if (fault == Error::Submit)
			finishRead();
		assert(slot == Slot::Free);
		error = Error::None;
	}
	auto idle = startWorker();
	rend_worker_fail();
	idle.join();
}

static void testActiveStop()
{
	FrameWorker gate;
	gate.reset();
	std::promise<void> entered, proceed;
	std::atomic<bool> done{false};
	std::thread consumer([&] { assert(!gate.step()); });
	std::thread producer([&] {
		gate.run([&] {
			entered.set_value();
			proceed.get_future().get();
			done = true;
		});
		assert(done);
	});
	entered.get_future().get();
	gate.stop();
	std::thread barrier([&] { gate.barrier(); assert(done); });
	proceed.set_value();
	producer.join();
	consumer.join();
	barrier.join();
}

static void testLateInputs()
{
	TextureCacheData texture(TSP{}, TCW{}, 0);
	texture.width = 64;
	texture.height = 32;
	texture.texID = 5;
	texture.gpuPalette = true;
	texture.retain();
	texture.retain(); // same texture on another polygon
	texture.detachRetained();
	assert(texture.texID == 0);
	texture.texID = 6;
	texture.gpuPalette = false;
	texture.detachRetained();
	assert(texture.texID == 6);
	assert(texture.binding(true).texID == 5 && texture.binding(true).gpuPalette);
	assert(texture.binding(false).texID == 6 && !texture.binding(false).gpuPalette);
	texture.release();
	texture.release();
	assert(deleted == std::vector<GLuint>{5});
	texture.retain();
	texture.release();
	assert(deleted.size() == 1);

	rend_context rc{};
	rc.globClip = {640, 480};
	rc.scaler_ctl.vscalefactor = 1024;
	getPvrFramebufferSize(rc, rc.draw.viewport.x, rc.draw.viewport.y);
	const TransformMatrix original(rc, 640, 480);
	FB_R_CTRL.vclk_div = 0;
	const TransformMatrix changed(rc, 640, 480);
	rc.draw.deferred = true;
	const TransformMatrix saved(rc, 640, 480);
	assert(original.GetNormalMatrix() != changed.GetNormalMatrix());
	assert(original.GetNormalMatrix() == saved.GetNormalMatrix());
	FB_R_CTRL.vclk_div = 1;
}

static void testTransfer()
{
	FrameWorker gate;
	gate.reset();
	std::promise<void> finishDraw;
	auto done = finishDraw.get_future();
	std::atomic<unsigned> order{0};
	std::thread consumer([&] { while (gate.step()) {} });
	auto job = std::make_shared<int>(17);
	std::weak_ptr<int> lease = job;
	gate.run([&, scene = std::move(job)] {
		order = 1;
		gate.releaseInputs();
		done.wait();
		assert(*scene == 17);
		order = 2;
	});
	assert(!job && !lease.expired() && order == 1);
	finishDraw.set_value();
	gate.run([&] { assert(order == 2 && lease.expired()); });
	gate.barrier();
	gate.stop();
	consumer.join();
}

int main()
{
	settings.platform.vram_mask = 8_MB - 1;
	REGION_BASE = 0x1000;
	FPU_PARAM_CFG = 1 << 21;
	ISP_BACKGND_D.f = 1;
	TA_GLOB_TILE_CLIP.tile_x_num = 19;
	TA_GLOB_TILE_CLIP.tile_y_num = 14;
	SCALER_CTL.vscalefactor = 1024;
	FB_Y_CLIP.max = FB_R_SIZE.fb_y_size = 479;
	FB_R_SIZE.fb_x_size = 319;
	FB_R_CTRL.vclk_div = FB_R_CTRL.fb_enable = 1;
	TestRenderer gpu;
	renderer = &gpu;
	testScreens(gpu);
	testReset(gpu);
	testErrors();
	testActiveStop();
	testTransfer();
	testLateInputs();
	tactx_Term();
	renderer = nullptr;
	std::printf("PVR: %d STARTRENDER, %d IRQ, %d TA recycled, %u skipped, %u submitted, %u cancelled\n",
			scheduled, interrupts, recycled, fskip, submissions, cancellations);
}

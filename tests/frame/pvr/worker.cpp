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
#include "util/worker_thread.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace config {
RendererOption RendererType;
Option<bool> EmulateFramebuffer(""), RenderToTextureBuffer(""), PerStripSorting("");
Option<bool> FixUpscaleBleedingEdge(""), Widescreen(""), SuperWidescreen(""), Rotate90("");
Option<bool> IntegerScale(""), UseMipmaps("", true);
Option<int> RenderResolution("", 480), ScreenStretching("", 100);
Option<float> ExtraDepthScale("", 1);
IntOption TextureUpscale("", 1);
Option<bool> DumpTextures("");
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
CustomTexture custom_texture;
CustomTexture::~CustomTexture() = default;
bool CustomTexture::enabled() { return false; }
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

enum class Slot { Free, Reserved, Reading };
static Slot slot;
static int scheduled, recycledSH4, recycledGL, interrupts, vblanks;
static std::thread::id frontend = std::this_thread::get_id(), glThread;
static void checkGL() { assert(std::this_thread::get_id() == glThread); }
static void checkSH4() { assert(std::this_thread::get_id() == frontend); }
void Emulator::vblank() { checkSH4(); ++vblanks; }
void scheduleRenderDone(TA_context *) { checkSH4(); ++scheduled; }

// GL records each captured scene by its unique color, even when the pool
// reuses a TA address. SH4 checks the sequence only at synchronization points.
enum SceneStep { Captured, Held, Parsed, Drawn, Recycled };
using SceneTrace = std::vector<std::pair<SceneStep, u32>>;
static SceneTrace trace;
static void expectTrace(const SceneTrace& expected)
{
	assert(trace == expected);
	trace.clear();
}

void onRenderContextRecycle(TA_context *ctx)
{
	if (ctx->rend.draw.independent && std::this_thread::get_id() == glThread)
	{
		checkGL();
		if (!ctx->rend.draw.deferred && !ctx->rend.isRTT)
			assert(slot == Slot::Reading); // accepted screen has been submitted
		trace.emplace_back(Recycled, ctx->rend.fog_clamp_min.full);
		++recycledGL;
	}
	else
	{
		checkSH4();
		++recycledSH4;
	}
}

void asic_RaiseInterrupt(HollyInterruptID id)
{
	checkSH4();
	assert(id == holly_RENDER_DONE - interrupts % 3);
	++interrupts;
}
void asic_RaiseInterruptBothCLX(HollyInterruptID) { std::abort(); }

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
	unsigned lookups = 0;
	bool allowResident = false;
	BaseTextureCacheData *destination = nullptr;
	unsigned resident = 0;
	BaseTextureCacheData *GetTexture(TSP, TCW, int) override
	{
		++lookups;
		return nullptr;
	}
	bool Init() override { return true; }
	void Term() override {}
	bool Present() override { std::abort(); }
	bool CanDeferScreen() const override { return true; }
	bool CaptureResident(TA_context *ctx, BaseTextureCacheData *pending) override
	{
		checkSH4();
		if (!allowResident)
			return false;
		assert(pending == destination);
		auto& rc = ctx->rend;
		assert(rc.inputs.collected && !rc.inputs.captured && rc.inputs.textures.size() == 1);
		rc.inputs.collected = false;
		rc.inputs.captured = true;
		rc.draw.independent = true;
		++resident;
		return true;
	}
	TA_context *current = nullptr;
	std::unique_ptr<TA_context, decltype(&tactx_Recycle)> commands{nullptr, tactx_Recycle};
	std::future<void> resume;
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
		if (ctx->getTADataBegin() != ctx->getTADataEnd())
		{
			// Textured strips opt into early release for private GL targets.
			auto& rc = ctx->rend;
			assert(!deferred || rc.isRTT);
			rc.draw.independent = true;
			if (rc.isRTT)
				rc.draw.gpuTarget = destination;
			assert(ta_capture_inputs(ctx));
			assert(rc.inputs.textures.size() == 1 && rc.inputs.next == 0);
			trace.emplace_back(Captured, rc.fog_clamp_min.full);
			return;
		}
		ta_parse(ctx, true);
		assert(!ctx->rend.render_passes.empty() && ctx->rend.global_param_op[0].count == 4);
	}
	void waitForSH4()
	{
		if (resume.valid())
		{
			assert(resume.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
			resume.get();
		}
	}
	bool DeferCommands(TA_context *ctx) override
	{
		checkGL();
		assert((current == ctx || allowResident) && !commands && !deferred);
		waitForSH4();
		assert(ctx->rend.inputs.captured && ctx->rend.render_passes.empty());
		ctx->rend.draw.deferred = true;
		commands.reset(ctx);
		current = nullptr;
		deferred = true;
		trace.emplace_back(Held, ctx->rend.fog_clamp_min.full);
		return true;
	}
	void FinishScene(TA_context *ctx) override
	{
		checkGL();
		if (ctx != commands.get())
		{
			assert(ctx == current || allowResident);
			current = ctx;
			waitForSH4();
		}
		auto& rc = ctx->rend;
		assert(rc.inputs.captured && rc.inputs.next == 0 && rc.render_passes.empty());
		ta_parse(ctx, true);
		assert(rc.render_passes.size() == 1 && rc.inputs.next == 1);
		assert(rc.global_param_op.at(1).count == 3 && rc.verts.size() == 7);
		assert(rc.verts.back().col[3] == 255);
		trace.emplace_back(Parsed, rc.fog_clamp_min.full);
	}
	void DeferScreen() override
	{
		checkGL();
		assert(!deferred && !current->rend.inputs.captured && slot == Slot::Reading);
		std::swap(saved, current->rend);
		deferred = true;
	}
	void ResolveScreen(bool draw) override
	{
		checkGL();
		assert(deferred);
		if (draw)
		{
			if (commands)
				FinishScene(commands.get());
			base = (commands ? commands->rend : saved).fog_clamp_min.full;
			++restored;
		}
		else
			++dropped;
		if (commands)
			commands.reset();
		else
			saved.Clear();
		deferred = false;
	}
	bool Render() override
	{
		checkGL();
		const auto& rc = current->rend;
		if (rc.isRTT || config::EmulateFramebuffer)
		{
			if (!rc.draw.independent)
				assert(slot != Slot::Reserved);
			else
			{
				assert(rc.isRTT && !config::RenderToTextureBuffer && !config::EmulateFramebuffer);
				trace.emplace_back(Drawn, rc.fog_clamp_min.full);
			}
			if (rc.isRTT)
				++rtt;
			if (!rc.isRTT || config::RenderToTextureBuffer)
				++writeback;
			return !rc.isRTT;
		}
		assert(slot == Slot::Reserved && resized && !written && !deferred);
		if (error == Error::Render)
			return false;
		if (rc.inputs.captured)
		{
			assert(rc.render_passes.size() == 1);
			trace.emplace_back(Drawn, rc.fog_clamp_min.full);
		}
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
static void prepareRender(u32 address, u32 color, bool partial = false, bool hole = false, int passes = 1)
{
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
}

static void dispatchRender(int expectedSH4Returns)
{
	const int before = recycledSH4;
	rend_start_render();
	assert(recycledSH4 == before + expectedSH4Returns);
	rend_end_render(0, 0, 0, nullptr);
	assert(interrupts == scheduled * 3);
}

static void startRender(u32 address, u32 color, bool partial = false, bool hole = false, int passes = 1)
{
	prepareRender(address, color, partial, hole, passes);
	dispatchRender(passes);
}

struct Strip64
{
	TA_PolyParam0 header{};
	TA_VertexParam vertices[3]{};
	Ta_Dma end{};

	Strip64()
	{
		header.pcw.ParaType = ParamType_Polygon_or_Modifier_Volume;
		header.pcw.Texture = header.pcw.Col_Type = 1; // type 5, floating color
		header.tcw.full = 23;
		for (auto& v : vertices)
		{
			v.pcw.ParaType = ParamType_Vertex_Parameter;
			v.vtx5A.xyz[2] = 1;
			v.vtx5B.BaseA = 1;
		}
		vertices[1].vtx5A.xyz[0] = vertices[2].vtx5A.xyz[1] = 1;
		vertices[2].pcw.EndOfStrip = 1;
		end.pcw.ParaType = ParamType_End_Of_List;
	}

	void write(tad_context& tad) const
	{
		std::memcpy(tad.thd_root, this, sizeof(*this));
		tad.thd_data = tad.thd_root + sizeof(*this);
	}
};
static_assert(sizeof(Strip64) == 32 + 3 * 64 + 32);

static void startCaptured(u32 color, bool partial = false)
{
	prepareRender(0x10000, color, partial);
	Strip64{}.write(ta_tad);
	dispatchRender(0);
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
	rend_worker_wait(); // save must leave B pending and A intact
	assert(gpu.deferred);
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

static void testDeferredCommands(TestRenderer& gpu)
{
	auto worker = startWorker();
	startRender(0, 100); // keep the DMA reader busy
	const auto submitted = submissions, before = gpu.lookups, rtt = gpu.rtt;
	const auto restored = gpu.restored, dropped = gpu.dropped;
	rend_take_work_stats();

	// GL cannot finish DeferCommands until STARTRENDER and the IRQs have
	// returned on SH4. A worker barrier here would consume the pending base.
	std::promise<void> defer;
	gpu.resume = defer.get_future();
	startCaptured(1);
	expectTrace({{Captured, 1}});
	assert(gpu.lookups == before + 1 && slot == Slot::Reading);
	defer.set_value();

	// Even at the same address, the next full screen replaces scene 1
	// without parsing it. Only scene 2 is needed by the partial draw.
	startCaptured(2);
	rend_worker_wait();
	expectTrace({{Held, 1}, {Recycled, 1}, {Captured, 2}, {Held, 2}});
	assert(gpu.commands && gpu.base == 100);
	finishRead();
	startCaptured(3, true);
	rend_worker_barrier();
	expectTrace({{Parsed, 2}, {Recycled, 2}, {Captured, 3}, {Parsed, 3}, {Drawn, 3}, {Recycled, 3}});
	assert(gpu.dropped == dropped + 1 && gpu.restored == restored + 1);
	assert(gpu.base == 2 && gpu.patch == 3 && submissions == submitted + 1);

	// This RTT is synchronous, so it also provides a checkpoint that doesn't
	// resolve the held screen. The patch must see both results.
	startCaptured(4);
	startRender(0x1000000, 0);
	expectTrace({{Captured, 4}, {Held, 4}});
	assert(gpu.rtt == rtt + 1 && gpu.commands && slot == Slot::Reading);
	finishRead();
	std::promise<void> finish;
	gpu.resume = finish.get_future();
	startCaptured(5, true);
	expectTrace({{Parsed, 4}, {Recycled, 4}, {Captured, 5}});
	assert(gpu.restored == restored + 2 && gpu.base == 4 && !gpu.commands);
	assert(slot == Slot::Reserved && submissions == submitted + 1);
	const u32 original = REGION_BASE;
	REGION_BASE = ~0u; // SH4 is free to change guest state before FinishScene
	finish.set_value();
	rend_worker_barrier();
	REGION_BASE = original;
	expectTrace({{Parsed, 5}, {Drawn, 5}, {Recycled, 5}});
	assert(gpu.base == 4 && gpu.patch == 5 && gpu.sampled == rtt + 1);
	const auto stats = rend_take_work_stats();
	assert(stats.screens == 5 && stats.async == 5 && stats.full == 3 && stats.omitted == 3);
	assert(stats.textures == 1 && gpu.lookups == before + 5);

	// Changing renderer options resolves a pending base once without submitting it.
	startCaptured(6);
	rend_worker_barrier();
	rend_worker_barrier();
	rend_worker_stop();
	worker.join();
	expectTrace({{Captured, 6}, {Held, 6}, {Parsed, 6}, {Recycled, 6}});
	assert(gpu.base == 6 && submissions == submitted + 2);
	finishRead();
}

static void testGpuTexture(TestRenderer& gpu)
{
	auto worker = startWorker();
	const auto before = gpu.rtt, reserved = reservations;
	rend_take_work_stats();
	std::promise<void> finish;
	gpu.resume = finish.get_future();
	prepareRender(0x1000000, 10);
	Strip64{}.write(ta_tad);
	dispatchRender(0);
	expectTrace({{Captured, 10}});
	assert(gpu.rtt == before && reservations == reserved);
	// SH4 has returned. Overwrite the guest region array for a dependent
	// screen; the previous draw still has its inputs and owns the worker.
	prepareRender(0, 11);
	finish.set_value();
	dispatchRender(1);
	expectTrace({{Parsed, 10}, {Drawn, 10}, {Recycled, 10}});
	assert(gpu.sampled == before + 1 && reservations == reserved + 1);
	finishRead();
	const auto stats = rend_take_work_stats();
	assert(stats.textures == 1 && stats.asyncTextures == 1 && !stats.async);
	rend_worker_stop();
	worker.join();
}

static void testResidentScene(TestRenderer& gpu)
{
	auto worker = startWorker();
	rend_take_work_stats();
	gpu.allowResident = true;
	startCaptured(20);
	rend_worker_wait();
	expectTrace({{Captured, 20}, {Parsed, 20}, {Drawn, 20}, {Recycled, 20}});
	const auto before = gpu.lookups;
	startCaptured(21);
	rend_worker_wait(); // A save preserves the raw scene and does not pin it.
	assert(gpu.resident == 1 && !gpu.commands && gpu.lookups == before);
	prepareRender(0x10000, 22);
	Strip64{}.write(ta_tad);
	dispatchRender(1); // replaced 21 before the renderer needed it
	assert(gpu.resident == 2);
	startRender(0x1000000, 0); // pin 22 before the RTT replaces any binding
	expectTrace({{Held, 22}});
	assert(gpu.commands && gpu.lookups == before);
	finishRead();
	startCaptured(23, true);
	rend_worker_wait();
	expectTrace({{Parsed, 22}, {Recycled, 22}, {Captured, 23}, {Parsed, 23}, {Drawn, 23}, {Recycled, 23}});
	assert(gpu.base == 22 && gpu.patch == 23 && gpu.lookups == before + 1);
	startCaptured(24);
	assert(gpu.resident == 3);
	const auto recycled = recycledSH4;
	rend_invalidate_screen();
	assert(recycledSH4 == recycled + 1 && !gpu.commands);
	finishRead();
	auto stats = rend_take_work_stats();
	assert(stats.resident == 3 && stats.omitted == 3 && stats.screens == 5);
	gpu.allowResident = false;
	rend_worker_stop();
	worker.join();
}

static void testPendingTexture(TestRenderer& gpu)
{
	auto worker = startWorker();
	startRender(0, 30); // leave screen reserved by the DMA reader
	TextureCacheData texture(TSP{}, TCW{}, 0);
	gpu.destination = &texture;
	gpu.allowResident = true;
	const auto before = gpu.resident;
	std::promise<void> finish;
	gpu.resume = finish.get_future();
	prepareRender(0x1000000, 31);
	Strip64{}.write(ta_tad);
	dispatchRender(0);
	startCaptured(32); // must not wait on or read the pending RTT binding
	assert(gpu.resident == before + 1);
	expectTrace({{Captured, 31}});
	finish.set_value();
	rend_worker_wait();
	expectTrace({{Parsed, 31}, {Drawn, 31}, {Recycled, 31}});
	finishRead();
	startRender(0x10000, 33, true);
	expectTrace({{Held, 32}, {Parsed, 32}, {Recycled, 32}});
	assert(gpu.base == 32 && gpu.patch == 33);
	gpu.allowResident = false;
	gpu.destination = nullptr;
	finishRead();
	rend_worker_stop();
	worker.join();
}

static void testReplaceDuringTexture(TestRenderer& gpu)
{
	auto worker = startWorker();
	TextureCacheData texture(TSP{}, TCW{}, 0);
	gpu.destination = &texture;
	enum class Next { Patch, Options, Reset };
	for (auto next : {Next::Patch, Next::Options, Next::Reset})
	{
		startRender(0, 50); // DMA still owns the screen
		startCaptured(51);
		rend_worker_wait();
		expectTrace({{Captured, 51}, {Held, 51}});
		const auto before = gpu.resident, dropped = gpu.dropped;
		gpu.allowResident = true;
		std::promise<void> finish;
		gpu.resume = finish.get_future();
		prepareRender(0x1000000, 52);
		Strip64{}.write(ta_tad);
		dispatchRender(0);
		startCaptured(53); // must return while 52 is blocked and 51 still pinned
		assert(gpu.resident == before + 1);
		expectTrace({{Captured, 52}});
		finish.set_value();
		rend_worker_wait(); // save drains RTT without touching either scene
		expectTrace({{Parsed, 52}, {Drawn, 52}, {Recycled, 52}});
		assert(gpu.commands && gpu.commands->rend.fog_clamp_min.full == 51);
		if (next == Next::Reset)
			rend_invalidate_screen();
		else if (next == Next::Options)
		{
			rend_worker_barrier();
			assert(gpu.base == 53 && !gpu.commands);
		}
		finishRead();
		startRender(0x10000, 54, true);
		assert(gpu.dropped == dropped + 1 && !gpu.commands && gpu.patch == 54);
		if (next == Next::Reset)
		{
			expectTrace({{Recycled, 51}});
			assert(gpu.base == 0);
		}
		else
		{
			expectTrace({{Recycled, 51}, {Held, 53}, {Parsed, 53}, {Recycled, 53}});
			assert(gpu.base == 53);
		}
		gpu.allowResident = false;
		finishRead();
	}
	gpu.destination = nullptr;
	rend_worker_stop();
	worker.join();
}

static void testScreenAfterTexture(TestRenderer& gpu)
{
	auto worker = startWorker();
	TextureCacheData texture(TSP{}, TCW{}, 0);
	gpu.destination = &texture;
	gpu.allowResident = true;
	rend_take_work_stats();
	for (bool busy : {true, false})
	{
		const auto before = gpu.rtt;
		std::promise<void> finish;
		if (busy)
			gpu.resume = finish.get_future();
		prepareRender(0x1000000, 40);
		Strip64{}.write(ta_tad);
		dispatchRender(0);
		if (!busy)
			rend_worker_wait();
		startCaptured(41);
		if (busy)
		{
			// The screen holds a reservation but cannot read the binding yet.
			assert(gpu.rtt == before && slot == Slot::Reserved);
			finish.set_value();
		}
		rend_worker_wait();
		expectTrace({{Captured, 40}, {Parsed, 40}, {Drawn, 40}, {Recycled, 40},
				{Parsed, 41}, {Drawn, 41}, {Recycled, 41}});
		assert(gpu.sampled == before + 1 && gpu.base == 41);
		finishRead();
	}
	const auto stats = rend_take_work_stats();
	assert(stats.afterTexture == 2 && stats.asyncTextures == 2 && !stats.omitted);
	gpu.allowResident = false;
	gpu.destination = nullptr;
	rend_worker_stop();
	worker.join();
}

static void testFailedTexture()
{
	FrameWorker gate;
	gate.reset();
	std::promise<void> release;
	auto result = release.get_future();
	std::thread consumer([&] {
		try {
			gate.step();
			std::abort();
		} catch (const RendererException&) {}
	});
	gate.run([&] {
		gate.releaseInputs();
		result.get();
		throw RendererException("failed texture");
	});
	auto lease = std::make_shared<int>();
	std::weak_ptr<int> reservation = lease;
	gate.finishWithScreen([owner = std::move(lease)] { std::abort(); });
	assert(!reservation.expired());
	release.set_value();
	gate.barrier();
	assert(reservation.expired() && !gate.running());
	consumer.join();
}

static void testInvalidateCommands(TestRenderer& gpu)
{
	enum class Invalidate { Stop, SoftReset, Reset, Load };
	for (auto action : {Invalidate::Stop, Invalidate::SoftReset, Invalidate::Reset, Invalidate::Load})
	{
		auto worker = startWorker();
		startRender(0x10000, 7);
		startCaptured(8);
		rend_worker_wait();
		assert(gpu.commands && gpu.base == 7);
		const auto dropped = gpu.dropped;
		switch (action)
		{
		case Invalidate::Stop:
			rend_worker_stop(); // interrupted session, no draining barrier
			worker.join();
			worker = startWorker();
			break;
		case Invalidate::SoftReset:
			tactx_Term();
			break;
		case Invalidate::Reset:
			rend_reset();
			break;
		case Invalidate::Load:
		{
			u8 bytes[64];
			Serializer ser(bytes, sizeof(bytes));
			rend_serialize(ser);
			assert(gpu.commands);
			Deserializer deser(bytes, ser.size());
			rend_deserialize(deser);
			break;
		}
		}
		finishRead();
		startRender(0x10000, 9, true);
		rend_worker_barrier();
		expectTrace({{Captured, 8}, {Held, 8}, {Recycled, 8}});
		assert(!gpu.commands && gpu.dropped == dropped + 1);
		assert(gpu.base == 0 && gpu.patch == 9);
		finishRead();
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
	assert(texture.binding(true).texID == 6 && !texture.binding(true).gpuPalette);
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

static void testPaletteKey()
{
	struct Keys : BaseTextureCache<TextureCacheData> {
		using BaseTextureCache::textureKey;
	} keys;
	TCW tcw{};
	tcw.full = 0;
	tcw.PixelFmt = PixelPal4;
	assert(BaseTextureCacheData::IsGpuHandledPaletted(TSP{}, tcw, 0));
	const auto cpu0 = keys.textureKey(TSP{}, tcw, 1);
	const auto gpu0 = keys.textureKey(TSP{}, tcw, 0);
	tcw.PalSelect = 1;
	assert(gpu0 == keys.textureKey(TSP{}, tcw, 0));
	assert(gpu0 != cpu0 && cpu0 != keys.textureKey(TSP{}, tcw, 1));
	tcw.full = 0;
	const auto base = keys.textureKey(TSP{}, tcw, 0);
	tcw.StrideSel = 1;
	assert(base == keys.textureKey(TSP{}, tcw, 0));
	tcw.ScanOrder = 1;
	assert(base != keys.textureKey(TSP{}, tcw, 0));
}

static void testCapturedInputs(TestRenderer& gpu)
{
	auto *ctx = tactx_Alloc();
	Ta_Dma stream[5]{};
	stream[0].pcw.ParaType = ParamType_Polygon_or_Modifier_Volume;
	stream[0].pcw.Texture = 1;
	stream[0].data_32[1] = 15;
	stream[0].data_32[2] = 23;
	for (int i = 1; i < 4; ++i)
		stream[i].pcw.ParaType = ParamType_Vertex_Parameter;
	stream[3].pcw.EndOfStrip = 1;
	stream[4].pcw.ParaType = ParamType_End_Of_List;
	std::memcpy(ctx->tad.thd_root, stream, sizeof(stream));
	ctx->tad.thd_data += sizeof(stream);
	const auto before = gpu.lookups;
	assert(ta_capture_inputs(ctx));
	assert(gpu.lookups == before + 1);
	assert(ctx->rend.inputs.textures[0].tcw.full == 23);
	bool sorted = ctx->rend.inputs.region.autosort;
	const u32 original = REGION_BASE;
	REGION_BASE = ~0u; // a live read during parsing would fail the VRAM stub
	ta_parse(ctx, true);
	assert(ctx->rend.render_passes.at(0).autosort == sorted);
	assert(gpu.lookups == before + 1 && ctx->rend.inputs.next == 1);
	REGION_BASE = original;
	ctx->Reset();
	assert(!ctx->rend.inputs.captured);
	stream[0].pcw.ParaType = ParamType_Sprite;
	std::memcpy(ctx->tad.thd_root, stream, sizeof(Ta_Dma) * 2);
	ctx->tad.thd_data += sizeof(Ta_Dma) * 2;
	assert(!ta_capture_inputs(ctx)); // a sprite vertex needs another 32 bytes
	tactx_Recycle(ctx);
}

static void testStrip64AndRecovery(TestRenderer& gpu)
{
	const auto before = gpu.lookups;
	Strip64 strip;
	auto *bad = tactx_Alloc();
	strip.vertices[2].pcw.EndOfStrip = 0;
	strip.write(bad->tad);
	assert(!ta_capture_inputs(bad)); // EOL inside a 64-byte polygon strip
	strip.vertices[2].pcw.EndOfStrip = 1;
	strip.write(bad->tad);
	--bad->tad.thd_data;
	assert(!ta_collect_inputs(bad)); // byte-truncated savestate
	strip.write(bad->tad);
	bad->tad.thd_data -= 2 * sizeof(Ta_Dma); // missing final color half and EOL
	assert(!ta_capture_inputs(bad) && gpu.lookups == before);

	strip.write(bad->tad);
	assert(ta_capture_inputs(bad));
	bad->rend.inputs.textures.at(0).tcw.full ^= 1;
	try {
		ta_parse(bad, true);
		assert(false && "sceneTexture accepted a mismatched TCW");
	} catch (const RendererException& ex) {
		assert(std::strcmp(ex.what(), "TA texture order mismatch") == 0);
	}

	// Allocate before recycling so that the next parser entry must use a
	// different context. Its vd_ctx == nullptr check must still succeed.
	auto *fresh = tactx_Alloc();
	tactx_Recycle(bad);
	strip.write(fresh->tad);
	assert(ta_capture_inputs(fresh));
	ta_parse(fresh, true);
	assert(fresh->rend.inputs.next == 1 && gpu.lookups == before + 2);
	assert(fresh->rend.global_param_op.at(1).count == 3 && fresh->rend.verts.size() == 7);
	tactx_Recycle(fresh);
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
	testPaletteKey();
	testCapturedInputs(gpu);
	testStrip64AndRecovery(gpu);
	testDeferredCommands(gpu);
	testGpuTexture(gpu);
	testResidentScene(gpu);
	testPendingTexture(gpu);
	testReplaceDuringTexture(gpu);
	testScreenAfterTexture(gpu);
	testFailedTexture();
	testInvalidateCommands(gpu);
	tactx_Term();
	renderer = nullptr;
	std::printf("PVR: %d STARTRENDER, %d IRQ, %d TA recycled, %u skipped, %u submitted, %u cancelled\n",
			scheduled, interrupts, recycledSH4 + recycledGL, fskip, submissions, cancellations);
}

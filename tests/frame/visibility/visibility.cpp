// SPDX-License-Identifier: GPL-2.0-or-later
#include "rend/gles/strip_visibility.h"
#include "rend/transform_matrix.h"
#include <cassert>
#include <cstdio>
#include <random>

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

using gles::StripVisibility;
constexpr StripVisibility::Target screen{RenderType::OpenGL, true, true, true, false};

static Vertex point(float x, float y, float z = 1)
{
	Vertex v{};
	v.x = x;
	v.y = y;
	v.z = z;
	return v;
}

static PolyParam strip(u32 first = 0, u32 count = 3)
{
	PolyParam p{};
	p.init();
	p.first = first;
	p.count = count;
	return p;
}

static glm::mat4 matrix(bool wide = false)
{
	rend_context ctx{};
	ctx.draw.independent = true;
	ctx.draw.viewport = {640, 480};
	config::Widescreen = wide;
	config::ExtraDepthScale = 2;
	return TransformMatrix(ctx, wide ? 854 : 640, 480).GetNormalMatrix();
}

#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__) || defined(_M_FP_FAST)
int main()
{
	rend_context ctx{};
	ctx.idx = {0, 1, 2};
	ctx.verts = {point(700, 0), point(750, 30), point(690, 90)};
	assert(StripVisibility(ctx, matrix(), screen).mayBeVisible(strip()));
	std::puts("PASS: culling disabled under unsafe floating-point assumptions");
}
#else
constexpr u32 restart = std::numeric_limits<u32>::max();

static void checkScreen()
{
	rend_context ctx{};
	ctx.idx = {0, 1, 2};
	const auto m = matrix();
	const StripVisibility normal(ctx, m, screen), wide(ctx, matrix(true), screen);
	for (float x : {-50.f, 680.f})
	{
		ctx.verts = {point(x, 100), point(x + 5, 200), point(x + 10, 100)};
		assert(!normal.mayBeVisible(strip()));
		assert(wide.mayBeVisible(strip()));
	}
	for (float y : {-20.f, 490.f})
	{
		ctx.verts = {point(30, y), point(10, y + 1), point(200, y + 1)};
		assert(!normal.mayBeVisible(strip()));
	}
	// No vertex is inside, but the triangle covers the screen.
	ctx.verts = {point(-1000, -500), point(1640, -500), point(320, 1500)};
	assert(normal.mayBeVisible(strip()));
	for (float x : {640.f, std::nextafter(640.f, 700.f), 641.f, -0.001f})
	{
		const float far = x < 0 ? -100.f : 800.f;
		ctx.verts = {point(far, 20), point(far, 230), point(x, 100)};
		assert(normal.mayBeVisible(strip()));
	}
	// Reflect both axes and translate: source rectangle [-240,400] x [-360,120].
	auto reflected = m;
	reflected[0][0] *= -1;
	reflected[1][1] *= -1;
	reflected[3] = {0.25f, -0.5f, 0, 1};
	const StripVisibility flipped(ctx, reflected, screen);
	ctx.verts = {point(420, 10), point(500, 60), point(450, 100)};
	assert(!flipped.mayBeVisible(strip()));
	ctx.verts[2] = point(-210, -320);
	assert(flipped.mayBeVisible(strip()));
}

static void checkTexture()
{
	rend_context ctx{};
	ctx.isRTT = ctx.draw.independent = true;
	ctx.idx = {0, 1, 2};
	for (int width : {8, 64, 256, 1024})
	{
		const int height = width * 2 > 1024 ? 512 : width * 2;
		ctx.draw.viewport = {width, height};
		const auto m = TransformMatrix(ctx, width * 2, height * 2).GetNormalMatrix();
		const StripVisibility view(ctx, m, screen);
		const float x = float(width), y = float(height);
		ctx.verts = {point(x + 4, 1), point(x + 8, 4), point(x + 8, 1)};
		assert(!view.mayBeVisible(strip()));
		ctx.verts[0].x = x;
		assert(view.mayBeVisible(strip()));
		ctx.verts = {point(1, y + 4), point(4, y + 4), point(2, y + 8)};
		assert(!view.mayBeVisible(strip()));
		ctx.verts[0].y = y - 1;
		assert(view.mayBeVisible(strip()));
	}
}

static void checkIndices()
{
	rend_context ctx{};
	ctx.idx = {65535}; // outside the submitted range
	ctx.verts = {point(-30, 0), point(-25, 50), point(-20, 0),
			point(650, 0), point(660, 50), point(670, 0)};
	auto& list = ctx.global_param_op;
	list = {strip(), strip(3)};
	list[0].isp.CullMode = 2;
	list[1].isp.CullMode = 3;
	makePrimRestartIndex(list, 0, 2, true, ctx);
	ctx.idx.push_back(65535);
	const std::vector<u32> original{65535, 0, 1, 2, restart, 3, 3, 4, 5, 65535};
	assert(ctx.idx == original && list[0].first == 1 && list[0].count == 8 && list[1].count == 0);
	const StripVisibility view(ctx, matrix(), screen);
	assert(!view.mayBeVisible(list[0])); // Independent runs on opposite sides.
	assert(ctx.idx == original);
	ctx.verts[5].x = 320;
	assert(view.mayBeVisible(list[0])); // Must keep both runs.
	ctx.verts[5].x = 670;
	ctx.idx[4] = 2;
	assert(view.mayBeVisible(list[0])); // Without restart the sides can't be tested separately.
	ctx.idx[4] = 65535;
	assert(view.mayBeVisible(list[0])); // Not a u32 restart.
	ctx.idx[4] = restart;
	assert(view.mayBeVisible(strip(1, 9)));
	assert(view.mayBeVisible(strip(1, 10)));
	assert(view.mayBeVisible(strip(restart - 1, 4)));
	assert(view.mayBeVisible(strip(1, restart)));
	assert(view.mayBeVisible(strip(1, 2)));
	ctx.idx = {restart, 0, 1, 2, restart, restart, 3, 4, 5, restart};
	assert(!view.mayBeVisible(strip(0, 10)));
	ctx.verts[0].x = 320;
	assert(view.mayBeVisible(strip(0, 10)));
}

static void checkFallbacks()
{
	rend_context ctx{};
	ctx.idx = {0, 1, 2};
	ctx.verts = {point(700, 0), point(750, 30), point(690, 90)};
	const auto m = matrix();
	auto keep = [&](StripVisibility::Target target) {
		return StripVisibility(ctx, m, target).mayBeVisible(strip());
	};
	assert(keep({RenderType::OpenGL_OIT, true, true, true, false}));
	assert(keep({RenderType::OpenGL, false, true, true, false}));
	assert(keep({RenderType::OpenGL, true, false, true, false}));
	assert(keep({RenderType::OpenGL, true, true, false, false}));
	assert(keep({RenderType::OpenGL, true, true, true, true}));
	ctx.isRTT = true;
	assert(keep(screen));
	ctx.isRTT = false;
	PolyParam n2 = strip();
	n2.projMatrix = 0;
	const StripVisibility view(ctx, m, screen);
	assert(view.mayBeVisible(n2));
	const float inf = std::numeric_limits<float>::infinity();
	const float nan = std::numeric_limits<float>::quiet_NaN();
	for (float f : {nan, inf, -inf, 0x1p80f})
	{
		for (Vertex v : {point(f, 80), point(680, f), point(680, 80, f)})
		{
			ctx.verts[2] = v;
			assert(view.mayBeVisible(strip()));
		}
	}
	for (float z : {-1.f, -0.f, 0.f, std::numeric_limits<float>::denorm_min(), 0x1p-41f, 0x1p41f})
	{
		ctx.verts[2] = point(680, 80, z);
		assert(view.mayBeVisible(strip()));
	}
	ctx.verts[2] = point(680, 80);
	for (int col = 0; col < 4; ++col)
		for (int row = 0; row < 4; ++row)
		{
			const float invalid = col == 3 && row < 2 ? 100.f : (col == row ? 0.f : 0.01f);
			for (float f : {nan, inf, invalid})
			{
				auto bad = m;
				bad[col][row] = f;
				assert(StripVisibility(ctx, bad, screen).mayBeVisible(strip()));
			}
		}
	auto bad = m;
	bad[2][2] = -1;
	assert(StripVisibility(ctx, bad, screen).mayBeVisible(strip()));
}

// Independently check triangles against homogeneous clip planes after executing
// the ES3 position expressions (including fused multiply-add and reciprocal).
static void checkClipSpace(const glm::mat4& m, const Vertex *triangle)
{
	for (int mode = 0; mode < 3; ++mode)
	{
		glm::vec4 clip[3];
		for (int i = 0; i < 3; ++i)
		{
			const Vertex& v = triangle[i];
			auto& p = clip[i];
			p = m * glm::vec4(v.x, v.y, v.z, 1);
			const float d = p.z;
			if (mode == 0)
				p.w = 1;
			else if (mode == 1)
				p /= d;
			else
			{
				p.x = std::fma(v.x, m[0][0], m[3][0]);
				p.y = std::fma(v.y, m[1][1], m[3][1]);
				p *= 1.f / d;
			}
			p.z = mode == 0 ? 0 : p.w;
			assert(p.w > 0 && std::isfinite(p.w) && std::isfinite(p.x) && std::isfinite(p.y));
		}
		bool outside = false;
		for (int axis : {0, 1})
			for (float sign : {-1.f, 1.f})
				outside |= std::all_of(clip, clip + 3, [&](const glm::vec4& p) {
					return sign * p[axis] > 1.001f * p.w;
				});
		assert(outside);
	}
}

static void checkRandom()
{
	std::mt19937 rng(12345);
	auto randf = [&](float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
	rend_context ctx{};
	ctx.idx = {0, 1, 2, restart, 3, 4, 5};
	ctx.verts.resize(6);
	unsigned culled = 0;
	for (int i = 0; i < 20000; ++i)
	{
		glm::mat4 m(1);
		for (int axis : {0, 1})
		{
			m[axis][axis] = std::ldexp(randf(0.5f, 1.f), int(rng() % 17) - 15) * (rng() & 1 ? 1 : -1);
			m[3][axis] = randf(-2, 2);
		}
		m[2][2] = std::ldexp(randf(0.5f, 1.f), int(rng() % 32) - 15);
		for (int j = 0; j < 6; ++j)
		{
			float q[2] = {randf(-3, 3), randf(-3, 3)};
			// Mix crossings, points straddling a clip edge, and clear rejects.
			if (i % 3 != 0)
				q[(i + j / 3) % 2] = (i & 2 ? 1 : -1) * (i % 3 == 1 ? randf(.995f, 1.01f) : randf(1.01f, 4));
			ctx.verts[j] = point((q[0] - m[3][0]) / m[0][0], (q[1] - m[3][1]) / m[1][1],
					std::ldexp(1.f, int(rng() % 81) - 40));
		}
		if (!StripVisibility(ctx, m, screen).mayBeVisible(strip(0, 7)))
		{
			++culled;
			checkClipSpace(m, ctx.verts.data());
			checkClipSpace(m, ctx.verts.data() + 3);
		}
	}
	assert(culled >= 6000 && culled < 15000);
	std::printf("PASS: screen, bounds, restart, fallbacks; %u/20000 synthetic draws culled\n", culled);
}

int main()
{
	checkScreen();
	checkTexture();
	checkIndices();
	checkFallbacks();
	checkRandom();
}
#endif

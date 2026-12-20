// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "hw/pvr/ta_ctx.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace gles {

// For gles/gldraw.cpp::DrawList only. Borrow the scene whose buffers were
// uploaded, with ShaderUniforms.ndcMat, for one list. drawSorted uses other
// ranges. A GPU-only RTT uses the same vertex shader with its own captured
// viewport. Never infer that viewport from the current screen dimensions.
class StripVisibility
{
public:
	struct Target {
		RenderType renderer;
		bool dreamcast;
		bool gles3;
		bool fixedRestart32; // GL_UNSIGNED_INT + GL_PRIMITIVE_RESTART_FIXED_INDEX
		bool emulateFramebuffer;
	};

	StripVisibility(const rend_context& scene, const glm::mat4& m, Target target) noexcept
	{
#if defined(__FAST_MATH__) || (defined(__FINITE_MATH_ONLY__) && __FINITE_MATH_ONLY__) || defined(_M_FP_FAST)
		return; // The ordered comparisons below must reject NaNs and infinities.
#endif
		if (target.renderer != RenderType::OpenGL || !target.dreamcast || !target.gles3
				|| !target.fixedRestart32 || target.emulateFramebuffer
				|| (scene.isRTT && !scene.draw.independent))
			return;

		// CalcMatrices: diagonal scale, XY translation, input and output w=1.
		// Reject any coupling, including an unexpected depth offset or projection.
		if (m[0][1] != 0 || m[0][2] != 0 || m[0][3] != 0
				|| m[1][0] != 0 || m[1][2] != 0 || m[1][3] != 0
				|| m[2][0] != 0 || m[2][1] != 0 || m[2][3] != 0
				|| m[3][2] != 0 || m[3][3] != 1
				|| !(m[2][2] >= 0x1p-16f && m[2][2] <= 0x1p16f))
			return;
		if (x.init(m[0][0], m[3][0]) && y.init(m[1][1], m[3][1]))
			ctx = &scene;
	}

	// Positive or uncertain: submit the entire original draw, in place.
	[[nodiscard]] bool mayBeVisible(const PolyParam& strip) const noexcept
	{
		if (!ctx || strip.isNaomi2() || strip.count < 3
				|| u64(strip.first) + strip.count > ctx->idx.size())
			return true;

		const u32 *index = ctx->idx.data() + strip.first;
		const u32 *end = index + strip.count;
		unsigned common = 15;
		for (; index != end; ++index)
		{
			if (*index == std::numeric_limits<u32>::max())
			{
				// Every preceding run still had a common outside plane.
				common = 15;
				continue;
			}
			if (*index >= ctx->verts.size())
				return true;
			const Vertex& v = ctx->verts[*index];
			common &= (v.x < x.lo) | ((v.x > x.hi) << 1)
					| ((v.y < y.lo) << 2) | ((v.y > y.hi) << 3);
			if (common == 0) // Usually the first vertex. No depth check or tail scan.
				return true;

			// VertexShaderSource emits (X,Y,0,1) or, with DIV_POS_Z,
			// (X/d,Y/d,1/d,1/d), d = m[2][2]*z. Require positive, normal d
			// in [2^-56,2^56] for both. |X|,|Y| < 2^22 before division,
			// so even the divided coordinates cannot overflow highp.
			if (!(std::abs(v.x) <= 0x1p20f && std::abs(v.y) <= 0x1p20f
					&& v.z >= 0x1p-40f && v.z <= 0x1p40f))
				return true;
		}
		// Each triangle lies entirely in one open clip half-space of its run.
		return false;
	}

private:
	struct Axis {
		float lo = 0, hi = 0;

		bool init(float scale, float offset) noexcept
		{
			if (!(std::abs(scale) >= 0x1p-16f && std::abs(scale) <= 2 && std::abs(offset) <= 2))
				return false;
			// Invert an expanded clip interval once, handling either sign.
			// For |scale*p+offset| <= 2, |scale*p| <= 4. In units of 2^-23
			// in NDC, rounding the inverse costs < 4, highp mul/add < 8,
			// and dividing XY and W by the same d (2.5 ULP each) < 32.
			// Beyond that range |offset| <= 2 bounds relative cancellation.
			constexpr double limit = 1.0 + 0x1p-8;
			const float a = float((-limit - offset) / scale);
			const float b = float((limit - offset) / scale);
			lo = std::min(a, b);
			hi = std::max(a, b);
			return true;
		}
	};

	const rend_context *ctx = nullptr;
	Axis x, y;
};

} // namespace gles

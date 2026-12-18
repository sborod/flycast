// SPDX-License-Identifier: GPL-2.0-or-later
#include <gtest/gtest.h>
#ifdef USE_OPENGL
#include "rend/gles/strip_batch.h"

namespace {
class StripBatchTest : public testing::Test
{
protected:
	rend_context ctx{};
	glm::mat4 matrix{1.f};

	void SetUp() override
	{
		// Visible region: [0, 200] on both axes.
		matrix[0][0] = matrix[1][1] = 0.01f;
		matrix[3][0] = matrix[3][1] = -1.f;
		ctx.render_passes.emplace_back();
	}

	void triangle(float x, u32 state)
	{
		auto& p = ctx.global_param_op.emplace_back();
		p.init();
		p.tsp.full = state;
		p.first = ctx.idx.size();
		p.count = 3;
		for (int i = 0; i < 3; i++)
		{
			ctx.idx.push_back(ctx.verts.size());
			Vertex& v = ctx.verts.emplace_back();
			v.x = x + (i == 1 ? 10 : 0);
			v.y = i == 2 ? 10 : 0;
			v.z = 1;
		}
		ctx.render_passes.back().op_count++;
	}
};

TEST_F(StripBatchTest, ReordersOnlyDisjointDraws)
{
	triangle(10, 0);
	triangle(60, 1);
	triangle(30, 0); // May cross the second draw.
	triangle(65, 0); // Must stay after the second draw.
	gles::groupCourtDraws(ctx, matrix);
	EXPECT_EQ((std::vector<u32>{0, 1, 2, ~0u, 6, 7, 8, 3, 4, 5, 9, 10, 11}), ctx.idx);
	EXPECT_EQ(7u, ctx.global_param_op[0].count);
	EXPECT_EQ(7u, ctx.global_param_op[1].first);
	EXPECT_EQ(0u, ctx.global_param_op[2].count);
	EXPECT_EQ(10u, ctx.global_param_op[3].first);
}

TEST_F(StripBatchTest, ClipsConservativelyAndRespectsPassBoundaries)
{
	triangle(-20, 0);
	triangle(-11, 0); // Within the two-pixel margin.
	ctx.render_passes.push_back(ctx.render_passes.back());
	triangle(30, 0);
	triangle(220, 0);
	gles::groupCourtDraws(ctx, matrix);
	EXPECT_EQ((std::vector<u32>{3, 4, 5, 6, 7, 8}), ctx.idx);
	EXPECT_EQ(0u, ctx.global_param_op[0].count);
	EXPECT_EQ(3u, ctx.global_param_op[1].count);
	EXPECT_EQ(3u, ctx.global_param_op[2].count);
	EXPECT_EQ(0u, ctx.global_param_op[3].count);
}

TEST_F(StripBatchTest, SkipsRenderTargetsAndSortedTriangles)
{
	triangle(300, 0);
	ctx.isRTT = true;
	gles::groupCourtDraws(ctx, matrix);
	EXPECT_EQ(3u, ctx.global_param_op[0].count);
	ctx.isRTT = false;
	ctx.sortedTriangles.emplace_back();
	gles::groupCourtDraws(ctx, matrix);
	EXPECT_EQ(3u, ctx.global_param_op[0].count);
	EXPECT_EQ((std::vector<u32>{0, 1, 2}), ctx.idx);
}
} // namespace
#endif

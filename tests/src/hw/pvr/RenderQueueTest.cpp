// SPDX-License-Identifier: GPL-2.0-or-later
#include "hw/pvr/Renderer_if.h"
#include "cfg/option.h"
#include <gtest/gtest.h>
#include <chrono>
#include <future>

extern u32 fskip;

namespace {
TA_context *recycling;
TA_context *replacement;

class RenderQueueTest : public testing::Test
{
	const int skip = config::SkipFrame;
	const int autoSkip = config::AutoSkipFrame;
	const bool threaded = config::ThreadedRendering;
	const bool enabled = rend_is_enabled();
	const u32 frames = FrameCount;
	const u32 skipped = fskip;

	void SetUp() override
	{
		config::SkipFrame = 0;
		config::AutoSkipFrame = 0;
		config::ThreadedRendering = true;
		rend_enable_renderer(true);
	}

	void TearDown() override
	{
		recycling = replacement = nullptr;
		if (TA_context *ctx = DequeueRender())
			FinishRender(ctx);
		rend_allow_rollback();
		tactx_Term();
		FrameCount = frames;
		fskip = skipped;
		rend_enable_renderer(enabled);
		config::ThreadedRendering = threaded;
		config::AutoSkipFrame = autoSkip;
		config::SkipFrame = skip;
	}
};

TEST_F(RenderQueueTest, CompletionBelongsToOneFrame)
{
	auto *first = tactx_Alloc();
	ASSERT_TRUE(QueueRender(first));
	// Submit B after A leaves the slot, while A is still being recycled.
	recycling = first;
	replacement = tactx_Alloc();
	FinishRender(first);
	ASSERT_EQ(replacement, DequeueRender());

	// A stale completion from A used to wake C and drop it while B was busy.
	auto *third = tactx_Alloc();
	std::promise<void> started;
	auto queued = std::async(std::launch::async, [&] {
		started.set_value();
		return QueueRender(third);
	});
	started.get_future().wait();
	EXPECT_EQ(std::future_status::timeout, queued.wait_for(std::chrono::milliseconds(100)));
	FinishRender(replacement);
	EXPECT_TRUE(queued.get());
	EXPECT_EQ(third, DequeueRender());
}

TEST_F(RenderQueueTest, CancelBusyQueueAndResume)
{
	auto *first = tactx_Alloc();
	ASSERT_TRUE(QueueRender(first));
	FinishRender(nullptr);
	EXPECT_FALSE(QueueRender(tactx_Alloc()));
	EXPECT_EQ(first, DequeueRender());
	FinishRender(first);
	EXPECT_TRUE(QueueRender(tactx_Alloc()));
}

TEST_F(RenderQueueTest, AllowConfiguredDrop)
{
	config::AutoSkipFrame = 2;
	auto *first = tactx_Alloc();
	ASSERT_TRUE(QueueRender(first));
	EXPECT_FALSE(QueueRender(tactx_Alloc()));
	EXPECT_EQ(first, DequeueRender());
}
} // namespace

void onRenderContextRecycle(TA_context *ctx)
{
	if (ctx == recycling)
	{
		recycling = nullptr;
		EXPECT_TRUE(QueueRender(replacement));
	}
}

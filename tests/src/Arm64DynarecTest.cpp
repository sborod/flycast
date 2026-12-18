// SPDX-License-Identifier: GPL-2.0-or-later
#include "types.h"
#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_ARM64 && defined(__linux__)
#include <gtest/gtest.h>
#include <array>
#include <cmath>
#include <csignal>
#include <random>
#include "emulator.h"
#include "hw/sh4/dyna/ngen.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/modules/mmu.h"
#include "oslib/oslib.h"

#define SHIL_MODE 2
#include "hw/sh4/dyna/shil_canonical.h"

namespace {
class Arm64DynarecTest : public testing::Test
{
protected:
	static constexpr u32 pc = 0x8c020000;
	static inline struct sigaction oldSegv{}, oldPipe{};
	static void SetUpTestSuite()
	{
		sigaction(SIGSEGV, nullptr, &oldSegv);
		sigaction(SIGPIPE, nullptr, &oldPipe);
		os_InstallFaultHandler();
		ASSERT_TRUE(addrspace::reserve());
		emu.init();
		mem_map_default();
	}

	static void TearDownTestSuite()
	{
		os_UninstallFaultHandler();
		sigaction(SIGSEGV, &oldSegv, nullptr);
		sigaction(SIGPIPE, &oldPipe, nullptr);
	}

	void SetUp() override
	{
		emu.dc_reset(true);
		ASSERT_EQ(emu.getSh4Executor(), Sh4Recompiler::Instance);
		Sh4cntx.fpscr.full = 0;
	}

	void TearDown() override
	{
		Sh4cntx.fpscr.full = 0;
		Sh4cntx.restoreHostRoundingMode();
		emu.dc_reset(true);
	}

	void load(std::initializer_list<u16> program)
	{
		u32 addr = pc;
		for (u16 op : program)
		{
			addrspace::write16(addr, op);
			addr += 2;
		}
		// Idle after the test program until the scheduler stops the CPU.
		addrspace::write16(addr, 0xaffe); // bra .
		addrspace::write16(addr + 2, 0x0009); // nop
	}

	void execute()
	{
		int timer = sh4_sched_register(0, [](int, int, int, void *) {
			emu.getSh4Executor()->Stop();
			return 0;
		});
		sh4_sched_request(timer, SH4_TIMESLICE);
		Sh4cntx.pc = pc;
		Sh4cntx.cycle_counter = SH4_TIMESLICE;
		emu.getSh4Executor()->Start();
		emu.getSh4Executor()->Run();
		sh4_sched_unregister(timer);
	}
};

TEST_F(Arm64DynarecTest, VectorProducts)
{
	load({0xf1ed, 0xf9fd, 0xffed}); // fipr FV4,FV0; ftrv XMTRX,FV8; fipr FV12,FV12
	using Vec = std::array<float, 4>;
	auto check = [&](const Vec& a, const Vec& b) {
		auto& ctx = Sh4cntx;
		std::copy(a.begin(), a.end(), ctx.fr);
		std::copy(b.begin(), b.end(), ctx.fr + 4);
		std::copy(a.begin(), a.end(), ctx.fr + 8);
		std::copy(b.begin(), b.end(), ctx.fr + 12);
		for (int col = 0; col < 4; col++)
			for (int row = 0; row < 4; row++)
				ctx.xf[col * 4 + row] = b[(col + row) % 4];
		ctx.restoreHostRoundingMode();
		float dot = shil_opcl_fipr::f1::impl(a.data(), b.data());
		float square = shil_opcl_fipr::f1::impl(b.data(), b.data());
		Vec result;
		shil_opcl_ftrv::f1::impl(result.data(), a.data(), ctx.xf);
		execute();
		auto bits = [](float value) {
			u32 word;
			memcpy(&word, &value, sizeof(word));
			return word;
		};
		EXPECT_EQ(bits(dot), bits(ctx.fr[3]));
		EXPECT_EQ(bits(square), bits(ctx.fr[15]));
		for (int lane = 0; lane < 4; lane++)
			EXPECT_EQ(bits(result[lane]), bits(ctx.fr[8 + lane])) << "lane " << lane;
	};
	std::mt19937 rng(42);
	for (unsigned mode : {0u, 1u, 0x40000u, 0x40001u})
	{
		SCOPED_TRACE(mode);
		Sh4cntx.fpscr.full = mode;
		check({4096, 1, -4096, 0}, {4096, 1, 4096, 0});
		EXPECT_EQ(1.f, Sh4cntx.fr[3]);
		check({1e20f, -1e20f, 0, 0}, {1e20f, 1e20f, 0, 0});
		EXPECT_EQ(0.f, Sh4cntx.fr[3]);
		check({-0.f, 0.f, INFINITY, NAN}, {1, -1, 0, 1});
#ifdef STRICT_MODE
		u32 nan;
		memcpy(&nan, &Sh4cntx.fr[3], sizeof(nan));
		EXPECT_EQ(0x7fbfffffu, nan);
#endif
		for (int i = 0; i < 256; i++)
		{
			SCOPED_TRACE(i);
			Vec a, b;
			for (Vec *v : {&a, &b})
				for (float& x : *v)
				{
					u32 bits = rng();
					memcpy(&x, &bits, sizeof(x));
				}
			check(a, b);
		}
	}
}

TEST_F(Arm64DynarecTest, DelayedBranchRelink)
{
	// The delay slot clears T even when the branch was taken.
	load({0x8800, 0x8d01, 0x0008, 0xe101, 0x0009}); // cmp/eq #0,r0; bt/s end; clrt; mov #1,r1; nop
	for (int pass = 0; pass < 3; pass++)
	{
		SCOPED_TRACE(pass);
		for (u32 value : {0u, 1u})
		{
			Sh4cntx.r[0] = value;
			Sh4cntx.r[1] = 0;
			execute();
			EXPECT_EQ(value, Sh4cntx.r[1]);
			EXPECT_EQ(0u, Sh4cntx.sr.T);
		}
		auto block = bm_GetBlock(pc);
		ASSERT_TRUE(block);
		ASSERT_NE(nullptr, block->pBranchBlock);
		ASSERT_NE(nullptr, block->pNextBlock);
		if (pass == 1)
		{
			// A discard while stopped deliberately restores the dispatcher
			// instead of the link stub. Simulate invalidation while running.
			emu.getSh4Executor()->Start();
			bm_DiscardBlock(block->pBranchBlock);
			emu.getSh4Executor()->Stop();
			EXPECT_EQ(nullptr, block->pBranchBlock);
		}
	}
}

TEST_F(Arm64DynarecTest, StoreQueueAndMmio)
{
	if (!addrspace::virtmemEnabled())
		GTEST_SKIP() << "Fast memory is unavailable";
	load({0x2102, 0x6322}); // mov.l r0,@r1; mov.l @r2,r3
	Sh4cntx.r[0] = 0x1234abcd;
	Sh4cntx.r[1] = 0xe0000028;
	Sh4cntx.r[2] = 0xa05f8000; // PVR ID
	execute();
	EXPECT_EQ(0, memcmp(Sh4cntx.sq_buffer[1].data + 8, &Sh4cntx.r[0], 4));
	EXPECT_EQ(addrspace::read32(Sh4cntx.r[2]), Sh4cntx.r[3]);
	// The rewritten SQ stub must also handle an ordinary store.
	Sh4cntx.r[1] = Sh4cntx.r[2] = 0x8c100000;
	Sh4cntx.r[0] = 0xdeadbeef;
	execute();
	EXPECT_EQ(Sh4cntx.r[0], Sh4cntx.r[3]);
	auto block = bm_GetBlock(pc);
	ASSERT_TRUE(block);
	host_context_t fault{};
	fault.pc = (uintptr_t)CC_RW2RX(block->code); // scheduler load, not a fast access
	EXPECT_FALSE(sh4Dynarec->rewrite(fault, nullptr));
}

TEST_F(Arm64DynarecTest, NarrowMmioStores)
{
	// Each store needs a zero extension before the handler call. Check
	// the adjacent signed loads both on the first fault and after rewriting.
	load({0x2100, 0x6310, 0x2201, 0x6421});
	Sh4cntx.r[1] = 0xffc80020; // RTC_RSECAR
	Sh4cntx.r[2] = 0xffc8001c; // RTC_RYRCNT
	for (u32 value : {0xabcd8081u, 0xffff1234u})
	{
		Sh4cntx.r[0] = value;
		execute();
		EXPECT_EQ((u32)(s8)value, Sh4cntx.r[3]);
		EXPECT_EQ((u32)(s16)value, Sh4cntx.r[4]);
	}
}

TEST_F(Arm64DynarecTest, TranslatedAccess)
{
	CCN_MMUCR.AT = 1;
	mmuOn = true;
	MMU_reset();
	emu.getSh4Executor()->ResetCache();
	ASSERT_TRUE(mmu_enabled());
	UTLB[0].Address.VPN = 0x02000000 >> 10;
	UTLB[0].Data.SZ0 = 1;
	UTLB[0].Data.V = UTLB[0].Data.D = 1;
	UTLB[0].Data.PR = 3;
	UTLB[0].Data.PPN = 0x0c100000 >> 10;
	UTLB_Sync(0);
	load({0x2102, 0x6212}); // mov.l r0,@r1; mov.l @r1,r2
	Sh4cntx.r[1] = 0x02000040;
	for (u32 value : {0x12345678u, 0xabcdef01u})
	{
		Sh4cntx.r[0] = value;
		execute();
		EXPECT_EQ(value, addrspace::read32(0x0c100040));
		EXPECT_EQ(value, Sh4cntx.r[2]);
	}
}
} // namespace
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
#include "types.h"
#if FEAT_SHREC == DYNAREC_JIT && HOST_CPU == CPU_ARM64 && defined(__linux__)
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <memory>
#include <random>
#include <utility>
#include <vector>
#include "emulator.h"
#include "hw/sh4/dyna/ngen.h"
#include "hw/sh4/sh4_interrupts.h"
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

TEST_F(Arm64DynarecTest, FloatingLoadRewrite)
{
	// FMOV.S @R1,FR2; FMOV.S FR2,@R3; MOV.L @R3,R4
	load({0xf218, 0xf32a, 0x6432});
	constexpr u32 ram = 0x8c100000;
	constexpr u32 pvrId = 0xa05f8000;
	Sh4cntx.r[3] = ram + 16;
	for (u32 addr : {ram, pvrId, pvrId, ram})
	{
		addrspace::write32(ram, 0x7f9abcde);
		Sh4cntx.r[1] = addr;
		Sh4cntx.r[4] = 0;
		const u32 expected = addrspace::read32(addr);
		execute();
		u32 bits;
		memcpy(&bits, &Sh4cntx.fr[2], sizeof(bits));
		EXPECT_EQ(expected, bits);
		EXPECT_EQ(expected, Sh4cntx.r[4]);
		EXPECT_EQ(expected, addrspace::read32(Sh4cntx.r[3]));
	}
}

TEST_F(Arm64DynarecTest, DynamicCallAndReturn)
{
	// JSR @R4; ADD #-1,R0; BRA end; ADD #-8,R1; RTS; ADD #1,R2; end:
	load({0x440b, 0x70ff, 0xa002, 0x71f8, 0x000b, 0x7201});
	for (u32 x : {0u, 42u, 0xffffffffu, 0x80000000u})
	{
		Sh4cntx.r[0] = Sh4cntx.r[1] = Sh4cntx.r[2] = x;
		Sh4cntx.r[4] = pc + 8;
		execute();
		EXPECT_EQ(x - 1, Sh4cntx.r[0]);
		EXPECT_EQ(x - 8, Sh4cntx.r[1]);
		EXPECT_EQ(x + 1, Sh4cntx.r[2]);
		EXPECT_EQ(pc + 4, Sh4cntx.pr);
	}
}

TEST_F(Arm64DynarecTest, AliasedLoadRewrite)
{
	load({0x6112, 0x6213}); // MOV.L @R1,R1; MOV R1,R2
	for (u32 addr : {0x8c100000u, 0xa05f8000u, 0xa05f8000u, 0x8c100000u})
	{
		addrspace::write32(0x8c100000, 0xdeadbeef);
		const u32 expected = addrspace::read32(addr);
		Sh4cntx.r[1] = addr;
		execute();
		EXPECT_EQ(expected, Sh4cntx.r[1]);
		EXPECT_EQ(expected, Sh4cntx.r[2]);
	}
}

TEST_F(Arm64DynarecTest, ReadAddressesAcrossRewrite)
{
	// MOV.L @R1,R0; MOV.L @R2,R3; MOV.L @R4+,R5; MOV.L @(4,R6),R7.
	// Alternate between several live source registers and a computed address.
	load({0x6012, 0x6322, 0x6546, 0x5761});
	constexpr u32 ram = 0x8c100000;
	constexpr u32 id = 0xa05f8000;
	constexpr u32 qacr = 0xff000038;
	addrspace::write32(ram, 0x1234fedc);
	addrspace::write32(ram + 4, 0xabcdef98);
	for (const auto& [a, b] : {std::pair{ram, ram + 4}, std::pair{id, qacr},
			std::pair{qacr, id}, std::pair{ram + 4, ram}})
	{
		const u32 x = addrspace::read32(a), y = addrspace::read32(b);
		Sh4cntx.r[1] = Sh4cntx.r[4] = a;
		Sh4cntx.r[2] = b;
		Sh4cntx.r[6] = b - 4;
		execute();
		EXPECT_EQ(a, Sh4cntx.r[1]);
		EXPECT_EQ(b, Sh4cntx.r[2]);
		EXPECT_EQ(x, Sh4cntx.r[0]);
		EXPECT_EQ(y, Sh4cntx.r[3]);
		EXPECT_EQ(a + 4, Sh4cntx.r[4]);
		EXPECT_EQ(x, Sh4cntx.r[5]);
		EXPECT_EQ(y, Sh4cntx.r[7]);
	}
}

TEST_F(Arm64DynarecTest, RelinkBothExits)
{
	// CMP/EQ #0,R0; BF target; MOV #1,R1; BRA end; NOP; target: MOV #2,R1
	load({0x8800, 0x8b02, 0xe101, 0xa001, 0x0009, 0xe102});
	for (int pass = 0; pass < 4; ++pass)
	{
		for (u32 value : {0u, 1u, 0u, 1u})
		{
			Sh4cntx.r[0] = value;
			Sh4cntx.r[1] = 0;
			execute();
			EXPECT_EQ(1u + value, Sh4cntx.r[1]);
		}
		auto block = bm_GetBlock(pc);
		ASSERT_TRUE(block);
		ASSERT_NE(nullptr, block->pNextBlock);
		ASSERT_NE(nullptr, block->pBranchBlock);
		emu.getSh4Executor()->Start();
		bm_DiscardBlock(pass % 2 ? block->pBranchBlock : block->pNextBlock);
		emu.getSh4Executor()->Stop();
	}
}

TEST_F(Arm64DynarecTest, FloatStoreQueueAndRam)
{
	load({0xf12a}); // FMOV.S FR2,@R1
	for (u32 addr : {0x8c100000u, 0xe0000028u, 0xe0000028u, 0x8c100000u})
	{
		const u32 bits = addr == 0x8c100000 ? 0x80000000u : 0x7f9abcdeu;
		Sh4cntx.r[1] = addr;
		memcpy(&Sh4cntx.fr[2], &bits, sizeof(bits));
		memset(Sh4cntx.sq_buffer, 0, sizeof(Sh4cntx.sq_buffer));
		addrspace::write32(0x8c100000, 42);
		execute();
		if (addr == 0x8c100000)
			EXPECT_EQ(bits, addrspace::read32(addr));
		else
			EXPECT_EQ(0, memcmp(Sh4cntx.sq_buffer[1].data + 8, &bits, sizeof(bits)));
	}
}

#ifdef LIBRETRO_FRAME_CLOCK
// Run through the requested tick and preserve the balance on yield.
void runToYield(int ticks, void (*onFirst)() = nullptr)
{
	struct Probe { int calls; void (*first)(); } probe{0, onFirst};
	sh4_sched_set_budget(ticks * SH4_TIMESLICE);
	const int timer = sh4_sched_register(ticks, [](int target, int, int, void *arg) {
		auto& p = *static_cast<Probe *>(arg);
		if (++p.calls == 1 && p.first)
			p.first();
		if (p.calls < target)
			return SH4_TIMESLICE;
		sh4_sched_yield();
		return 0;
	}, &probe);
	sh4_sched_request(timer, 1);
	emu.getSh4Executor()->Start();
	emu.getSh4Executor()->Run();
	sh4_sched_unregister(timer);
	sh4_sched_set_budget(0); // Clear the yield request for subsequent tests.
	EXPECT_EQ(ticks, probe.calls);
	EXPECT_EQ(0u, Sh4cntx.CpuRunning);
}

TEST_F(Arm64DynarecTest, CounterSignReturnAndYield)
{
	load({0x7801, 0xaffd, 0x0009}); // add #1,r8; bra pc; nop
	int cost = 0;
	for (int initial : {-SH4_TIMESLICE - 1, -1, 0, 1, SH4_TIMESLICE})
	{
		SCOPED_TRACE(initial);
		Sh4cntx.pc = pc;
		Sh4cntx.r[8] = 0;
		Sh4cntx.cycle_counter = initial;
		runToYield(1);
		auto block = bm_GetBlock(pc);
		ASSERT_TRUE(block);
		cost = block->guest_cycles;
		ASSERT_GT(cost, 0);
		const int runs = initial < 0 ? 0 : initial / cost + 1; // Zero still runs the block.
		EXPECT_EQ(pc, Sh4cntx.pc);
		EXPECT_EQ(static_cast<u32>(runs), Sh4cntx.r[8]);
		EXPECT_EQ(initial + SH4_TIMESLICE - runs * cost, Sh4cntx.cycle_counter);
	}

	// A returning scheduler can replace the balance before the first subtraction.
	constexpr int replacement = 13;
	Sh4cntx.pc = pc;
	Sh4cntx.r[8] = 0;
	Sh4cntx.cycle_counter = -1;
	runToYield(2, [] { Sh4cntx.cycle_counter = replacement; });
	const int runs = replacement / cost + 1;
	EXPECT_EQ(static_cast<u32>(runs), Sh4cntx.r[8]);
	EXPECT_EQ(replacement + SH4_TIMESLICE - runs * cost, Sh4cntx.cycle_counter);
}

TEST_F(Arm64DynarecTest, InterruptAndYield)
{
	load({0x7801, 0xaffd, 0x0009});
	const u32 vector = pc + 0x1600;
	addrspace::write16(vector, 0x7901); // add #1,r9
	addrspace::write16(vector + 2, 0xaffd);
	addrspace::write16(vector + 4, 0x0009);
	for (int ticks : {1, 2})
	{
		SCOPED_TRACE(ticks);
		Sh4cntx.vbr = vector - 0x600;
		Sh4cntx.sr.BL = 0;
		Sh4cntx.sr.IMASK = 0;
		SRdecode();
		Sh4cntx.r[8] = Sh4cntx.r[9] = 0;
		Sh4cntx.pc = pc;
		Sh4cntx.cycle_counter = -3;
		runToYield(ticks, [] { SetInterruptPend(sh4_IRL_9); });
		ResetInterruptPend(sh4_IRL_9);
		EXPECT_EQ(pc, Sh4cntx.spc);
		EXPECT_EQ(vector, Sh4cntx.pc);
		if (ticks == 1)
		{
			// IRQ and yield coincide: resume at the vector with its full balance.
			EXPECT_EQ(0u, Sh4cntx.r[9]);
			EXPECT_EQ(SH4_TIMESLICE - 3, Sh4cntx.cycle_counter);
			runToYield(1);
		}
		auto handler = bm_GetBlock(vector);
		ASSERT_TRUE(handler);
		const int cost = handler->guest_cycles;
		ASSERT_GT(cost, 0);
		const int count = (SH4_TIMESLICE - 3) / cost + 1;
		EXPECT_EQ(0u, Sh4cntx.r[8]);
		EXPECT_EQ(static_cast<u32>(count), Sh4cntx.r[9]);
		EXPECT_EQ(2 * SH4_TIMESLICE - 3 - count * cost, Sh4cntx.cycle_counter);
	}
}
#endif

constexpr u32 tbnzW1Sign = 0x37f80001u; // TBNZ w1, #31, .

TEST_F(Arm64DynarecTest, SchedulerBranchRange)
{
	load({0x7801, 0xaffd, 0x0009});
	shil_opcode add{};
	add.op = shop_add;
	add.rd = add.rs1 = reg_r8;
	add.rs2 = 1u;
	for (u32 words : {10u, 8191u, 8192u, 8194u})
	{
		SCOPED_TRACE(words);
		std::unique_ptr<RuntimeBlockInfo> pending(sh4Dynarec->allocateBlock());
		auto *block = pending.get();
		ASSERT_TRUE(block->Setup(pc, Sh4cntx.fpscr));
		// Test, SUB, STR, R8 load/store and four exit words span nine words.
		const u32 adds = words - 9;
		block->oplist.assign(adds, add);
		block->BlockType = BET_StaticJump;
		block->BranchBlock = pc;
		block->guest_cycles = SH4_TIMESLICE / 2;
		emu.getSh4Executor()->Start();
		sh4Dynarec->compile(block, false, true);
		bm_AddBlock(pending.release());
		emu.getSh4Executor()->Stop();
		const auto code = reinterpret_cast<const u32 *>(block->code);
		const u32 full = block->host_code_size;
		ASSERT_EQ(words, block->relink_offset / 4 + 4 - 1);
		ASSERT_GT(block->host_opcodes, words + 1);
		ASSERT_LE(block->host_opcodes, full / 4);
		const u32 branch = words < 8192 ? tbnzW1Sign | (words << 5) : 0x14000000u | words;
		ASSERT_EQ(branch, code[1]);
		EXPECT_EQ(0x51000021u | (block->guest_cycles << 10), code[2]); // sub w1,w1,#cycles
		EXPECT_EQ(0xb9000381u, code[3] & 0xffc003ffu); // str w1,[x28,...]
		const u32 last = block->host_opcodes - 1;
		EXPECT_EQ(0x14000000u | ((2u - last) & 0x03ffffffu), code[last]); // b back to sub
#ifdef LIBRETRO_FRAME_CLOCK
		for (int initial : {0, -1, -SH4_TIMESLICE - 1})
		{
			Sh4cntx.pc = pc;
			Sh4cntx.r[8] = 0;
			Sh4cntx.cycle_counter = initial;
			const int ticks = initial == 0 ? 1 : 2;
			const int runs = initial == -1 ? 2 : 1;
			runToYield(ticks);
			EXPECT_EQ(runs * adds, Sh4cntx.r[8]);
			EXPECT_EQ(initial + ticks * SH4_TIMESLICE - runs * (SH4_TIMESLICE / 2), Sh4cntx.cycle_counter);
			EXPECT_EQ(pc, Sh4cntx.pc);
		}
#else
		Sh4cntx.r[8] = 0;
		execute();
		EXPECT_GE(Sh4cntx.r[8], 3 * adds);
#endif
		EXPECT_EQ(full, block->host_code_size);
		bm_DiscardBlock(block);
	}
}

TEST_F(Arm64DynarecTest, AllExitSlotsAndLiteralPool)
{
	const u32 address = pc + 0x24;
	addrspace::write16(address, 0x7801);
	addrspace::write16(address + 2, 0xaffd);
	addrspace::write16(address + 4, 0x0009);
	for (auto type : {BET_StaticJump, BET_StaticCall, BET_StaticIntr, BET_DynamicJump,
			BET_DynamicCall, BET_DynamicRet, BET_DynamicIntr, BET_Cond_0, BET_Cond_1})
	{
		SCOPED_TRACE(type);
		std::unique_ptr<RuntimeBlockInfo> pending(sh4Dynarec->allocateBlock());
		auto *block = pending.get();
		ASSERT_TRUE(block->Setup(address, Sh4cntx.fpscr));
		block->BlockType = type;
		block->BranchBlock = address + 6;
		block->NextBlock = address + 12;
		sh4Dynarec->compile(block, true, true); // Force CheckBlock's literals.
		bm_AddBlock(pending.release());
		const auto code = reinterpret_cast<const u32 *>(block->code);
		const u32 full = block->host_code_size;
		ASSERT_GT(full, block->host_opcodes * 4);
		ASSERT_LT(block->relink_offset / 4, block->host_opcodes);
		u32 test = 0;
		while (test < block->relink_offset / 4 && (code[test] & 0xfff8001fu) != tbnzW1Sign)
			++test;
		ASSERT_LT(test, block->relink_offset / 4);
		const u32 cold = test + ((code[test] >> 5) & 0x3fffu);
		ASSERT_GT(cold, block->relink_offset / 4);
		ASSERT_LT(cold, block->host_opcodes);
		const std::vector<u32> suffix(code + cold, code + full / 4);
		auto end = reinterpret_cast<u8 *>(CC_RW2RX(block->code)) + full;
		for (bool running : {true, false})
		{
			if (running)
				emu.getSh4Executor()->Start();
			const u32 size = block->relink_offset + block->Relink(); // As in rdv_LinkBlock.
			emu.getSh4Executor()->Stop();
			ASSERT_EQ(full, size);
			EXPECT_EQ(full, block->host_code_size);
			EXPECT_EQ(block, bm_GetBlock(end - 1).get());
			EXPECT_FALSE(block->containsCode(code + full / 4));
			EXPECT_TRUE(std::equal(suffix.begin(), suffix.end(), code + cold));
		}
		bm_DiscardBlock(block);
		EXPECT_EQ(block, bm_GetStaleBlock(end - 1).get());
	}
}

} // namespace
#endif

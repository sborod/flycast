// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../shell/libretro/timing/frame_clock.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdio>

using namespace std::chrono;
using Timeline = lr::FrameClock;
constexpr unsigned hz = 200000000;
constexpr unsigned vga = 3336375;
constexpr unsigned pal = 4000000;
constexpr unsigned boot = 3342993;
constexpr auto period = nanoseconds(5LL * vga);

int main()
{
	const Timeline::Time epoch{};
	// No sleeping in tests. Send requests faster than the target for an hour.
	for (const int calls : {60, 62, 64, 120})
	{
		Timeline clock(hz);
		auto now = epoch;
		for (int n = 0; n < 216000; ++n)
		{
			auto start = std::max(now, clock.begin(now, vga));
			assert(start == epoch + period * n);
			clock.finish(0, vga);
			now = start + nanoseconds(1000000000 / calls);
		}
	}

	// A frontend that falls behind cannot purchase an unbounded burst
	// later. Model both a slow renderer and the transition back to full speed.
	for (const unsigned cycles : {pal, vga, boot})
	{
		Timeline delayed(hz);
		auto now = epoch;
		auto field = nanoseconds(5LL * cycles);
		for (int step = 0; step < 1000; ++step)
		{
			auto start = delayed.begin(now, cycles);
			assert(start <= now && now - start < field);
			delayed.finish(0, cycles);
			now += field * 5 / 4;
		}
		auto first = std::max(now, delayed.begin(now, cycles));
		delayed.finish(0, cycles);
		auto second = delayed.begin(first, cycles);
		assert(first == now && second > first && second <= first + field);
		delayed.finish(0, cycles);
		assert(delayed.begin(second, cycles) == second + field);
	}

	// The phase follows actual cycle deltas, including scheduler quantization.
	Timeline mixed(hz);
	std::uint64_t total = 0;
	for (int i = 0; i < 10000; ++i)
	{
		unsigned field = (i / 9) % 2 ? pal : vga;
		auto granted = epoch + nanoseconds(5 * total);
		assert(mixed.begin(granted, field) == granted);
		unsigned delta = field + (i % 2 ? 1 : -1) * 112;
		mixed.finish(total, total + delta);
		total += delta;
	}

	Timeline clock(hz);
	assert(clock.begin(epoch, boot) == epoch);
	clock.finish(0, boot);
	clock.reset(); // unserialize: the first field is partial
	assert(clock.begin(epoch, vga) == epoch);
	clock.finish(123, 123 + vga / 2);
	auto half = epoch + nanoseconds(5 * (vga / 2));
	assert(clock.begin(epoch, pal) == half);
	clock.finish(0, pal);
	assert(clock.begin(half, vga) == half + milliseconds(20));
	clock.finish(0, vga);
	for (auto stall : {milliseconds(45), milliseconds(300), milliseconds(60000)})
	{
		auto resume = half + milliseconds(20) + period + stall;
		assert(clock.begin(resume, vga) == resume);
		clock.finish(0, vga);
		assert(clock.begin(resume, vga) == resume + period);
		clock.finish(1, 0);
	}
	// Integer carry matters when the guest frequency is not a divisor of 1 GHz.
	Timeline third(3);
	for (int i = 0; i != 3; ++i)
	{
		third.begin(epoch, 1);
		third.finish(0, 1);
	}
	assert(third.begin(epoch, 1) == epoch + seconds(1));
	std::puts("frame clock: rate ceiling, SPG transitions, pause, reset and phase passed");
}

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>

namespace lr {

// Only retro_run grants work. The core cannot make a late host faster, but
// it can prevent a burst of early calls from advancing guest time too fast.
// The deadline is the start of the next field, not a second render deadline.
class FrameClock
{
public:
	using Clock = std::chrono::steady_clock;
	using Time = Clock::time_point;
	using Duration = std::chrono::nanoseconds;

	explicit FrameClock(std::uint32_t frequency) : frequency(frequency) {}

	void reset()
	{
		anchored = false;
		remainder = 0;
	}

	Time begin(Time now, std::uint32_t fieldCycles)
	{
		// Expire missed grants. In particular a pause never creates multiple
		// guest updates on resume. Keep the fractional phase for normal jitter.
		if (!anchored || now < lastStart || now >= next + duration(fieldCycles))
		{
			anchored = true;
			next = now;
		}
		lastStart = now;
		return next;
	}

	void finish(std::uint64_t before, std::uint64_t after)
	{
		// A hard reset can replace the scheduler epoch. Never treat a backwards
		// counter or a restored state as time spent in the current call.
		if (!anchored || after <= before || after - before > frequency)
		{
			reset();
			return;
		}
		const auto numerator = (after - before) * ns + remainder;
		next += Duration(numerator / frequency);
		remainder = numerator % frequency;
	}

private:
	static constexpr std::uint64_t ns = 1000000000;
	Duration duration(std::uint32_t cycles) const { return Duration(cycles * ns / frequency); }
	const std::uint32_t frequency;
	std::uint64_t remainder = 0;
	Time next{}, lastStart{};
	bool anchored = false;
};

} // namespace lr

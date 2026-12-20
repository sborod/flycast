// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "frame_clock.h"
#include "../retro_audio.h"
#include "hw/pvr/Renderer_if.h"
#include <libretro.h>
#include <ctime>

namespace lr {

// Diagnostics only: sampling is independent of the scheduling decisions.
class FrameStats
{
public:
	void reset() { calls = 0; }

	void begin()
	{
		if (!calls)
		{
			start = FrameClock::Clock::now();
			cycles = 0;
			images = 0;
			audio = retro_audio_stats();
			rend_take_work_stats();
			cpuStart = cpuNanos();
			emulation = emulationCpu = output = 0;
		}
		entry = FrameClock::Clock::now();
		cpuEntry = cpuNanos();
	}

	void endField()
	{
		emulationCpu += cpuNanos() - cpuEntry;
		const auto end = FrameClock::Clock::now();
		emulation += std::chrono::duration_cast<FrameClock::Duration>(end - entry).count();
		entry = end;
	}

	void finish(std::uint64_t before, std::uint64_t after, bool image,
			std::uint32_t frequency, retro_log_printf_t log)
	{
		if (after >= before)
			cycles += after - before;
		output += std::chrono::duration_cast<FrameClock::Duration>(FrameClock::Clock::now() - entry).count();
		images += image;
		if (++calls != 600)
			return;
		const double elapsed = std::chrono::duration<double>(FrameClock::Clock::now() - start).count();
		if (log && elapsed > 0)
		{
			auto end = retro_audio_stats();
			const auto work = rend_take_work_stats();
			log(RETRO_LOG_INFO, "Flycast frame clock: frontend cpu=%.3fms emulation wall=%.3fms "
					"cpu=%.3fms output=%.3fms per run\n", (cpuNanos() - cpuStart) / 1e6 / calls,
					emulation / 1e6 / calls, emulationCpu / 1e6 / calls, output / 1e6 / calls);
			// Dispatch and Process are included in handoff. The omitted
			// contribution is normalized over the same number of calls.
			log(RETRO_LOG_INFO, "Flycast frame clock: collect=%.3fms dispatch=%.3fms omitted handoff=%.3fms per run\n",
					work.collectUs / 1000. / calls, work.dispatchUs / 1000. / calls, work.omittedUs / 1000. / calls);
			log(RETRO_LOG_INFO, "Flycast frame clock: screen=%u full=%u omitted=%u async=%u rtt=%u gpuOnly=%u resident=%u linked=%u "
					"reserve=%.3fms process=%.3fms handoff=%.3fms per run\n",
					work.screens, work.full, work.omitted, work.async, work.textures, work.asyncTextures,
					work.resident, work.afterTexture,
					work.reserveUs / 1000. / calls, work.prepareUs / 1000. / calls, work.commandUs / 1000. / calls);
			log(RETRO_LOG_INFO, "Flycast frame clock: %u calls, %u images, %llu cycles in %.6fs, SH4 %.2f%%, "
					"PCM generated=%llu accepted=%llu dropped=%llu queued=%llu\n",
					calls, images, (unsigned long long)cycles, elapsed, 100. * cycles / frequency / elapsed,
					(unsigned long long)(end.generated - audio.generated),
					(unsigned long long)(end.accepted - audio.accepted),
					(unsigned long long)(end.dropped - audio.dropped), (unsigned long long)end.queued());
		}
		reset();
	}

private:
	static std::uint64_t cpuNanos()
	{
		timespec t{};
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
		return t.tv_sec * 1000000000ULL + t.tv_nsec;
	}
	FrameClock::Time entry;
	std::uint64_t cpuStart = 0, cpuEntry = 0, emulation = 0, emulationCpu = 0, output = 0;
	FrameClock::Time start;
	RetroAudioStats audio;
	std::uint64_t cycles = 0;
	unsigned calls = 0, images = 0;
};

} // namespace lr

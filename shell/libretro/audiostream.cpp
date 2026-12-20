/*
    This file is part of Flycast.

    Flycast is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    Flycast is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Flycast.  If not, see <https://www.gnu.org/licenses/>.
 */
#include "types.h"
#include "audio/audiostream.h"
#include "retro_audio.h"

#include <libretro.h>

#include <algorithm>
#include <array>
#include <mutex>

/* Detect output refresh rate changes by monitoring
 * the last 'VSYNC_SWAP_INTERVAL_FRAMES' frames:
 * - Measure average (mean) audio samples per upload
 *   operation
 * - Determine vsync swap interval based on
 *   expected samples at 60 (or 50) Hz
 * - Check that vsync swap interval remains
 *   'stable' for at least 'VSYNC_SWAP_INTERVAL_FRAMES' */
#define VSYNC_SWAP_INTERVAL_FRAMES 6
/* Calculated swap interval is 'valid' if it is
 * within 'VSYNC_SWAP_INTERVAL_THRESHOLD' of an integer
 * value */
#define VSYNC_SWAP_INTERVAL_THRESHOLD 0.05f

extern bool setAVInfo(retro_system_av_info& avinfo);

extern retro_environment_t        environ_cb;
extern retro_audio_sample_batch_t audio_batch_cb;

extern float libretro_expected_audio_samples_per_run;
extern unsigned libretro_vsync_swap_interval;
extern bool libretro_detect_vsync_swap_interval;

static float audio_samples_per_frame_avg;
static unsigned vsync_swap_interval_last;
static unsigned vsync_swap_interval_conter;

// Keep at most ten 25 Hz video frames (400 ms). All indices count stereo frames.
static constexpr size_t audio_capacity = (44100 / 25) * 10;
static std::mutex audio_buffer_mutex;
static std::array<int16_t, audio_capacity * 2> audio_buffer;
static size_t write_pos;
static size_t buffered_frames;
static bool audio_active;
static uint64_t audio_generation;
static uint64_t generated_at_upload;
static RetroAudioStats stats;

static void reset_buffer()
{
	++audio_generation;
	stats.flushed += stats.queued();
	write_pos = 0;
	buffered_frames = 0;
	generated_at_upload = stats.generated;

	audio_samples_per_frame_avg = 0.0f;
	vsync_swap_interval_last = 1;
	vsync_swap_interval_conter = 0;
}

void retro_audio_init(void)
{
	const std::lock_guard<std::mutex> lock(audio_buffer_mutex);
	stats = {};
	reset_buffer();
	audio_active = true;
}

void retro_audio_deinit(void)
{
	const std::lock_guard<std::mutex> lock(audio_buffer_mutex);
	audio_active = false;
	reset_buffer();
}

void retro_audio_flush_buffer(void)
{
	const std::lock_guard<std::mutex> lock(audio_buffer_mutex);
	reset_buffer();
}

RetroAudioStats retro_audio_stats()
{
	const std::lock_guard<std::mutex> lock(audio_buffer_mutex);
	return stats;
}

void retro_audio_upload(void)
{
	std::unique_lock<std::mutex> lock(audio_buffer_mutex);
	if (buffered_frames == 0)
		return;

	// Only the frontend uploads. Snapshot once so WriteSample can run while
	// the frontend consumes the batch, even in threaded rendering modes.
	static std::array<int16_t, audio_capacity * 2> output;
	const uint64_t generation = audio_generation;
	const size_t count = buffered_frames;
	const size_t start = (write_pos + audio_capacity - count) % audio_capacity;
	const size_t first = std::min(count, audio_capacity - start);
	std::copy_n(audio_buffer.data() + start * 2, first * 2, output.data());
	std::copy_n(audio_buffer.data(), (count - first) * 2, output.data() + first * 2);
	buffered_frames = 0;

	// Retries of unaccepted frames must not change the refresh rate estimate.
	const uint64_t num_frames = stats.generated - generated_at_upload;
	generated_at_upload = stats.generated;
	if (libretro_detect_vsync_swap_interval &&
	    num_frames > 0 && libretro_expected_audio_samples_per_run > 0)
	{
		/* Simple running average (leaky-integrator) */
		audio_samples_per_frame_avg = ((1.0f / (float)VSYNC_SWAP_INTERVAL_FRAMES) * (float)num_frames) +
				((1.0f - (1.0f / (float)VSYNC_SWAP_INTERVAL_FRAMES)) * audio_samples_per_frame_avg);

		float swap_ratio = audio_samples_per_frame_avg /
				libretro_expected_audio_samples_per_run;
		unsigned swap_integer;
		float swap_remainder;

		/* If internal frame rate is equal to (within threshold)
		 * or higher than the default 60 (or 50) Hz, fall back
		 * to a swap interval of 1 */
		if (swap_ratio < (1.0f + VSYNC_SWAP_INTERVAL_THRESHOLD))
		{
			swap_integer = 1;
			swap_remainder = 0.0f;
		}
		else
		{
			swap_integer = (unsigned)(swap_ratio + 0.5f);
			swap_remainder = swap_ratio - (float)swap_integer;
			swap_remainder = (swap_remainder < 0.0f) ?
					-swap_remainder : swap_remainder;
		}

		/* > Swap interval is considered 'valid' if it is
		 *   within VSYNC_SWAP_INTERVAL_THRESHOLD of an integer
		 *   value
		 * > If valid, check if new swap interval differs from
		 *   previously logged value */
		if ((swap_remainder <= VSYNC_SWAP_INTERVAL_THRESHOLD) &&
			 (swap_integer != libretro_vsync_swap_interval))
		{
			vsync_swap_interval_conter =
					(swap_integer == vsync_swap_interval_last) ?
							(vsync_swap_interval_conter + 1) : 0;

			/* Check whether swap interval is 'stable' */
			if (vsync_swap_interval_conter >= VSYNC_SWAP_INTERVAL_FRAMES)
			{
				libretro_vsync_swap_interval = swap_integer;
				vsync_swap_interval_conter = 0;

				/* Notify frontend */
				lock.unlock();
				retro_system_av_info avinfo;
				setAVInfo(avinfo);
				environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &avinfo);
				lock.lock();
				if (generation != audio_generation)
					return;
			}

			vsync_swap_interval_last = swap_integer;
		}
		else
			vsync_swap_interval_conter = 0;
	}

	size_t remaining = count;
	while (remaining > 0 && audio_batch_cb != nullptr)
	{
		lock.unlock();
		const size_t written = audio_batch_cb(output.data() + (count - remaining) * 2, remaining);
		lock.lock();
		if (generation != audio_generation)
			return; // A flush invalidated this batch during the callback.
		if (written == 0)
		{
			++stats.zeroWrites;
			break;
		}
		if (written < remaining)
			++stats.shortWrites;
		const size_t accepted = std::min(written, remaining);
		stats.accepted += accepted;
		remaining -= accepted;
	}

	// The unconsumed suffix still precedes newly written frames in the ring.
	// If the producer wrapped during the callback, keep the newest frames.
	const size_t retained = std::min(remaining, audio_capacity - buffered_frames);
	buffered_frames += retained;
	stats.dropped += remaining - retained;
}

void WriteSample(s16 r, s16 l)
{
	const std::lock_guard<std::mutex> lock(audio_buffer_mutex);

	if (!audio_active)
		return;

	audio_buffer[write_pos * 2] = l;
	audio_buffer[write_pos * 2 + 1] = r;
	write_pos = (write_pos + 1) % audio_capacity;
	++stats.generated;

	if (buffered_frames == audio_capacity)
		++stats.dropped; // Overwrite exactly one oldest stereo frame.
	else
		++buffered_frames;
}

void InitAudio()
{
}

void TermAudio()
{
}

void StartAudioRecording(bool eight_khz)
{
}

u32 RecordAudio(void *buffer, u32 samples)
{
	return 0;
}

void StopAudioRecording()
{
}

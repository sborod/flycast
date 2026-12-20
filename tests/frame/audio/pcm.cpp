// SPDX-License-Identifier: GPL-2.0-or-later
// Link with shell/libretro/audiostream.cpp. Only the frontend is simulated.
#include "audio/audiostream.h"
#include "retro_audio.h"
#include <libretro.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <deque>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

constexpr int capacity = 17640;
static std::deque<size_t> replies;
static std::vector<size_t> requests;
static std::vector<int> received;
static void (*onBatch)();
static unsigned avChanges;

bool setAVInfo(retro_system_av_info&) { return true; }
float libretro_expected_audio_samples_per_run = 735;
unsigned libretro_vsync_swap_interval = 1;
bool libretro_detect_vsync_swap_interval = false;
retro_environment_t environ_cb = [](unsigned cmd, void *) {
	assert(cmd == RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO);
	++avChanges;
	return true;
};

static void generate(int first, int count)
{
	for (int id = first; id < first + count; ++id)
		WriteSample(-id, id);
}

static size_t RETRO_CALLCONV receive(const int16_t *data, size_t frames)
{
	assert(frames > 0 && frames <= capacity);
	requests.push_back(frames);
	if (auto hook = std::exchange(onBatch, nullptr))
		hook();
	size_t reply = frames;
	if (!replies.empty())
	{
		reply = replies.front();
		replies.pop_front();
	}
	for (size_t i = 0; i < std::min(frames, reply); ++i)
	{
		assert(data[2 * i] == -data[2 * i + 1]);
		received.push_back(data[2 * i]);
	}
	return reply;
}

retro_audio_sample_batch_t audio_batch_cb = receive;

static void start()
{
	retro_audio_init();
	requests.clear();
	received.clear();
	assert(replies.empty() && onBatch == nullptr);
	assert(retro_audio_stats().generated == 0);
}

static void expectRange(int first, int count)
{
	assert(received.size() == size_t(count));
	for (int i = 0; i < count; ++i)
		assert(received[i] == first + i);
	received.clear();
}

static void shortAndZero()
{
	start();
	generate(1, 6);
	replies = {2, 0};
	retro_audio_upload();
	assert((requests == std::vector<size_t>{6, 4}));
	assert(retro_audio_stats().queued() == 4);
	generate(7, 2);
	replies = {0};
	retro_audio_upload();
	assert((requests == std::vector<size_t>{6, 4, 6}));
	assert(retro_audio_stats().queued() == 6);
	// No flush on save. Retry the entire tail even with no new samples.
	retro_audio_upload();
	generate(9, 3);
	retro_audio_upload();
	retro_audio_upload();
	assert((requests == std::vector<size_t>{6, 4, 6, 6, 3}));
	expectRange(1, 11);
	const auto stats = retro_audio_stats();
	assert(stats.generated == 11 && stats.accepted == 11 && stats.queued() == 0);
	assert(stats.shortWrites == 1 && stats.zeroWrites == 2 && stats.dropped == 0);

	audio_batch_cb = nullptr;
	generate(12, 5);
	retro_audio_upload();
	assert(retro_audio_stats().queued() == 5);
	audio_batch_cb = receive;
	replies = {1, 1, std::numeric_limits<size_t>::max()};
	retro_audio_upload();
	expectRange(12, 5);
	assert(retro_audio_stats().accepted == 16 && retro_audio_stats().queued() == 0);
}

static void overflow()
{
	start();
	generate(1, capacity);
	retro_audio_upload();
	expectRange(1, capacity);
	generate(1, capacity + 1);
	assert(retro_audio_stats().queued() == capacity && retro_audio_stats().dropped == 1);
	retro_audio_upload();
	expectRange(2, capacity);
	assert((requests == std::vector<size_t>{capacity, capacity}));

	// Half a second of backpressure: retain the latest 400 ms in order.
	start();
	replies.assign(30, 0);
	for (int field = 0; field < 30; ++field)
	{
		generate(1 + field * 735, 735);
		retro_audio_upload();
	}
	assert(requests.size() == 30 && received.empty());
	assert(retro_audio_stats().dropped == 4410 && retro_audio_stats().queued() == capacity);
	retro_audio_upload();
	expectRange(4411, capacity);

	// Refill and wrap the ring before the frontend reads its snapshot.
	start();
	generate(1, capacity);
	onBatch = [] { std::thread(generate, capacity + 1, 4).join(); };
	replies = {2, 0};
	retro_audio_upload();
	expectRange(1, 2);
	assert(retro_audio_stats().dropped == 2 && retro_audio_stats().queued() == capacity);
	retro_audio_upload();
	expectRange(5, capacity);
	assert(retro_audio_stats().accepted == capacity + 2);
}

static void stateChanges()
{
	start();
	generate(1, 5);
	replies = {1, 0};
	retro_audio_upload();
	expectRange(1, 1);
	generate(6, 2);
	retro_audio_flush_buffer();
	retro_audio_upload();
	assert(requests.size() == 2 && retro_audio_stats().flushed == 6);
	generate(8, 3);
	retro_audio_upload();
	expectRange(8, 3);
	assert(requests.back() == 3);

	// A callback returning after a flush must never restore its old tail.
	generate(11, 3);
	onBatch = [] { retro_audio_flush_buffer(); generate(14, 2); };
	replies = {0};
	retro_audio_upload();
	retro_audio_upload();
	expectRange(14, 2);
	assert(retro_audio_stats().flushed == 9 && retro_audio_stats().dropped == 0);

	generate(16, 1);
	retro_audio_deinit();
	retro_audio_flush_buffer();
	generate(17, 1);
	retro_audio_upload();
	assert(received.empty() && retro_audio_stats().queued() == 0);
	start();
	generate(18, 1);
	retro_audio_upload();
	expectRange(18, 1);
}

static void refreshRate()
{
	start();
	libretro_detect_vsync_swap_interval = true;
	generate(1, 1470);
	replies.assign(48, 0);
	for (int i = 0; i < 48; ++i)
		retro_audio_upload();
	assert(avChanges == 0 && libretro_vsync_swap_interval == 1);
	retro_audio_flush_buffer();
	for (int i = 0; i < 48; ++i)
	{
		generate(1, 1470);
		retro_audio_upload();
	}
	assert(avChanges == 1 && libretro_vsync_swap_interval == 2);
}

int main()
{
	shortAndZero();
	overflow();
	stateChanges();
	refreshRate();
	retro_audio_deinit();
	std::puts("PCM: short/zero replies, overflow, concurrent writes, flush and refresh rate passed");
}

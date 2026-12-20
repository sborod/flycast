// SPDX-License-Identifier: GPL-2.0-or-later
// Black-box libretro lifecycle test. Supply an empty scratch directory,
// a local Dreamcast title and a state captured in a fixed video mode.
#include <libretro.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>

namespace {
const char *scratch;
std::thread::id owner;
unsigned calls, polls, images, changes, shutdowns, avUpdates, samples;
unsigned lastHash;
double fps;
bool reject;
bool rally;
bool pixelsTest;
// In the long comparison run, sample the second measurement window and
// two following fields so the last asynchronous draw can be delivered.
constexpr unsigned firstComparison = 601, lastComparison = 1202;
bool comparePixels(unsigned field)
{
	return pixelsTest && (!rally || (field >= firstComparison && field <= lastComparison));
}
std::uint64_t pcmHash = 14695981039346656037ULL;
unsigned nonzeroSamples;
void require(bool condition, const char *why)
{
	if (!condition)
	{
		std::fprintf(stderr, "FAIL %s at %u\n", why, calls);
		std::fflush(nullptr);
		std::_Exit(1);
	}
}
void checkThread() { require(std::this_thread::get_id() == owner, "callback outside frontend"); }
void report(retro_log_level level, const char *fmt, ...)
{
	if (level < RETRO_LOG_INFO)
		return;
	va_list ap;
	va_start(ap, fmt);
	std::vfprintf(stderr, fmt, ap);
	va_end(ap);
}
bool environment(unsigned cmd, void *value)
{
	checkThread();
	switch (cmd)
	{
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		static_cast<retro_log_callback *>(value)->log = report;
		return true;
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		*static_cast<const char **>(value) = scratch;
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE:
	{
		auto& var = *static_cast<retro_variable *>(value);
		static const retro_variable options[] = {
			{"reicast_hle_bios","enabled"}, {"reicast_region","Europe"},
			{"reicast_cable_type","VGA"}, {"reicast_broadcast","PAL"},
			{"reicast_sh4clock","200"}, {"reicast_alpha_sorting","per-strip (fast, least accurate)"},
			{"reicast_internal_resolution","640x480"}, {"reicast_upnp","disabled"},
			{"reicast_dcnet","disabled"}, {"reicast_enable_dsp","disabled"},
			{"reicast_mipmapping","enabled"}, {"reicast_anisotropic_filtering","off"}
		};
		for (auto& option : options)
			if (!std::strcmp(option.key, var.key))
			{
				var.value = option.value;
				return true;
			}
		var.value = nullptr;
		return false;
	}
	case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
		++avUpdates;
		fps = static_cast<retro_system_av_info *>(value)->timing.fps;
		std::printf("AV %.8f accepted=%d\n", fps, !reject);
		return !reject;
	case RETRO_ENVIRONMENT_SET_GEOMETRY:
	case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
	case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
	case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
		return true;
	case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
		*static_cast<unsigned *>(value) = 1;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return *static_cast<retro_pixel_format *>(value) == RETRO_PIXEL_FORMAT_XRGB8888;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
		*static_cast<bool *>(value) = true;
		return true;
	case RETRO_ENVIRONMENT_SHUTDOWN:
		++shutdowns;
		return true;
	default:
		return false;
	}
}
void video(const void *p, unsigned w, unsigned h, size_t pitch)
{
	checkThread();
	if (!p)
		return;
	require(p != RETRO_HW_FRAME_BUFFER_VALID && pitch == w * 4 && w && h, "unexpected frame");
	++images;
	auto pixels = static_cast<const unsigned *>(p);
	unsigned hash = 0;
	for (unsigned i = 0; i < w*h; i += 83)
		hash = hash * 33 + (pixels[i] & 0xffffff);
	if (comparePixels(calls))
	{
		std::uint64_t full = 14695981039346656037ULL;
		for (unsigned i = 0; i < w*h; ++i)
			full = (full ^ (pixels[i] & 0xffffff)) * 1099511628211ULL;
		std::printf("RGB %u %ux%u %016llx\n", calls, w, h, static_cast<unsigned long long>(full));
	}
	changes += lastHash != hash;
	lastHash = hash;
}
size_t audio(const int16_t *pcm, size_t n)
{
	checkThread();
	// Fingerprint the actual stereo samples independently of packet boundaries.
	for (size_t i = 0; i < 2 * n; ++i)
	{
		nonzeroSamples += pcm[i] != 0;
		pcmHash = (pcmHash ^ std::uint16_t(pcm[i])) * 1099511628211ULL;
	}
	samples += n;
	return n;
}
void poll() { checkThread(); ++polls; }
int16_t input(unsigned p, unsigned device, unsigned, unsigned id)
{
	checkThread();
	if (p || device != RETRO_DEVICE_JOYPAD || id != RETRO_DEVICE_ID_JOYPAD_B)
		return 0;
	if (rally)
	{
		// Serve once, then let the point finish without skipping a replay.
		return samples >= 44100 * 2 / 5 && samples < 44100 * 3 / 5;
	}
	return calls % 43 < 12;
}
void reportAudio()
{
	std::printf("PCM frames=%u nonzero=%u hash=%016llx\n", samples, nonzeroSamples,
			static_cast<unsigned long long>(pcmHash));
}
unsigned step()
{
	unsigned before = samples;
	unsigned last = polls;
	++calls;
	retro_run();
	require(!shutdowns && polls == last + 1, "failed run or non-atomic input poll");
	return samples - before;
}
void checkField(unsigned frames)
{
	require(fps > 0 && std::abs(double(frames) - 44100 / fps) < 3, "missing or extra field of audio");
}
} // namespace

int main(int argc, char **argv)
{
	if (argc < 4 || argc > 5)
		return 2;
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	reject = argc == 5 && std::strcmp(argv[4], "reject") == 0;
	const bool rallyPixels = argc == 5 && std::strcmp(argv[4], "rallypixels") == 0;
	rally = rallyPixels || (argc == 5 && std::strcmp(argv[4], "rally") == 0);
	pixelsTest = rallyPixels || (argc == 5 && std::strcmp(argv[4], "pixels") == 0);
	owner = std::this_thread::get_id();
	scratch = argv[1];
	retro_set_environment(environment);
	retro_set_video_refresh(video);
	retro_set_audio_sample([](int16_t, int16_t){});
	retro_set_audio_sample_batch(audio);
	retro_set_input_poll(poll);
	retro_set_input_state(input);
	retro_init();
	retro_game_info game{argv[2], nullptr, 0, nullptr};
	require(retro_load_game(&game), "load content");
	retro_system_av_info info{};
	retro_get_system_av_info(&info);
	fps = info.timing.fps;
	std::printf("boot %.8f\n", fps);
	for (unsigned i = 0; i < 4; ++i)
		retro_set_controller_port_device(i, i < 2 ? RETRO_DEVICE_JOYPAD : RETRO_DEVICE_NONE);
	std::vector<char> state(retro_serialize_size());
	std::ifstream in(argv[3], std::ios::binary);
	require(bool(in.read(state.data(), state.size())), "read state");
	require(retro_unserialize(state.data(), state.size()), "restore fixture");
	const unsigned first = step();
	require(avUpdates == 1, "missing AV update on load");
	std::printf("first partial field %u\n", first);
	if (rally || pixelsTest)
	{
		const unsigned runs = rally ? 1800 : 90;
		for (unsigned i = 1; i < runs; ++i)
		{
			// Give every draw time to finish for comparisons by field number.
			// Include a few lead-in fields to drain any outstanding draw.
			if (pixelsTest && (!rally || (i + 5 >= firstComparison && i < lastComparison)))
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			const unsigned priorImages = images;
			checkField(step());
			if (comparePixels(calls) && i >= 5)
				require(images == priorImages + 1, "missing comparison frame");
		}
		require(images && changes, "no moving image");
		reportAudio();
		retro_unload_game();
		retro_deinit();
		std::printf("PASS calls=%u images=%u changes=%u\n", calls, images, changes);
		return 0;
	}
	for (int i = 0; i < 150; ++i)
		checkField(step());
	reportAudio();
	require(avUpdates == 1, "repeated rate negotiation");
	require(images && changes, "no moving image");
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	unsigned resume = step();
	checkField(resume);
	std::printf("pause %u\n", resume);
	// No guest advance between two saves, even with no intervening run.
	std::vector<char> a(state.size()), b(state.size());
	const unsigned prior = samples;
	require(retro_serialize(a.data(), a.size()), "save");
	require(retro_serialize(b.data(), b.size()), "second save");
	require(samples == prior && a == b, "save mutated emulation");
	std::printf("two identical saves\n");
	std::vector<unsigned> reference;
	for (int i = 0; i < 60; ++i)
	{
		reference.push_back(step());
		checkField(reference.back());
	}
	require(retro_unserialize(a.data(), a.size()), "load own state");
	for (auto n : reference)
		require(step() == n, "audio phase changed after restore");
	std::printf("same PCM lengths for 60 fields\n");
	retro_set_controller_port_device(1, RETRO_DEVICE_NONE);
	for (int i = 0; i < 12; ++i)
		checkField(step());
	retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
	retro_set_controller_port_device(4, RETRO_DEVICE_JOYPAD);
	for (int i = 0; i < 12; ++i)
		checkField(step());
	retro_reset();
	for (int i = 0; i < 30; ++i)
		step();
	require(!retro_unserialize(state.data(), 1), "truncated load accepted");
	const auto stale = samples;
	retro_run();
	require(shutdowns == 1 && samples == stale, "output from failed load");
	retro_unload_game();
	retro_deinit();
	std::printf("PASS calls=%u images=%u changes=%u\n", calls, images, changes);
}

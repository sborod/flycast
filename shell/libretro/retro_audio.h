// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

void retro_audio_init();
void retro_audio_deinit();
void retro_audio_flush_buffer();
void retro_audio_upload();

// Stereo frames since retro_audio_init(). Acceptance is the frontend's reply.
struct RetroAudioStats
{
	std::uint64_t generated = 0;
	std::uint64_t accepted = 0;
	std::uint64_t dropped = 0; // overflow
	std::uint64_t flushed = 0; // state changes
	std::uint64_t shortWrites = 0;
	std::uint64_t zeroWrites = 0;

	std::uint64_t queued() const { return generated - accepted - dropped - flushed; }
};

RetroAudioStats retro_audio_stats();

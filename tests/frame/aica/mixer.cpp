// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real mixer and register writes with synthetic wave RAM.
// run.py selects the implementation via the include path.
#include "sgc_if.cpp"
#undef Chans

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <random>

settings_t settings{};
void fatal_error(const char *, ...) { std::abort(); }
[[noreturn]] void os_DebugBreak() { std::abort(); }
namespace config {
Option<bool> DSPEnabled(""), VmuSound("");
}
namespace aica {
RamRegion aica_ram;
std::deque<u8> midiSendBuffer;
template<typename T> void writeTimerAndIntReg(u32, T) { std::abort(); }
template void writeTimerAndIntReg(u32, u8);
template void writeTimerAndIntReg(u32, u16);
template void writeTimerAndIntReg(u32, u32);
namespace dsp {
DSPState state{};
void init() { state = {}; }
void term() {}
void step() {}
void writeProg(u32) { std::abort(); }
}
}
// Only the register and SGC payloads are needed, without the emulator header.
Serializer::Serializer(void *p, size_t n, bool rb)
	: SerializeBase(n, rb), data(static_cast<u8 *>(p)) {}
Deserializer::Deserializer(const void *p, size_t n, bool rb)
	: SerializeBase(n, rb), _version(Current), data(static_cast<const u8 *>(p)) {}

using namespace aica;
using namespace aica::sgc;
static auto& voices = ChannelEx::Chans;
static s16 ram[32768];
static s16 pcm[2];
static int samples;
static bool traceRelease;
static std::vector<int> releases;

void libCore_CDDA_Sector(s16 *sector) { std::fill_n(sector, CDDA_SIZE, 0); }
void WriteSample(s16 right, s16 left)
{
	pcm[0] = right;
	pcm[1] = left;
	++samples;
	std::fwrite(pcm, sizeof(pcm), 1, stdout);
	std::fwrite(dsp::state.MIXS, sizeof(dsp::state.MIXS), 1, stdout);
}

void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *fmt, ...)
{
	if (!traceRelease || !std::strstr(fmt, "EG_Release End"))
		return;
	va_list args;
	va_start(args, fmt);
	const int i = va_arg(args, int);
	va_end(args);
	releases.push_back(i);
	if (i == 1)
	{
		// Stress the scan while it is in progress. Slot 0 must wait until
		// the next sample; slot 32 must stop and 63 must start immediately.
		voices[0].KEY_ON();
		voices[32].disable();
		voices[63].KEY_ON();
	}
}

static void render(int count = 1)
{
	const int before = samples;
	for (int i = 0; i < count; ++i)
		AICA_Sample();
	assert(samples == before + count);
}

static void reg(int slot, u32 offset, u16 value)
{
	writeRegInternal<u16>(slot * 128 + offset, value);
}

static void resetMixer()
{
	initMem();
	sgc::term();
	sgc::init();
	config::DSPEnabled = false;
	for (size_t i = 0; i < std::size(ram); ++i)
		ram[i] = static_cast<int>((i * 19373 + 1234) % 65536) - 32768;
	writeRegInternal<u16>(0x2800, 15);
	for (int i = 0; i < 64; ++i)
	{
		reg(i, 0x04, i * 512);
		reg(i, 0x0c, 240);
		reg(i, 0x10, 31); // instant attack
		reg(i, 0x14, 31); // fastest release
		reg(i, 0x20, 0xf0 | (i & 15));
		reg(i, 0x24, 0xf00);
		reg(i, 0x28, 0x60); // filter and attenuation off
	}
}

static void keys(u64 mask)
{
	for (int i = 0; i < 64; ++i)
	{
		const u32 addr = i * 128 + 1;
		const u8 key = (mask >> i & 1) << 6;
		writeRegInternal<u8>(addr, (aica_reg[addr] & 0x3f) | key | (i == 63 ? 0x80 : 0));
	}
}

static std::vector<u8> save()
{
	Serializer size;
	size << aica_reg;
	sgc::serialize(size);
	std::vector<u8> data(size.size());
	Serializer out(data.data(), data.size());
	out << aica_reg;
	sgc::serialize(out);
	std::fwrite(data.data(), data.size(), 1, stdout);
	return data;
}

static void load(const std::vector<u8>& data)
{
	Deserializer in(data.data(), data.size());
	in >> aica_reg;
	sgc::deserialize(in);
	assert(in.size() == data.size());
}

static void channelOrder()
{
	resetMixer();
	keys(~u64{0} >> 1);
	render();
	keys(0);
	for (auto& ch : voices)
		ch.AEG.SetValue(0x3ff);
	traceRelease = true;
	render();
	traceRelease = false;
	std::vector<int> expected;
	for (int i = 0; i < 63; ++i)
		if (i != 32)
			expected.push_back(i);
	assert(releases == expected);
	assert(voices[0].CA == 0 && voices[63].CA == 1);
	render();
	assert(voices[0].CA == 1 && voices[63].CA == 2);

	resetMixer();
	render();
	assert(pcm[0] == 0 && pcm[1] == 0);
	for (const auto& ch : voices)
		assert(ch.CA == 0);
	reg(0, 0x0c, 1);
	keys(1);
	render();
	assert(pcm[0] == ram[0] && pcm[1] == ram[0]); // final sample before LEA
	render();
	assert(pcm[0] == 0 && pcm[1] == 0);
}

static void restoreChannels()
{
	resetMixer();
	constexpr u64 mask = 0x8000000180000001ULL;
	keys(mask);
	render(7);
	keys(mask & ~u64{1}); // slot 0 is still playing in release
	render();
	const auto checkpoint = save();
	render(9);
	const auto expected = save();
	resetMixer();
	keys(~mask);
	render(3);
	load(checkpoint);
	render(9);
	assert(save() == expected);
	for (int i = 0; i < 64; ++i)
		assert(voices[i].CA == ((mask >> i & 1) ? 17u : 0u));
	auto truncated = checkpoint;
	truncated.resize(sizeof(aica_reg) + 128);
	try {
		load(truncated);
		assert(false);
	} catch (const SerializeBase::Exception&) {}
	resetMixer();
	load(checkpoint);
	render(9);
	assert(save() == expected);
}

static void gainsAndFormats()
{
	for (u32 level : SendLevel)
		assert(level <= 255);
	for (u32 offset = 0; offset <= 255; ++offset)
		for (u32 att = 0; att <= 3 * 255; ++att)
			assert(tl_lut[offset + att] == tl_lut[offset + std::min(att, 255 - offset)]);

	resetMixer();
	reg(0, 0x20, 0);
	reg(0, 0x24, 15);
	reg(0, 0x28, 0xff20);
	keys(1);
	voices[0].AEG.SetValue(0x3ff);
	voices[0].lfo.alfo = 1;
	assert(voices[0].VolMix.DLAtt == 765);
	render(); // maximum table index: 1020
	assert(pcm[0] == 0 && pcm[1] == 0 && dsp::state.MIXS[0] == 0);

	resetMixer();
	std::mt19937_64 rng(42);
	for (int i = 0; i < 64; ++i)
	{
		const int format = i % 5 == 4 ? 0x400 : (i % 5) << 7;
		reg(i, 0, format | ((i & 1) << 9));
		reg(i, 0x08, i % 9);
		reg(i, 0x0c, 5 + i);
		reg(i, 0x18, (rng() & 1023) | ((i % 3 == 0 ? 15 : i % 3 - 1) << 11));
		reg(i, 0x1c, rng());
		for (int offset = 0x2c; offset <= 0x44; offset += 4)
			reg(i, offset, rng());
	}
	for (int b = 0; b < 128; ++b)
	{
		config::DSPEnabled = b & 1;
		keys(b == 0 ? ~u64{0} : rng());
		for (int i = 0; i < 64; ++i)
		{
			reg(i, 0x20, rng());
			reg(i, 0x24, rng());
			reg(i, 0x28, rng()); // toggle LPF, VOFF and change TL
		}
		render(37);
		if (b % 16 == 0)
			load(save());
	}
	save();
}

int main()
{
	ARAM_SIZE = sizeof(ram);
	ARAM_MASK = ARAM_SIZE - 1;
	aica_ram.setRegion(reinterpret_cast<u8 *>(ram), sizeof(ram));
	channelOrder();
	restoreChannels();
	gainsAndFormats();
	assert(!std::ferror(stdout));
	std::fprintf(stderr, "PASS: %d AICA samples, channel order, reset, restore, gains and formats\n", samples);
}

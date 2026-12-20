// SPDX-License-Identifier: GPL-2.0-or-later
// Real Emulator::loadstate, CustomTexture, WorkerThread and cache clearing.
// Stop at the boundary where deserialization would overwrite guest memory.
#include "emulator.h"
#include "hw/mem/mem_watch.h"
#include "oslib/storage.h"
#include "rend/TexCache.h"
#include "serialize.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>

namespace config {
Option<bool> CustomTextures(""), PreloadCustomTextures("");
}
namespace hostfs {
std::string getTextureLoadPath(const std::string&) { std::abort(); }
AllStorage& storage() { std::abort(); }
}
void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}
void fatal_error(const char *, ...) { std::abort(); }
[[noreturn]] void os_DebugBreak() { std::abort(); }
void os_SetThreadName(const char *) {}
void mmu_flush_table() {}
void mmu_set_state() { std::abort(); }
void addrspace::unprotectVram(u32, u32) {}
namespace memwatch {
VramWatcher vramWatcher;
RamWatcher ramWatcher;
AicaRamWatcher aramWatcher;
ElanRamWatcher elanWatcher;
void AicaRamWatcher::unprotectMem(u32, u32) {}
void ElanRamWatcher::unprotectMem(u32, u32) {}
}
Deserializer::Deserializer(const void *p, size_t size, bool rollback)
	: SerializeBase(size, rollback), _version(Current), data(static_cast<const u8 *>(p)) {}
struct ReachedDeserialize {};
void dc_deserialize(Deserializer&) { throw ReachedDeserialize{}; }

static void loadState()
{
	Deserializer deser(nullptr, 0);
	try {
		emu.loadstate(deser);
	} catch (const ReachedDeserialize&) {
		return;
	}
	std::abort();
}

BaseTextureCacheData::BaseTextureCacheData(TSP, TCW, int)
	: dirty(0), old_vqtexture_hash(0), old_texture_hash(0), custom_image_data(nullptr),
	  custom_load_in_progress(0) {}
bool BaseTextureCacheData::Delete()
{
	assert(custom_load_in_progress == 0);
	std::free(custom_image_data);
	return true;
}
struct Entry final : BaseTextureCacheData {
	Entry(u32 hash) : BaseTextureCacheData({}, {}, 0) { texture_hash = hash; }
	std::string GetId() override { std::abort(); }
	void UploadToGPU(int, int, const u8 *, bool, bool) override { std::abort(); }
};
struct Cache : BaseTextureCache<Entry> {
	Entry& load(u32 hash)
	{
		auto& entry = cache.try_emplace(hash, hash).first->second;
		custom_texture.loadCustomTextureAsync(&entry);
		return entry;
	}
};

struct Source final : BaseCustomTextureSource {
	std::promise<void> entered, resume;
	bool shouldReplace() const override { return true; }
	bool shouldPreload() const override { return true; }
	bool loadMap() override { return true; }
	size_t getTextureCount() const override { return 1; }
	bool isTextureReplaced(u32 hash) override { return hash == 1; }
	void preloadTextures(TextureCallback cb, std::atomic<bool> *) override
	{
		cb(1, TextureData{{42, 0, 0, 255}, 1, 1});
	}
	u8 *loadCustomTexture(u32 hash, int& w, int& h) override
	{
		assert(hash == 2);
		entered.set_value();
		resume.get_future().get();
		w = h = 1;
		return static_cast<u8 *>(std::calloc(4, 1));
	}
};

int main()
{
	custom_texture.init();
	auto source = std::make_unique<Source>();
	auto entered = source->entered.get_future();
	auto& resume = source->resume;
	custom_texture.addSource(std::move(source));
	Cache cache;
	auto& active = cache.load(2);
	entered.get();
	auto& queued = cache.load(1);
	assert(custom_texture.preloaded() && !custom_texture.isPreloading());
	assert(active.custom_load_in_progress == 1 && queued.custom_load_in_progress == 1);

	std::promise<void> started;
	auto load = std::async(std::launch::async, [&] {
		started.set_value();
		loadState();
		return active.custom_load_in_progress == 0 && queued.custom_load_in_progress == 0;
	});
	started.get_future().get();
	const auto status = load.wait_for(std::chrono::milliseconds(100));
	resume.set_value();
	if (!load.get() || status != std::future_status::timeout)
	{
		custom_texture.terminate();
		cache.Clear();
		std::fputs("loadstate reached guest memory with outstanding texture jobs\n", stderr);
		return 1;
	}
	assert(custom_texture.enabled() && custom_texture.preloaded());
	assert(active.custom_image_data && queued.custom_image_data && queued.custom_image_data[0] == 42);
	cache.Clear();

	// A fresh cache entry must still be able to use the preloaded image.
	auto& reloaded = cache.load(1);
	loadState();
	assert(reloaded.custom_load_in_progress == 0);
	assert(reloaded.custom_image_data && reloaded.custom_image_data[0] == 42);
	cache.Clear();
	custom_texture.terminate();
	std::puts("PASS: loadstate drained active and queued loads, keeping preloaded textures");
}

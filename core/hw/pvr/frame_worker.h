#pragma once

#ifdef LIBRETRO_FRAME_CLOCK

#include <cassert>
#include <condition_variable>
#include <functional>
#include <mutex>

// One SH4 producer and one GL consumer. A command borrows the caller's TA,
// registers and VRAM until completion or an explicit transfer of ownership.
// GPU completion and DMA-BUF ownership are separate from this gate.
class FrameWorker
{
public:
	bool running()
	{
		std::lock_guard<std::mutex> lock(mutex);
		return !stopped;
	}

	void reset()
	{
		// The previous consumer has been joined and the producer is idle.
		std::lock_guard<std::mutex> lock(mutex);
		assert(command == nullptr);
		stopped = false;
	}

	void stop()
	{
		std::lock_guard<std::mutex> lock(mutex);
		stopped = true;
		if (!claimed)
			command = nullptr;
		changed.notify_all();
	}

	void barrier()
	{
		std::unique_lock<std::mutex> lock(mutex);
		changed.wait(lock, [this] { return command == nullptr; });
	}

	void run(std::function<void()> work)
	{
		std::unique_lock<std::mutex> lock(mutex);
		changed.wait(lock, [this] { return command == nullptr; });
		if (stopped)
			return;
		released = false;
		command = std::move(work);
		changed.notify_all();
		changed.wait(lock, [this] { return released || command == nullptr; });
	}

	// GL only. After this point the command owns all inputs and must not
	// dereference the producer's stack or live guest memory.
	void releaseInputs()
	{
		std::lock_guard<std::mutex> lock(mutex);
		assert(claimed && !released);
		released = true;
		changed.notify_all();
	}

	// A fully captured screen can follow its GPU-only texture pass. It
	// owns the sole reservation and borrows nothing from the caller. A
	// barrier covers both parts, even if the first finishes during capture.
	void finishWithScreen(std::function<void()> screen)
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (stopped)
			return;
		assert(!continuation);
		if (command)
		{
			assert(claimed && released);
			continuation = std::move(screen);
		}
		else
		{
			released = false;
			command = std::move(screen);
			changed.notify_all();
		}
	}

	bool step()
	{
		std::unique_lock<std::mutex> lock(mutex);
		changed.wait(lock, [this] { return stopped || command != nullptr; });
		if (stopped)
			return false;
		claimed = true;
		lock.unlock();
		try {
			command();
		} catch (...) {
			lock.lock();
			stopped = true;
			finish();
			throw;
		}
		lock.lock();
		finish();
		return !stopped;
	}

private:
	void finish()
	{
		claimed = false;
		if (continuation && !stopped)
		{
			released = false;
			command = std::move(continuation);
		}
		else
			command = nullptr;
		continuation = nullptr;
		changed.notify_all();
	}

	std::mutex mutex;
	std::condition_variable changed;
	std::function<void()> command;
	std::function<void()> continuation;
	bool released = false;
	bool claimed = false;
	bool stopped = true;
};

#endif

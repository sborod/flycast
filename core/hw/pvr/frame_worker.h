#pragma once

#ifdef LIBRETRO_FRAME_CLOCK

#include <cassert>
#include <condition_variable>
#include <functional>
#include <mutex>

// One SH4 producer and one GL consumer. A command borrows the caller's TA,
// registers and VRAM. Even on shutdown the caller must outlive a claimed
// command. GPU completion and DMA-BUF ownership are separate from this gate.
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

	void run(const std::function<void()>& work)
	{
		std::unique_lock<std::mutex> lock(mutex);
		assert(command == nullptr);
		if (stopped)
			return;
		command = &work;
		changed.notify_all();
		changed.wait(lock, [this] { return command == nullptr; });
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
			(*command)();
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
		command = nullptr;
		changed.notify_all();
	}

	std::mutex mutex;
	std::condition_variable changed;
	const std::function<void()> *command = nullptr;
	bool claimed = false;
	bool stopped = true;
};

#endif

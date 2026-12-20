// SPDX-License-Identifier: GPL-2.0-or-later
#include "egl_backend.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/sync_file.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>

namespace fcvideo
{
namespace
{
constexpr int gpuTimeoutMs = 3000;
constexpr EGLTimeKHR gpuTimeoutNs = gpuTimeoutMs * 1000000ULL;
constexpr EGLint argb8888 = 0x34325241; // DRM_FORMAT_ARGB8888, libretro XRGB8888 on LE

bool error(const char *what)
{
	std::fprintf(stderr, "Flycast EGL: %s\n", what);
	return false;
}

bool sysError(const char *what)
{
	std::fprintf(stderr, "Flycast EGL: %s: %s\n", what, std::strerror(errno));
	return false;
}

bool eglError(const char *what, EGLint code = eglGetError())
{
	std::fprintf(stderr, "Flycast EGL: %s: EGL error %#x\n", what, code);
	return false;
}

bool has(const char *list, const char *name)
{
	const size_t n = std::strlen(name);
	for (const char *p = list; p && (p = std::strstr(p, name)); p += n)
		if ((p == list || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0'))
			return true;
	return false;
}

template<typename T>
T extension(const char *name)
{
	return reinterpret_cast<T>(eglGetProcAddress(name));
}

// EGL API selection and the previous draw/read surfaces belong to the calling
// thread. The frontend can load, run and unload on different threads.
struct Binding
{
	EGLenum api;
	EGLDisplay display;
	EGLContext context;
	EGLSurface draw, read;
	unsigned depth = 0;

	bool enter(EGLDisplay dpy, EGLContext& ctx, EGLConfig config = nullptr)
	{
		if (depth != 0)
		{
			if (eglGetCurrentContext() != ctx)
				return error("lost current context");
			++depth;
			return true;
		}
		api = eglQueryAPI();
		if (!eglBindAPI(EGL_OPENGL_ES_API))
			return eglError("eglBindAPI");
		display = eglGetCurrentDisplay();
		context = eglGetCurrentContext();
		draw = eglGetCurrentSurface(EGL_DRAW);
		read = eglGetCurrentSurface(EGL_READ);
		if (config)
		{
			const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
			ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, attrs);
		}
		if (!ctx || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		{
			eglError(ctx ? "eglMakeCurrent" : "eglCreateContext");
			eglBindAPI(api);
			return false;
		}
		depth = 1;
		return true;
	}

	bool leave(EGLDisplay dpy)
	{
		if (depth == 0 || --depth != 0)
			return true;
		bool ok = eglMakeCurrent(context ? display : dpy, draw, read, context);
		if (!ok)
		{
			eglError("restore context");
			eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		}
		if (!eglBindAPI(api))
			return eglError("restore API");
		return ok;
	}
};
thread_local Binding binding;

enum class Mode { None, Native, Khr, Core };
std::atomic<Mode> mode{Mode::None};

struct Device
{
	int node = -1;
	void *gbmLibrary = nullptr;
	void *gbm = nullptr;
	void (*destroyGbm)(void *) = nullptr;
	EGLDisplay display = EGL_NO_DISPLAY;
	EGLContext context = EGL_NO_CONTEXT;
	EGLImage image = EGL_NO_IMAGE;
	GLuint fbo = 0;
	int dma = -1;
	void *mapping = MAP_FAILED;
	unsigned maxWidth = 0, maxHeight = 0, stride = 0;
	size_t bytes = 0;
	std::unique_ptr<uint32_t[]> pixels;

	PFNEGLCREATESYNCKHRPROC createSync = nullptr;
	PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
	PFNEGLCLIENTWAITSYNCKHRPROC waitSync = nullptr;
	PFNEGLDUPNATIVEFENCEFDANDROIDPROC dupFence = nullptr;
	Mode fallback = Mode::None;

	void destroy()
	{
		while (binding.depth)
			binding.leave(display);
		// This context has no share group. Destroying it releases the FBO and
		// both renderbuffers even if a lost context can no longer be bound.
		if (context)
			eglDestroyContext(display, context);
		if (image)
			eglDestroyImage(display, image);
		if (mapping != MAP_FAILED)
			munmap(mapping, bytes);
		if (dma >= 0)
			::close(dma);
		if (display)
			eglTerminate(display);
		if (gbm)
			destroyGbm(gbm);
		if (node >= 0)
			::close(node);
		if (gbmLibrary)
			dlclose(gbmLibrary);
		*this = Device{};
		mode = Mode::None;
	}

	bool initGbm(const char *path)
	{
		// Some EGL drivers export GBM themselves; Mesa uses a separate DSO.
		using Create = void *(*)(int);
		using Destroy = void (*)(void *);
		auto create = reinterpret_cast<Create>(dlsym(RTLD_DEFAULT, "gbm_create_device"));
		destroyGbm = reinterpret_cast<Destroy>(dlsym(RTLD_DEFAULT, "gbm_device_destroy"));
		if (!create || !destroyGbm)
		{
			gbmLibrary = dlopen("libgbm.so.1", RTLD_NOW | RTLD_LOCAL);
			if (!gbmLibrary)
				return error("GBM unavailable");
			create = reinterpret_cast<Create>(dlsym(gbmLibrary, "gbm_create_device"));
			destroyGbm = reinterpret_cast<Destroy>(dlsym(gbmLibrary, "gbm_device_destroy"));
			if (!create || !destroyGbm)
				return error("missing GBM entry points");
		}
		node = ::open(path, O_RDWR | O_CLOEXEC);
		if (node < 0)
			return sysError(path);
		gbm = create(node);
		if (!gbm)
			return error("gbm_create_device failed");
		display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr);
		return display || eglError("GBM display");
	}

	bool initSync(const char *ext, bool core15)
	{
		createSync = extension<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR");
		destroySync = extension<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR");
		waitSync = extension<PFNEGLCLIENTWAITSYNCKHRPROC>("eglClientWaitSyncKHR");
		dupFence = extension<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>("eglDupNativeFenceFDANDROID");
		if (createSync && destroySync && waitSync && has(ext, "EGL_KHR_fence_sync"))
			fallback = Mode::Khr;
		else if (core15)
			fallback = Mode::Core;
		if (createSync && destroySync && dupFence && has(ext, "EGL_ANDROID_native_fence_sync"))
			mode = Mode::Native;
		else
			mode = fallback;
		return mode != Mode::None || error("no EGL fence support");
	}

	bool initTarget(unsigned width, unsigned height)
	{
		const auto attach = extension<PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC>(
				"glEGLImageTargetRenderbufferStorageOES");
		const char *ext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
		if (!attach || !has(ext, "GL_OES_EGL_image"))
			return error("GL_OES_EGL_image unavailable");
		GLint limit = 0;
		glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &limit);
		stride = (width + 63) & ~63U;
		if (limit <= 0 || stride > unsigned(limit) || height > unsigned(limit)
				|| stride > INT_MAX / 4 || height > PTRDIFF_MAX / 4 / stride)
			return error("target exceeds renderbuffer or address limits");
		maxWidth = width;
		maxHeight = height;
		bytes = size_t(stride) * height * 4;
		pixels.reset(new (std::nothrow) uint32_t[size_t(width) * height]);
		if (!pixels)
			return error("cannot allocate CPU frame");

		int heap = ::open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
		if (heap < 0)
			return sysError("open system DMA heap");
		dma_heap_allocation_data allocation{};
		allocation.len = bytes;
		allocation.fd_flags = O_CLOEXEC | O_RDWR;
		const int rc = ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &allocation);
		if (rc < 0)
			sysError("DMA_HEAP_IOCTL_ALLOC");
		::close(heap);
		if (rc < 0)
			return false;
		dma = int(allocation.fd);
		mapping = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, dma, 0);
		if (mapping == MAP_FAILED)
			return sysError("mmap DMA-BUF");

		const EGLAttrib attrs[] = {
			EGL_WIDTH, EGLAttrib(stride), EGL_HEIGHT, EGLAttrib(height),
			EGL_LINUX_DRM_FOURCC_EXT, argb8888,
			EGL_DMA_BUF_PLANE0_FD_EXT, dma, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
			EGL_DMA_BUF_PLANE0_PITCH_EXT, EGLAttrib(stride * 4), EGL_NONE
		};
		image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
		if (!image)
			return eglError("import DMA-BUF");
		GLuint color, depth;
		glGenFramebuffers(1, &fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glGenRenderbuffers(1, &color);
		glBindRenderbuffer(GL_RENDERBUFFER, color);
		attach(GL_RENDERBUFFER, image);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
		glGenRenderbuffers(1, &depth);
		glBindRenderbuffer(GL_RENDERBUFFER, depth);
		glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, GLsizei(stride), GLsizei(height));
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
		glBindRenderbuffer(GL_RENDERBUFFER, 0);
		glViewport(0, 0, GLsizei(width), GLsizei(height));
		return (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE
				&& glGetError() == GL_NO_ERROR) || error("incomplete DMA-BUF framebuffer");
	}

	bool init(const char *path, unsigned width, unsigned height)
	{
		if (!initGbm(path))
			return false;
		EGLint major, minor;
		if (!eglInitialize(display, &major, &minor))
			return eglError("eglInitialize");
		const char *ext = eglQueryString(display, EGL_EXTENSIONS);
		if (!has(ext, "EGL_EXT_image_dma_buf_import"))
			return error("DMA-BUF import unavailable");
		if (!initSync(ext, major > 1 || (major == 1 && minor >= 5)))
			return false;
		const EGLint attrs[] = {
			EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE
		};
		EGLConfig config;
		EGLint count;
		if (!eglChooseConfig(display, attrs, &config, 1, &count) || count != 1)
			return eglError("choose GLES3 config");
		if (!binding.enter(display, context, config))
			return false;
		const bool ok = initTarget(width, height);
		return binding.leave(display) && ok;
	}

	bool syncCpu(uint64_t flags) const
	{
		dma_buf_sync sync{flags | DMA_BUF_SYNC_READ};
		int rc;
		do {
			rc = ioctl(dma, DMA_BUF_IOCTL_SYNC, &sync);
		} while (rc < 0 && (errno == EINTR || errno == EAGAIN));
		return rc == 0 || sysError("DMA_BUF_IOCTL_SYNC");
	}
};
Device device;

struct Frame
{
	unsigned width = 0, height = 0;
	float aspect = 0;
	bool bottomLeft = false;
};

// The frontend callback can hold the pixels for an arbitrary time. Never hold
// the reservation mutex during this callback, a GPU wait or a DMA-BUF access.
std::mutex imageMutex;
Frame unread;

bool copyFrame(const Frame& frame)
{
	if (!device.syncCpu(DMA_BUF_SYNC_START))
		return false;
	std::lock_guard<std::mutex> lock(imageMutex);
	const auto *src = static_cast<const uint32_t *>(device.mapping);
	for (unsigned y = 0; y < frame.height; ++y)
	{
		size_t row = frame.bottomLeft ? frame.height - 1 - y : y;
		std::memcpy(device.pixels.get() + row * frame.width, src + size_t(y) * device.stride,
				size_t(frame.width) * 4);
	}
	if (!device.syncCpu(DMA_BUF_SYNC_END))
	{
		unread = {};
		return false;
	}
	unread = frame;
	return true;
}

struct Job
{
	Frame frame;
	int fd = -1;
	EGLSyncKHR sync = EGL_NO_SYNC_KHR;

	bool insertFence()
	{
		if (!binding.depth || eglGetCurrentContext() != device.context)
			return error("submit without current GL context");
		if (mode == Mode::Native)
		{
			const EGLint attrs[] = {
				EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE
			};
			EGLSyncKHR native = device.createSync(device.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
			EGLint reason;
			if (native)
			{
				glFlush();
				fd = device.dupFence(device.display, native);
				reason = fd < 0 ? eglGetError() : EGL_SUCCESS;
				if (!device.destroySync(device.display, native))
					return eglError("destroy native fence");
				if (fd >= 0)
					return true;
			}
			else
				reason = eglGetError();
			if (reason == EGL_CONTEXT_LOST || device.fallback == Mode::None)
				return eglError("export native fence", reason);
			mode = device.fallback;
			std::fprintf(stderr, "Flycast EGL: native fence export failed (%#x), using %s\n",
					reason, syncMode());
		}
		sync = mode == Mode::Khr
				? device.createSync(device.display, EGL_SYNC_FENCE_KHR, nullptr)
				: eglCreateSync(device.display, EGL_SYNC_FENCE, nullptr);
		if (!sync)
			return eglError("create EGL fence");
		glFlush();
		return true;
	}

	bool waitEgl() const
	{
		EGLint rc = mode == Mode::Khr
				? device.waitSync(device.display, sync, 0, gpuTimeoutNs)
				: eglClientWaitSync(device.display, sync, 0, gpuTimeoutNs);
		if (rc == EGL_FALSE)
			return eglError("wait EGL fence");
		return rc == EGL_CONDITION_SATISFIED_KHR || error("GPU fence timeout");
	}

	bool release()
	{
		if (fd >= 0)
			::close(fd);
		if (!sync)
			return true;
		bool ok = mode == Mode::Khr ? device.destroySync(device.display, sync)
				: eglDestroySync(device.display, sync);
		return ok || eglError("destroy EGL fence");
	}
};

enum class State { Closed, Running, Failed };
enum class Slot { Free, Reserved, Submitting, Pending };
std::atomic<State> state{State::Closed};
std::mutex slotMutex;
std::condition_variable changed;
Slot slot = Slot::Free;
Job pending;
int epollFd = -1, wakeFd = -1;
pthread_t waiter;
bool started = false;

void failLocked()
{
	state = State::Failed;
	changed.notify_all();
}

void fail()
{
	std::lock_guard<std::mutex> lock(slotMutex);
	failLocked();
}

void finish(bool ok)
{
	std::lock_guard<std::mutex> lock(slotMutex);
	if (!ok)
		state = State::Failed;
	slot = Slot::Free;
	changed.notify_all();
}

bool watch(int fd)
{
	epoll_event event{};
	event.events = EPOLLIN;
	event.data.fd = fd;
	return epoll_ctl(epollFd, EPOLL_CTL_ADD, fd, &event) == 0 || sysError("epoll add");
}

bool wake()
{
	int rc;
	do {
		rc = eventfd_write(wakeFd, 1);
	} while (rc < 0 && errno == EINTR);
	return rc == 0 || sysError("eventfd write");
}

bool consumeWake()
{
	eventfd_t value;
	int rc;
	do {
		rc = eventfd_read(wakeFd, &value);
	} while (rc < 0 && errno == EINTR);
	return rc == 0 || sysError("eventfd read");
}

bool waitNative(int fd, const epoll_event *events, int count)
{
	using namespace std::chrono;
	// A fast GPU can signal before the submitter writes the eventfd. Consume
	// both in either order; only the sync_file can prove completion.
	uint32_t flags = 0;
	for (int i = 0; i < count; ++i)
		if (events[i].data.fd == fd)
			flags = events[i].events;
	if (!flags)
	{
		const auto deadline = steady_clock::now() + milliseconds(gpuTimeoutMs);
		epoll_event event;
		int rc;
		do {
			auto ms = ceil<milliseconds>(deadline - steady_clock::now()).count();
			rc = ms > 0 ? epoll_wait(epollFd, &event, 1, int(ms)) : 0;
		} while (rc < 0 && errno == EINTR);
		if (rc < 0)
			return sysError("epoll wait fence");
		if (!rc || event.data.fd != fd)
			return error("GPU fence timeout or unexpected wake");
		flags = event.events;
	}
	if (!(flags & EPOLLIN) || (flags & (EPOLLERR | EPOLLHUP)))
		return error("native fence error");
	sync_file_info info{};
	int rc;
	do {
		rc = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
	} while (rc < 0 && errno == EINTR);
	if (rc < 0)
		return errno == ENOTTY || sysError("SYNC_IOC_FILE_INFO");
	return info.status > 0 || error("GPU reported a failed fence");
}

void *waitLoop(void *)
{
	for (;;)
	{
		epoll_event events[2];
		int count;
		do {
			count = epoll_wait(epollFd, events, 2, -1);
		} while (count < 0 && errno == EINTR);
		Job job;
		bool ok;
		{
			// Publication, epoll registration and eventfd write are one critical
			// section. Even if the fence woke us first, its wake is now readable.
			std::lock_guard<std::mutex> lock(slotMutex);
			ok = count < 0 ? sysError("epoll wait submission") : consumeWake();
			if (!ok)
				failLocked();
			if (slot != Slot::Pending) // close() wakes the idle waiter after drain
				break;
			job = pending;
			pending = {};
		}
		if (job.fd >= 0)
		{
			ok = ok && waitNative(job.fd, events, count);
			if (epoll_ctl(epollFd, EPOLL_CTL_DEL, job.fd, nullptr) < 0)
				ok = sysError("epoll remove fence");
		}
		else
			ok = ok && job.waitEgl();
		ok = job.release() && ok;
		if (ok && job.frame.width)
			ok = copyFrame(job.frame);
		finish(ok);
		if (!ok)
			break;
	}
	eglReleaseThread();
	return nullptr;
}

bool startWaiter()
{
	epollFd = epoll_create1(EPOLL_CLOEXEC);
	if (epollFd < 0)
		return sysError("epoll_create1");
	wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (wakeFd < 0)
		return sysError("eventfd");
	if (!watch(wakeFd))
		return false;
	std::lock_guard<std::mutex> lock(slotMutex);
	int rc = pthread_create(&waiter, nullptr, waitLoop, nullptr);
	if (rc != 0)
		return error(std::strerror(rc));
	started = true;
	state = State::Running;
	return true;
}

void issue(Frame frame, bool cancel)
{
	const bool invalid = !cancel && (!frame.width || !frame.height
			|| frame.width > device.maxWidth || frame.height > device.maxHeight);
	if (invalid)
	{
		error("invalid frame dimensions");
		frame = {}; // Still fence any writes before reporting the failure.
	}
	{
		std::lock_guard<std::mutex> lock(slotMutex);
		if (slot != Slot::Reserved)
		{
			if (!cancel && ready())
			{
				error("submit without a reservation");
				failLocked();
			}
			return;
		}
		if (!ready() || (cancel && !binding.depth))
		{
			slot = Slot::Free;
			changed.notify_all();
			return;
		}
		slot = Slot::Submitting;
	}

	Job job{frame};
	bool ok = job.insertFence();
	if (ok)
	{
		GLenum status = glGetError();
		if (status == GL_CONTEXT_LOST_KHR || status == GL_OUT_OF_MEMORY)
			ok = error("GL context lost or out of memory");
	}
	if (ok)
	{
		std::lock_guard<std::mutex> lock(slotMutex);
		if (ready() && (job.fd < 0 || watch(job.fd)))
		{
			if (wake())
			{
				pending = job;
				slot = Slot::Pending;
				if (invalid)
					failLocked();
				return;
			}
			if (job.fd >= 0)
				epoll_ctl(epollFd, EPOLL_CTL_DEL, job.fd, nullptr);
		}
	}
	job.release();
	finish(false);
}
} // namespace

bool open(unsigned maxWidth, unsigned maxHeight)
{
	close();
	if (!maxWidth || !maxHeight || maxWidth > INT_MAX / 4 || maxHeight > INT_MAX)
	{
		fail();
		return error("invalid target dimensions");
	}
	glob_t nodes{};
	bool ok = false;
	if (glob("/dev/dri/renderD*", 0, nullptr, &nodes) == 0)
	{
		for (size_t i = 0; i < nodes.gl_pathc; ++i)
		{
			if (device.init(nodes.gl_pathv[i], maxWidth, maxHeight))
			{
				ok = startWaiter();
				break;
			}
			device.destroy();
		}
	}
	else
		error("no DRM render nodes");
	globfree(&nodes);
	if (!ok)
	{
		close();
		fail();
	}
	return ok;
}

void close()
{
	{
		std::lock_guard<std::mutex> lock(slotMutex);
		state = State::Closed;
		changed.notify_all();
	}
	drain(true);
	if (started)
	{
		wake();
		pthread_join(waiter, nullptr);
		started = false;
	}
	if (wakeFd >= 0)
		::close(wakeFd);
	if (epollFd >= 0)
		::close(epollFd);
	wakeFd = epollFd = -1;
	device.destroy();
}

bool ready()
{
	return state == State::Running;
}

bool failed()
{
	return state == State::Failed;
}

const char *syncMode()
{
	switch (mode.load())
	{
	case Mode::Native: return "native-fd+epoll+eventfd";
	case Mode::Khr: return "EGL_KHR_fence_sync";
	case Mode::Core: return "EGL 1.5 fence";
	default: return "none";
	}
}

bool bind()
{
	// Allow context_destroy after a fence or DMA failure.
	if (!device.context || !binding.enter(device.display, device.context))
	{
		fail();
		return false;
	}
	return true;
}

void unbind()
{
	if (!binding.leave(device.display))
		fail();
}

uintptr_t framebuffer()
{
	return device.fbo;
}

retro_proc_address_t proc(const char *symbol)
{
	if (!symbol)
		return nullptr;
	auto addr = eglGetProcAddress(symbol);
	return addr ? addr : reinterpret_cast<retro_proc_address_t>(dlsym(RTLD_DEFAULT, symbol));
}

bool tryReserve()
{
	std::unique_lock<std::mutex> lock(slotMutex, std::try_to_lock);
	if (!lock || slot != Slot::Free || !ready())
		return false;
	slot = Slot::Reserved;
	return true;
}

void waitReserve()
{
	std::unique_lock<std::mutex> lock(slotMutex);
	changed.wait(lock, [] { return slot == Slot::Free || !ready(); });
	if (ready())
		slot = Slot::Reserved;
}

void cancelReservation()
{
	// A partially rendered frame still needs a fence. An empty job has no
	// CPU readback and cannot replace a previously completed image.
	issue({}, true);
}

void submit(unsigned width, unsigned height, float aspect, bool bottomLeft)
{
	issue({width, height, aspect, bottomLeft}, false);
}

void drain(bool discard)
{
	{
		std::unique_lock<std::mutex> lock(slotMutex);
		// Once the queue has stopped a bare reservation has no GL work.
		if (slot == Slot::Reserved)
		{
			slot = Slot::Free;
			changed.notify_all();
		}
		changed.wait(lock, [] { return slot == Slot::Free; });
	}
	if (discard)
	{
		std::lock_guard<std::mutex> lock(imageMutex);
		unread = {};
	}
}

bool present(retro_video_refresh_t cb, unsigned& width, unsigned& height, float& aspect)
{
	std::lock_guard<std::mutex> lock(imageMutex);
	if (!cb || !unread.width || !ready())
		return false;
	width = unread.width;
	height = unread.height;
	aspect = unread.aspect;
	unread = {};
	cb(device.pixels.get(), width, height, size_t(width) * 4);
	return true;
}
} // namespace fcvideo

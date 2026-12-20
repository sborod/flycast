// SPDX-License-Identifier: GPL-2.0-or-later
// Run with sh egl_tests/run.sh. Mesa supplies real contexts, GLES and KHR
// fences. Only the device, DMA-BUF import and native sync_file are simulated.
#include "../egl_backend.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <glob.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/sync_file.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>

namespace
{
using namespace std::chrono_literals;
enum class Driver { Khr, Native, RejectExport, RejectImport };
Driver driver;
constexpr unsigned maxWidth = 65, maxHeight = 7, stride = 128;
int dma, native, devices, images, allocations;
bool delayed, badFence, badEnd;
std::atomic<int> starts, ends, waits;
std::promise<void> *cpuStarted;

void attach(GLenum target, void *image)
{
	assert(image == &dma);
	glRenderbufferStorage(target, GL_RGBA8, stride, maxHeight);
}

template<typename T>
T real(const char *name);

EGLSyncKHR create(EGLDisplay dpy, EGLenum type, const EGLint *attrs)
{
	if (type == EGL_SYNC_NATIVE_FENCE_ANDROID)
		return &native;
	return real<PFNEGLCREATESYNCKHRPROC>("eglCreateSyncKHR")(dpy, type, attrs);
}

EGLBoolean destroy(EGLDisplay dpy, EGLSyncKHR sync)
{
	if (sync == &native)
		return EGL_TRUE;
	return real<PFNEGLDESTROYSYNCKHRPROC>("eglDestroySyncKHR")(dpy, sync);
}

EGLint wait(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout)
{
	assert(eglGetCurrentContext() == EGL_NO_CONTEXT && !flags && timeout >= 1000000000ULL);
	++waits;
	return real<PFNEGLCLIENTWAITSYNCKHRPROC>("eglClientWaitSyncKHR")(dpy, sync, flags, timeout);
}

EGLint exportFd(EGLDisplay, EGLSyncKHR sync)
{
	assert(sync == &native);
	if (driver == Driver::RejectExport)
		return EGL_NO_NATIVE_FENCE_FD_ANDROID;
	native = eventfd(delayed ? 0 : 1, EFD_CLOEXEC | EFD_NONBLOCK);
	assert(native >= 0);
	return native;
}
} // namespace

extern "C"
{
void *gbm_create_device(int fd)
{
	assert(fd >= 0 && !devices);
	++devices;
	return &devices;
}

void gbm_device_destroy(void *device)
{
	assert(device == &devices && devices == 1);
	--devices;
}

int __real_glob(const char *, int, int (*)(const char *, int), glob_t *);
int __wrap_glob(const char *pattern, int flags, int (*err)(const char *, int), glob_t *nodes)
{
	assert(!std::strcmp(pattern, "/dev/dri/renderD*"));
	return __real_glob("/dev/null", flags, err, nodes);
}

int __real_open(const char *, int, ...);
int __wrap_open(const char *path, int flags, ...)
{
	assert(!std::strcmp(path, "/dev/null") || !std::strcmp(path, "/dev/dma_heap/system"));
	return __real_open("/dev/null", flags);
}

int __wrap_ioctl(int fd, unsigned long op, ...)
{
	va_list args;
	va_start(args, op);
	if (op == DMA_HEAP_IOCTL_ALLOC)
	{
		auto *a = va_arg(args, dma_heap_allocation_data *);
		assert(a->len == stride * maxHeight * 4);
		dma = memfd_create("test-dma", MFD_CLOEXEC);
		assert(dma >= 0 && ftruncate(dma, a->len) == 0);
		a->fd = dma;
		++allocations;
	}
	else if (op == SYNC_IOC_FILE_INFO)
	{
		assert(fd == native && eglGetCurrentContext() == EGL_NO_CONTEXT);
		va_arg(args, sync_file_info *)->status = badFence ? -1 : 1;
	}
	else
	{
		assert(fd == dma && op == DMA_BUF_IOCTL_SYNC && eglGetCurrentContext() == EGL_NO_CONTEXT);
		const auto flags = va_arg(args, dma_buf_sync *)->flags;
		if (flags == (DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ))
		{
			++starts;
			if (cpuStarted)
				cpuStarted->set_value();
		}
		else
		{
			assert(flags == (DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ));
			++ends;
			if (badEnd)
			{
				va_end(args);
				errno = EIO;
				return -1;
			}
		}
	}
	va_end(args);
	return 0;
}

EGLDisplay __wrap_eglGetPlatformDisplay(EGLenum platform, void *dev, const EGLAttrib *)
{
	assert(platform == EGL_PLATFORM_GBM_KHR && dev == &devices);
	return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

const char *__wrap_eglQueryString(EGLDisplay, EGLint name)
{
	assert(name == EGL_EXTENSIONS);
	return driver == Driver::Khr ? "EGL_EXT_image_dma_buf_import EGL_KHR_fence_sync"
			: "EGL_EXT_image_dma_buf_import EGL_KHR_fence_sync EGL_ANDROID_native_fence_sync";
}

EGLImage __wrap_eglCreateImage(EGLDisplay, EGLContext ctx, EGLenum target, EGLClientBuffer,
		const EGLAttrib *attrs)
{
	assert(!ctx && target == EGL_LINUX_DMA_BUF_EXT);
	assert(attrs[1] == stride && attrs[3] == maxHeight && attrs[5] == 0x34325241);
	assert(attrs[7] == dma && attrs[9] == 0 && attrs[11] == stride * 4);
	if (driver == Driver::RejectImport)
		return EGL_NO_IMAGE;
	++images;
	return &dma;
}

EGLBoolean __wrap_eglDestroyImage(EGLDisplay, EGLImage image)
{
	assert(image == &dma && images == 1);
	--images;
	return EGL_TRUE;
}

retro_proc_address_t __real_eglGetProcAddress(const char *);
retro_proc_address_t __wrap_eglGetProcAddress(const char *name)
{
	if (!std::strcmp(name, "glEGLImageTargetRenderbufferStorageOES"))
		return reinterpret_cast<retro_proc_address_t>(attach);
	if (!std::strcmp(name, "eglCreateSyncKHR"))
		return reinterpret_cast<retro_proc_address_t>(create);
	if (!std::strcmp(name, "eglDestroySyncKHR"))
		return reinterpret_cast<retro_proc_address_t>(destroy);
	if (!std::strcmp(name, "eglClientWaitSyncKHR"))
		return reinterpret_cast<retro_proc_address_t>(wait);
	if (!std::strcmp(name, "eglDupNativeFenceFDANDROID"))
		return reinterpret_cast<retro_proc_address_t>(exportFd);
	return __real_eglGetProcAddress(name);
}
} // extern "C"

namespace
{
template<typename T>
T real(const char *name)
{
	return reinterpret_cast<T>(__real_eglGetProcAddress(name));
}

int fdCount()
{
	glob_t list{};
	assert(__real_glob("/proc/self/fd/*", 0, nullptr, &list) == 0);
	int count = list.gl_pathc;
	globfree(&list);
	return count;
}

void start(Driver kind)
{
	driver = kind;
	delayed = badFence = badEnd = false;
	allocations = starts = ends = waits = 0;
	assert(fcvideo::open(maxWidth, maxHeight));
	assert(fcvideo::ready() && !fcvideo::failed() && allocations == 1);
	assert(fcvideo::framebuffer() && fcvideo::proc("glViewport"));
}

void stop()
{
	fcvideo::close();
	assert(!fcvideo::ready() && !fcvideo::tryReserve() && !fcvideo::framebuffer());
	assert(!devices && !images && starts == ends);
}

void draw(unsigned value, bool flip)
{
	assert(fcvideo::bind());
	GLint fbo;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
	assert(GLuint(fbo) == fcvideo::framebuffer());
	glClear(GL_COLOR_BUFFER_BIT);
	uint32_t rows[stride * maxHeight];
	for (unsigned i = 0; i < stride * maxHeight; ++i)
		rows[i] = value + i;
	assert(pwrite(dma, rows, sizeof rows, 0) == ssize_t(sizeof rows));
	fcvideo::submit(63, 5, 1.25f, flip);
	fcvideo::unbind();
}

unsigned width, height, expected;
float aspect;
bool bottomLeft;
int callbacks;

void receive(const void *pixels, unsigned w, unsigned h, size_t pitch)
{
	// The integration sends geometry from inside the video callback.
	assert(width == 63 && height == 5 && aspect == 1.25f);
	assert(w == width && h == height && pitch == w * 4);
	if (cpuStarted)
	{
		auto copying = cpuStarted->get_future();
		assert(eventfd_write(native, 1) == 0);
		assert(copying.wait_for(2s) == std::future_status::ready);
		assert(!fcvideo::tryReserve());
	}
	for (unsigned y = 0; y < h; ++y)
		for (unsigned x = 0; x < w; ++x)
			assert(static_cast<const uint32_t *>(pixels)[y * w + x]
					== expected + (bottomLeft ? h - 1 - y : y) * stride + x);
	++callbacks;
}

void check(unsigned value, bool flip)
{
	width = height = 0;
	aspect = 0;
	expected = value;
	bottomLeft = flip;
	int before = callbacks;
	assert(fcvideo::present(receive, width, height, aspect));
	assert(callbacks == before + 1);
}

void empty()
{
	width = height = 77;
	aspect = 3.f;
	assert(!fcvideo::present(receive, width, height, aspect));
	assert(width == 77 && height == 77 && aspect == 3.f);
}

void contexts()
{
	// A second display lets the frontend keep its own draw and read surfaces
	// throughout init, render-thread handoff, teardown and a failed open.
	EGLDeviceEXT dev;
	EGLint count;
	assert(real<PFNEGLQUERYDEVICESEXTPROC>("eglQueryDevicesEXT")(1, &dev, &count) && count == 1);
	EGLDisplay dpy = real<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT")(
			EGL_PLATFORM_DEVICE_EXT, dev, nullptr);
	assert(dpy && eglInitialize(dpy, nullptr, nullptr) && eglBindAPI(EGL_OPENGL_API));
	EGLConfig config;
	const EGLint cfg[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
	assert(eglChooseConfig(dpy, cfg, &config, 1, &count) && count == 1);
	EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, nullptr);
	const EGLint attrs[] = { EGL_WIDTH, 8, EGL_HEIGHT, 8, EGL_NONE };
	EGLSurface drawSurface = eglCreatePbufferSurface(dpy, config, attrs);
	EGLSurface readSurface = eglCreatePbufferSurface(dpy, config, attrs);
	assert(ctx && drawSurface && readSurface && eglMakeCurrent(dpy, drawSurface, readSurface, ctx));
	const auto restored = [&] {
		assert(eglQueryAPI() == EGL_OPENGL_API && eglGetCurrentContext() == ctx);
		assert(eglGetCurrentDisplay() == dpy && eglGetCurrentSurface(EGL_DRAW) == drawSurface);
		assert(eglGetCurrentSurface(EGL_READ) == readSurface);
	};
	driver = Driver::RejectImport;
	assert(!fcvideo::open(maxWidth, maxHeight) && fcvideo::failed() && !devices && !images);
	restored();
	start(Driver::Khr);
	restored();
	assert(fcvideo::bind() && fcvideo::bind());
	fcvideo::unbind();
	assert(eglGetCurrentContext() != ctx && eglQueryAPI() == EGL_OPENGL_ES_API);
	fcvideo::unbind();
	restored();
	assert(fcvideo::tryReserve());
	std::thread owner([] {
		draw(10, true);
		assert(eglGetCurrentContext() == EGL_NO_CONTEXT);
	});
	owner.join();
	fcvideo::drain(false);
	assert(waits == 1);
	check(10, true);
	empty();
	stop();
	restored();
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglDestroySurface(dpy, drawSurface);
	eglDestroySurface(dpy, readSurface);
	eglTerminate(dpy);
	assert(eglBindAPI(EGL_OPENGL_ES_API));
}

void frames()
{
	start(Driver::Native);
	empty();
	assert(fcvideo::tryReserve() && !fcvideo::tryReserve());
	fcvideo::cancelReservation();
	assert(fcvideo::tryReserve());
	draw(20, false);
	fcvideo::drain(false);
	assert(fcvideo::tryReserve() && fcvideo::bind());
	delayed = true;
	fcvideo::cancelReservation();
	fcvideo::unbind();
	assert(!fcvideo::tryReserve());
	auto next = std::async(std::launch::async, fcvideo::waitReserve);
	assert(next.wait_for(30ms) == std::future_status::timeout);
	assert(eventfd_write(native, 1) == 0);
	next.get();
	assert(!fcvideo::tryReserve() && starts == 1);
	std::promise<void> copying;
	cpuStarted = &copying;
	draw(30, true);
	assert(!fcvideo::tryReserve());
	check(20, false); // releases the delayed GPU while holding the old pixels
	fcvideo::drain(false);
	cpuStarted = nullptr;
	check(30, true);
	empty();
	delayed = false;
	for (unsigned i = 1; i <= 256; ++i)
	{
		fcvideo::waitReserve();
		assert(fcvideo::ready());
		draw(i, false);
	}
	fcvideo::drain(false);
	check(256, false);
	assert(starts == 258 && allocations == 1);
	assert(fcvideo::tryReserve());
	delayed = true;
	draw(40, false);
	auto discard = std::async(std::launch::async, fcvideo::drain, true);
	assert(discard.wait_for(30ms) == std::future_status::timeout);
	assert(eventfd_write(native, 1) == 0);
	discard.get();
	empty();
	stop();
}

void failures()
{
	start(Driver::RejectExport);
	assert(fcvideo::tryReserve());
	draw(51, false);
	fcvideo::drain(false);
	assert(!std::strcmp(fcvideo::syncMode(), "EGL_KHR_fence_sync") && waits == 1);
	check(51, false);
	stop();

	start(Driver::Native);
	delayed = badFence = true;
	assert(fcvideo::tryReserve());
	draw(52, false);
	auto next = std::async(std::launch::async, fcvideo::waitReserve);
	assert(next.wait_for(30ms) == std::future_status::timeout);
	assert(eventfd_write(native, 1) == 0);
	next.get();
	assert(fcvideo::failed() && starts == 0 && !fcvideo::tryReserve());
	empty();
	stop();

	start(Driver::Khr);
	badEnd = true;
	assert(fcvideo::tryReserve());
	draw(53, true);
	fcvideo::drain(false);
	assert(fcvideo::failed() && starts == 1);
	empty();
	stop();

	start(Driver::Khr);
	assert(fcvideo::tryReserve() && fcvideo::bind());
	assert(eglMakeCurrent(eglGetCurrentDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
	fcvideo::submit(63, 5, 1.25f, false);
	fcvideo::unbind();
	fcvideo::waitReserve();
	assert(fcvideo::failed() && starts == 0);
	stop();

	start(Driver::Native);
	delayed = true;
	assert(fcvideo::tryReserve() && fcvideo::bind());
	fcvideo::submit(maxWidth + 1, 5, 1.25f, false); // fits the stride but exceeds the requested width
	fcvideo::unbind();
	assert(fcvideo::failed() && !fcvideo::tryReserve());
	auto draining = std::async(std::launch::async, fcvideo::drain, false);
	assert(draining.wait_for(30ms) == std::future_status::timeout);
	assert(eventfd_write(native, 1) == 0);
	draining.get();
	assert(starts == 0);
	stop();

	start(Driver::Native);
	delayed = true;
	assert(fcvideo::tryReserve());
	draw(54, true); // no completion signal: the emergency timeout must wake SH4
	fcvideo::waitReserve();
	assert(fcvideo::failed() && starts == 0);
	stop();
}
} // namespace

int main()
{
	alarm(30);
	assert(!fcvideo::open(0, 0) && fcvideo::failed());
	contexts();
	const int before = fdCount();
	frames();
	failures();
	assert(fdCount() == before);
	std::puts("PASS: EGL bindings, native/KHR waits, reservations, XRGB8888, drain, failures and cleanup");
}

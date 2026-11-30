// SPDX-License-Identifier: GPL-2.0-only
/*
 * libEGL.so.1 proxy in front of the L4T R16 NVIDIA libEGL, adding what newer
 * EGL users (wlroots) need on top of its EGL 1.4. It goes ahead of the blobs
 * in LD_LIBRARY_PATH and loads the real libEGL by path: $NVEGL_LIBRARY, or
 * ../lib/libEGL.so.1 next to its own directory.
 *
 * Everything is forwarded, except:
 *  - EGL_EXT_platform_base, with the GBM platform (EGL_KHR_platform_gbm,
 *    EGL_MESA_platform_gbm): the display of a gbm_device is the blob's
 *    eglGetDisplay() of it, and its windows are gbm_surfaces, both of which
 *    the headless libnvwsi handles. The client extensions are reported by
 *    eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS), which the blob fails.
 *  - eglGetProcAddress() gives the proxy's functions for what it exports.
 *
 * Errors of the proxy's own are reported by eglGetError() until the next
 * forwarded call.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#define EXPORT __attribute__((visibility("default")))

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif

static const char client_extensions[] =
	"EGL_EXT_client_extensions "
	"EGL_EXT_platform_base "
	"EGL_KHR_platform_gbm "
	"EGL_MESA_platform_gbm";

static void *real;
static __thread EGLint proxy_error = EGL_SUCCESS;

/* NVEGL_DEBUG=1 traces the proxy's own work to stderr */
#define TRACE(fmt, ...) do {						\
	if (getenv("NVEGL_DEBUG"))					\
		fprintf(stderr, "nvegl: %s" fmt "\n", __func__,	\
			##__VA_ARGS__);					\
} while (0)

static void *real_sym(const char *name)
{
	void *sym;

	if (!real) {
		const char *path = getenv("NVEGL_LIBRARY");
		char buf[PATH_MAX];
		Dl_info info;

		if (!path && dladdr((void *)real_sym, &info) &&
		    snprintf(buf, sizeof(buf), "%s", info.dli_fname) <
		    (int)sizeof(buf)) {
			static char def[PATH_MAX];

			snprintf(def, sizeof(def), "%s/../lib/libEGL.so.1",
				 dirname(buf));
			path = def;
		}
		real = path ? dlopen(path, RTLD_NOW | RTLD_LOCAL) : NULL;
		if (!real) {
			fprintf(stderr, "nvegl: can't load the NVIDIA libEGL %s: %s\n",
				path ? path : "", dlerror());
			abort();
		}
		TRACE("(%s): NVIDIA libEGL %s", name, path);
	}

	sym = dlsym(real, name);
	if (!sym) {
		fprintf(stderr, "nvegl: NVIDIA libEGL lacks %s\n", name);
		abort();
	}
	return sym;
}

static EGLBoolean fail(EGLint error)
{
	proxy_error = error;
	return EGL_FALSE;
}

/* Forwards a function, resolving it at its first call. */
#define FORWARD(ret, name, params, args)				\
	EXPORT ret name params						\
	{								\
		static ret (*fn) params;				\
									\
		if (!fn)						\
			fn = real_sym(#name);				\
		proxy_error = EGL_SUCCESS;				\
		return fn args;						\
	}

FORWARD(EGLDisplay, eglGetDisplay, (EGLNativeDisplayType native), (native))
FORWARD(EGLBoolean, eglInitialize, (EGLDisplay dpy, EGLint *major, EGLint *minor),
	(dpy, major, minor))
FORWARD(EGLBoolean, eglTerminate, (EGLDisplay dpy), (dpy))
FORWARD(EGLBoolean, eglGetConfigs, (EGLDisplay dpy, EGLConfig *configs,
	EGLint size, EGLint *num), (dpy, configs, size, num))
FORWARD(EGLBoolean, eglChooseConfig, (EGLDisplay dpy, const EGLint *attribs,
	EGLConfig *configs, EGLint size, EGLint *num),
	(dpy, attribs, configs, size, num))
FORWARD(EGLBoolean, eglGetConfigAttrib, (EGLDisplay dpy, EGLConfig config,
	EGLint attrib, EGLint *value), (dpy, config, attrib, value))
FORWARD(EGLSurface, eglCreateWindowSurface, (EGLDisplay dpy, EGLConfig config,
	EGLNativeWindowType win, const EGLint *attribs),
	(dpy, config, win, attribs))
FORWARD(EGLSurface, eglCreatePbufferSurface, (EGLDisplay dpy, EGLConfig config,
	const EGLint *attribs), (dpy, config, attribs))
FORWARD(EGLSurface, eglCreatePixmapSurface, (EGLDisplay dpy, EGLConfig config,
	EGLNativePixmapType pixmap, const EGLint *attribs),
	(dpy, config, pixmap, attribs))
FORWARD(EGLBoolean, eglDestroySurface, (EGLDisplay dpy, EGLSurface surface),
	(dpy, surface))
FORWARD(EGLBoolean, eglQuerySurface, (EGLDisplay dpy, EGLSurface surface,
	EGLint attrib, EGLint *value), (dpy, surface, attrib, value))
FORWARD(EGLBoolean, eglBindAPI, (EGLenum api), (api))
FORWARD(EGLenum, eglQueryAPI, (void), ())
FORWARD(EGLBoolean, eglWaitClient, (void), ())
FORWARD(EGLBoolean, eglReleaseThread, (void), ())
FORWARD(EGLSurface, eglCreatePbufferFromClientBuffer, (EGLDisplay dpy,
	EGLenum type, EGLClientBuffer buffer, EGLConfig config,
	const EGLint *attribs), (dpy, type, buffer, config, attribs))
FORWARD(EGLBoolean, eglSurfaceAttrib, (EGLDisplay dpy, EGLSurface surface,
	EGLint attrib, EGLint value), (dpy, surface, attrib, value))
FORWARD(EGLBoolean, eglBindTexImage, (EGLDisplay dpy, EGLSurface surface,
	EGLint buffer), (dpy, surface, buffer))
FORWARD(EGLBoolean, eglReleaseTexImage, (EGLDisplay dpy, EGLSurface surface,
	EGLint buffer), (dpy, surface, buffer))
FORWARD(EGLBoolean, eglSwapInterval, (EGLDisplay dpy, EGLint interval),
	(dpy, interval))
FORWARD(EGLContext, eglCreateContext, (EGLDisplay dpy, EGLConfig config,
	EGLContext share, const EGLint *attribs), (dpy, config, share, attribs))
FORWARD(EGLBoolean, eglDestroyContext, (EGLDisplay dpy, EGLContext ctx),
	(dpy, ctx))
FORWARD(EGLBoolean, eglMakeCurrent, (EGLDisplay dpy, EGLSurface draw,
	EGLSurface read, EGLContext ctx), (dpy, draw, read, ctx))
FORWARD(EGLContext, eglGetCurrentContext, (void), ())
FORWARD(EGLSurface, eglGetCurrentSurface, (EGLint readdraw), (readdraw))
FORWARD(EGLDisplay, eglGetCurrentDisplay, (void), ())
FORWARD(EGLBoolean, eglQueryContext, (EGLDisplay dpy, EGLContext ctx,
	EGLint attrib, EGLint *value), (dpy, ctx, attrib, value))
FORWARD(EGLBoolean, eglWaitGL, (void), ())
FORWARD(EGLBoolean, eglWaitNative, (EGLint engine), (engine))
FORWARD(EGLBoolean, eglSwapBuffers, (EGLDisplay dpy, EGLSurface surface),
	(dpy, surface))
FORWARD(EGLBoolean, eglCopyBuffers, (EGLDisplay dpy, EGLSurface surface,
	EGLNativePixmapType target), (dpy, surface, target))

/* not an EGL function, the blob's libraries may look it up in libEGL */
EXPORT void NvEglRegClientApi(void *a, void *b)
{
	static void (*fn)(void *, void *);

	if (!fn)
		fn = real_sym("NvEglRegClientApi");
	fn(a, b);
}

EXPORT EGLint eglGetError(void)
{
	static EGLint (*fn)(void);
	EGLint err = proxy_error;

	if (err != EGL_SUCCESS) {
		proxy_error = EGL_SUCCESS;
		return err;
	}
	if (!fn)
		fn = real_sym("eglGetError");
	return fn();
}

/* The client extensions for EGL_NO_DISPLAY, the rest is the blob's. */
EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
	static const char *(*fn)(EGLDisplay, EGLint);

	if (dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS) {
		proxy_error = EGL_SUCCESS;
		return client_extensions;
	}
	if (!fn)
		fn = real_sym("eglQueryString");
	proxy_error = EGL_SUCCESS;
	return fn(dpy, name);
}

/* EGL_EXT_platform_base */

EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native,
					   const EGLint *attribs)
{
	TRACE("(%#x, %p)", platform, native);
	if (platform != EGL_PLATFORM_GBM_KHR) {
		fail(EGL_BAD_PARAMETER);
		return EGL_NO_DISPLAY;
	}
	/* EGL_KHR_platform_gbm defines no display attributes */
	if (attribs && attribs[0] != EGL_NONE) {
		fail(EGL_BAD_ATTRIBUTE);
		return EGL_NO_DISPLAY;
	}
	/* EGL_DEFAULT_DISPLAY works too, the headless display */
	return eglGetDisplay((EGLNativeDisplayType)native);
}

/* For the GBM platform, native_window is the gbm_surface itself. */
EXPORT EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy,
						    EGLConfig config,
						    void *native_window,
						    const EGLint *attribs)
{
	TRACE("(%p, %p, %p)", dpy, config, native_window);
	return eglCreateWindowSurface(dpy, config,
				      (EGLNativeWindowType)native_window,
				      attribs);
}

/* EGL_KHR_platform_gbm: there are no GBM pixmaps */
EXPORT EGLSurface eglCreatePlatformPixmapSurfaceEXT(EGLDisplay dpy,
						    EGLConfig config,
						    void *native_pixmap,
						    const EGLint *attribs)
{
	TRACE("(%p, %p, %p)", dpy, config, native_pixmap);
	(void)attribs;
	fail(EGL_BAD_PARAMETER);
	return EGL_NO_SURFACE;
}

/* The proxy's functions by name, the blob's for the rest. */
EXPORT __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
	static __eglMustCastToProperFunctionPointerType (*fn)(const char *);
	static void *self;
	Dl_info info;
	void *own;

	proxy_error = EGL_SUCCESS;
	if (!name)
		return NULL;
	/* the proxy's own handle, which looks only at it and its dependencies */
	if (!self && dladdr((void *)eglGetProcAddress, &info))
		self = dlopen(info.dli_fname, RTLD_NOW | RTLD_NOLOAD);
	if (self && !strncmp(name, "egl", 3)) {
		own = dlsym(self, name);
		if (own)
			return (__eglMustCastToProperFunctionPointerType)own;
	}
	if (!fn)
		fn = real_sym("eglGetProcAddress");
	return fn(name);
}

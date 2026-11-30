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
 *  - EGL_KHR_no_config_context, emulated: a context made without a config
 *    gets a GLES2 renderable 8 bit RGB one picked here. That suits users
 *    making it current without surfaces (wlroots); with a surface of a
 *    different config, the blob may refuse it with EGL_BAD_MATCH.
 *  - eglGetProcAddress() gives the proxy's functions for what it exports.
 *
 * Errors of the proxy's own are reported by eglGetError() until the next
 * forwarded call.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#define EXPORT __attribute__((visibility("default")))

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif
#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif

/* added to the blob's display extensions */
static const char display_extensions[] = " EGL_KHR_no_config_context";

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

FORWARD(EGLBoolean, eglMakeCurrent, (EGLDisplay dpy, EGLSurface draw,
	EGLSurface read, EGLContext ctx), (dpy, draw, read, ctx))
FORWARD(EGLContext, eglGetCurrentContext, (void), ())
FORWARD(EGLSurface, eglGetCurrentSurface, (EGLint readdraw), (readdraw))
FORWARD(EGLDisplay, eglGetCurrentDisplay, (void), ())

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

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * The client extensions for EGL_NO_DISPLAY, the display extensions with the
 * proxy's, the rest is the blob's.
 */
EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
	static const char *(*fn)(EGLDisplay, EGLint);
	static struct {
		EGLDisplay dpy;
		char *exts;
	} cache[4];
	const char *exts;
	unsigned int i;

	proxy_error = EGL_SUCCESS;
	if (dpy == EGL_NO_DISPLAY && name == EGL_EXTENSIONS)
		return client_extensions;
	if (!fn)
		fn = real_sym("eglQueryString");
	exts = fn(dpy, name);
	if (!exts || name != EGL_EXTENSIONS)
		return exts;

	/* the strings stay valid as long as the display, keep them */
	pthread_mutex_lock(&lock);
	for (i = 0; i < sizeof(cache) / sizeof(cache[0]); i++) {
		if (cache[i].dpy == dpy || !cache[i].exts) {
			if (!cache[i].exts &&
			    asprintf(&cache[i].exts, "%s%s", exts,
				     display_extensions) < 0)
				cache[i].exts = NULL;
			cache[i].dpy = dpy;
			exts = cache[i].exts ? cache[i].exts : exts;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return exts;
}

/* EGL_KHR_no_config_context: the contexts made without a config */
#define MAX_NO_CONFIG_CONTEXTS 64
static EGLContext no_config_contexts[MAX_NO_CONFIG_CONTEXTS];

static int no_config_context(EGLContext ctx, int add, int remove)
{
	int i, found = 0;

	pthread_mutex_lock(&lock);
	for (i = 0; i < MAX_NO_CONFIG_CONTEXTS; i++) {
		if (no_config_contexts[i] == ctx) {
			found = 1;
			if (remove)
				no_config_contexts[i] = EGL_NO_CONTEXT;
			break;
		}
	}
	for (i = 0; add && !found && i < MAX_NO_CONFIG_CONTEXTS; i++) {
		if (no_config_contexts[i] == EGL_NO_CONTEXT) {
			no_config_contexts[i] = ctx;
			found = 1;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

/* The config for contexts made without one, see the top of the file. */
static EGLConfig pick_config(EGLDisplay dpy)
{
	static const EGLint attribs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	EGLConfig config;
	EGLint n;

	if (!eglChooseConfig(dpy, attribs, &config, 1, &n) || !n)
		return EGL_NO_CONFIG_KHR;
	return config;
}

EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
				   EGLContext share, const EGLint *attribs)
{
	static EGLContext (*fn)(EGLDisplay, EGLConfig, EGLContext,
				const EGLint *);
	int no_config = config == EGL_NO_CONFIG_KHR;
	EGLContext ctx;

	if (!fn)
		fn = real_sym("eglCreateContext");
	if (no_config) {
		config = pick_config(dpy);
		TRACE("(%p): no config, picked %p", dpy, config);
		if (config == EGL_NO_CONFIG_KHR) {
			fail(EGL_BAD_MATCH);
			return EGL_NO_CONTEXT;
		}
	}

	proxy_error = EGL_SUCCESS;
	ctx = fn(dpy, config, share, attribs);
	if (ctx != EGL_NO_CONTEXT && no_config &&
	    !no_config_context(ctx, 1, 0))
		fprintf(stderr, "nvegl: too many contexts without a config\n");
	return ctx;
}

EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLContext);
	EGLBoolean ret;

	if (!fn)
		fn = real_sym("eglDestroyContext");
	proxy_error = EGL_SUCCESS;
	ret = fn(dpy, ctx);
	if (ret)
		no_config_context(ctx, 0, 1);
	return ret;
}

/* EGL_CONFIG_ID is 0 for contexts made without a config */
EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx,
				  EGLint attrib, EGLint *value)
{
	static EGLBoolean (*fn)(EGLDisplay, EGLContext, EGLint, EGLint *);
	EGLBoolean ret;

	if (!fn)
		fn = real_sym("eglQueryContext");
	proxy_error = EGL_SUCCESS;
	ret = fn(dpy, ctx, attrib, value);
	if (ret && attrib == EGL_CONFIG_ID && no_config_context(ctx, 0, 0))
		*value = 0;
	return ret;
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

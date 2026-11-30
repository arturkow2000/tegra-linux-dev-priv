// SPDX-License-Identifier: GPL-2.0-only
/*
 * A Wayland GLES2 client through the EGL proxy's Wayland platform: a
 * spinning RGB triangle in an xdg_toplevel, swapped with eglSwapBuffers(),
 * following the size the compositor configures. Ends when the window is
 * closed, printing the frame rate and size every few seconds.
 *
 * wl-egl [--maximize]: asks to be maximized after a few seconds, to test
 * resizing.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client.h"

#ifndef EGL_PLATFORM_WAYLAND_KHR
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8
#endif

static struct {
	struct wl_compositor *compositor;
	struct xdg_wm_base *wm_base;
	struct wl_egl_window *egl_window;
	int width, height;		/* the configured size, 0 if any */
	int configured, closed;
} app = { .width = 400, .height = 300 };

static void registry_global(void *data, struct wl_registry *registry,
			    uint32_t name, const char *interface,
			    uint32_t version)
{
	(void)data, (void)version;
	if (!strcmp(interface, wl_compositor_interface.name))
		app.compositor = wl_registry_bind(registry, name,
						  &wl_compositor_interface, 1);
	else if (!strcmp(interface, xdg_wm_base_interface.name))
		app.wm_base = wl_registry_bind(registry, name,
					       &xdg_wm_base_interface, 1);
}

static void registry_global_remove(void *data, struct wl_registry *registry,
				   uint32_t name)
{
	(void)data, (void)registry, (void)name;
}

static const struct wl_registry_listener registry_listener = {
	registry_global, registry_global_remove,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base,
			 uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = { wm_base_ping };

static void xdg_surface_configure(void *data, struct xdg_surface *xdg_surface,
				  uint32_t serial)
{
	(void)data;
	xdg_surface_ack_configure(xdg_surface, serial);
	app.configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
	xdg_surface_configure,
};

/* 0x0 leaves the size to us */
static void toplevel_configure(void *data, struct xdg_toplevel *toplevel,
			       int32_t width, int32_t height,
			       struct wl_array *states)
{
	(void)data, (void)toplevel, (void)states;
	if (width > 0 && height > 0) {
		app.width = width;
		app.height = height;
	}
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
	(void)data, (void)toplevel;
	app.closed = 1;
}

static const struct xdg_toplevel_listener toplevel_listener = {
	.configure = toplevel_configure,
	.close = toplevel_close,
};

static GLuint program(void)
{
	static const char *vs_src =
		"uniform float angle;\n"
		"attribute vec2 pos;\n"
		"attribute vec3 color;\n"
		"varying vec3 v_color;\n"
		"void main() {\n"
		"	mat2 rot = mat2(cos(angle), sin(angle), -sin(angle), cos(angle));\n"
		"	v_color = color;\n"
		"	gl_Position = vec4(rot * pos, 0.0, 1.0);\n"
		"}\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"varying vec3 v_color;\n"
		"void main() { gl_FragColor = vec4(v_color, 1.0); }\n";
	GLuint vs = glCreateShader(GL_VERTEX_SHADER);
	GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
	GLuint prog = glCreateProgram();
	GLint ok;

	glShaderSource(vs, 1, &vs_src, NULL);
	glCompileShader(vs);
	glShaderSource(fs, 1, &fs_src, NULL);
	glCompileShader(fs);
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "color");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	return ok ? prog : 0;
}

int main(int argc, char **argv)
{
	int maximize = argc > 1 && !strcmp(argv[1], "--maximize");
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	static const GLfloat verts[] = {
		 0.0f,  0.8f, 1.0f, 0.0f, 0.0f,
		-0.7f, -0.4f, 0.0f, 1.0f, 0.0f,
		 0.7f, -0.4f, 0.0f, 0.0f, 1.0f,
	};
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
	struct xdg_surface *xdg_surface;
	struct xdg_toplevel *toplevel;
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_surface *surface;
	struct timespec since, now;
	EGLDisplay dpy;
	EGLConfig config;
	EGLContext ctx;
	EGLSurface egl_surface;
	EGLint n;
	GLuint prog;
	GLint angle;
	unsigned int frame = 0, frames = 0;
	int width, height;

	display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "can't connect to the Wayland display\n");
		return 1;
	}
	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	if (!app.compositor || !app.wm_base) {
		fprintf(stderr, "no wl_compositor or xdg_wm_base\n");
		return 1;
	}
	xdg_wm_base_add_listener(app.wm_base, &wm_base_listener, NULL);

	get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
		eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_platform_display ?
	      get_platform_display(EGL_PLATFORM_WAYLAND_KHR, display, NULL) :
	      eglGetDisplay((EGLNativeDisplayType)display);
	if (!eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API) ||
	    !eglChooseConfig(dpy, config_attrs, &config, 1, &n) || !n) {
		fprintf(stderr, "EGL setup failed: 0x%04x\n", eglGetError());
		return 1;
	}

	surface = wl_compositor_create_surface(app.compositor);
	xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, surface);
	xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
	toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
	xdg_toplevel_set_title(toplevel, "wl-egl");
	wl_surface_commit(surface);
	while (!app.configured && wl_display_dispatch(display) >= 0)
		;

	width = app.width;
	height = app.height;
	app.egl_window = wl_egl_window_create(surface, width, height);
	egl_surface = eglCreateWindowSurface(dpy, config,
					     (EGLNativeWindowType)app.egl_window,
					     NULL);
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (egl_surface == EGL_NO_SURFACE || ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, egl_surface, egl_surface, ctx)) {
		fprintf(stderr, "EGL surface or context failed: 0x%04x\n",
			eglGetError());
		return 1;
	}
	prog = program();
	if (!prog) {
		fprintf(stderr, "program failed\n");
		return 1;
	}
	angle = glGetUniformLocation(prog, "angle");
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat),
			      verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);

	clock_gettime(CLOCK_MONOTONIC, &since);
	while (!app.closed) {
		double dt;

		/* our own events; EGL's are on its queue */
		if (wl_display_dispatch_pending(display) < 0)
			break;
		if (app.width != width || app.height != height) {
			width = app.width;
			height = app.height;
			wl_egl_window_resize(app.egl_window, width, height, 0, 0);
		}

		glViewport(0, 0, width, height);
		glClearColor(0.1f, 0.1f, 0.15f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glUniform1f(angle, frame++ * 0.02f);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		if (!eglSwapBuffers(dpy, egl_surface)) {
			fprintf(stderr, "eglSwapBuffers failed: 0x%04x\n",
				eglGetError());
			break;
		}

		frames++;
		clock_gettime(CLOCK_MONOTONIC, &now);
		dt = now.tv_sec - since.tv_sec + (now.tv_nsec - since.tv_nsec) / 1e9;
		if (maximize && frame == 180) {
			xdg_toplevel_set_maximized(toplevel);
			wl_display_flush(display);
		}
		if (dt >= 5) {
			fprintf(stderr, "wl-egl: %.1f frames/s, %dx%d\n",
				frames / dt, width, height);
			frames = 0;
			since = now;
		}
	}

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, egl_surface);
	eglDestroyContext(dpy, ctx);
	wl_egl_window_destroy(app.egl_window);
	eglTerminate(dpy);
	wl_display_disconnect(display);
	return app.closed ? 0 : 1;
}

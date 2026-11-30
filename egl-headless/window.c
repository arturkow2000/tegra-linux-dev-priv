// SPDX-License-Identifier: GPL-2.0-only
/*
 * Renders frames into an offscreen window surface of the headless libnvwsi
 * (native window 0xC0000000 | width << 14 | height, like the L4T Null
 * backend's) and swaps them, checking each frame before the swap. With
 * NVWSI_DUMP=<dir>, libnvwsi writes the presented frames there.
 *
 * window [--no-check]: without the readback the GPU is still rendering when
 * a frame is swapped, which exercises the fences passed to libnvwsi.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define W 256
#define H 256
#define FRAMES 4

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%04x\n", what, eglGetError());
	return 1;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok;
	char log[512];

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "shader compile failed: %s\n", log);
		return 0;
	}
	return s;
}

/* Returns 0 if the pixel at (x, y) is close to rgb, within tol. */
static int check(const unsigned char *px, int x, int y, int r, int g, int b,
		 int tol)
{
	const unsigned char *p = px + (y * W + x) * 4;

	if (abs(p[0] - r) > tol || abs(p[1] - g) > tol || abs(p[2] - b) > tol) {
		fprintf(stderr, "pixel (%d,%d) is %u,%u,%u, expected %d,%d,%d\n",
			x, y, p[0], p[1], p[2], r, g, b);
		return 1;
	}
	return 0;
}

/* the background of each frame, so that the dumps can be told apart */
static const GLfloat bg[FRAMES][3] = {
	{ 0.2f, 0.0f, 0.0f }, { 0.0f, 0.2f, 0.0f },
	{ 0.0f, 0.0f, 0.2f }, { 0.2f, 0.2f, 0.2f },
};

static GLuint program(void)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"attribute vec3 color;\n"
		"varying vec3 v_color;\n"
		"void main() {\n"
		"	v_color = color;\n"
		"	gl_Position = vec4(pos, 0.0, 1.0);\n"
		"}\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"varying vec3 v_color;\n"
		"void main() { gl_FragColor = vec4(v_color, 1.0); }\n";
	GLuint vs, fs, prog;
	GLint ok;

	vs = shader(GL_VERTEX_SHADER, vs_src);
	fs = shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs)
		return 0;
	prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "color");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		fprintf(stderr, "program link failed\n");
		return 0;
	}
	return prog;
}

/* Renders frame n and checks it before it is swapped. */
static int render(GLuint prog, int n, int no_check)
{
	static const GLfloat verts[] = {
		/* x, y, r, g, b */
		 0.0f,  0.8f, 1.0f, 0.0f, 0.0f,
		-0.8f, -0.8f, 0.0f, 1.0f, 0.0f,
		 0.8f, -0.8f, 0.0f, 0.0f, 1.0f,
	};
	static unsigned char px[W * H * 4];
	int r = bg[n][0] * 255 + 0.5f, g = bg[n][1] * 255 + 0.5f;
	int b = bg[n][2] * 255 + 0.5f;
	int err = 0;

	glViewport(0, 0, W, H);
	glClearColor(bg[n][0], bg[n][1], bg[n][2], 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat),
			      verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	if (no_check)
		return 0;

	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	if (glGetError() != GL_NO_ERROR) {
		fprintf(stderr, "GL error\n");
		return 1;
	}
	err |= check(px, 0, 0, r, g, b, 2);
	err |= check(px, W - 1, H - 1, r, g, b, 2);
	err |= check(px, W / 2, H * 87 / 100, 255, 0, 0, 40);
	err |= check(px, W * 13 / 100, H * 12 / 100, 0, 255, 0, 40);
	err |= check(px, W * 87 / 100, H * 12 / 100, 0, 0, 255, 40);
	return err;
}

int main(int argc, char **argv)
{
	int no_check = argc > 1 && !strcmp(argv[1], "--no-check");
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	EGLNativeWindowType native =
		(EGLNativeWindowType)(0xc0000000u | W << 14 | H);
	EGLSurface surface;
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig config;
	EGLint n, w, h;
	GLuint prog;
	int err = 0;
	int i;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY)
		return egl_fail("eglGetDisplay");
	if (!eglInitialize(dpy, NULL, NULL))
		return egl_fail("eglInitialize");
	if (!eglBindAPI(EGL_OPENGL_ES_API))
		return egl_fail("eglBindAPI");
	if (!eglChooseConfig(dpy, config_attrs, &config, 1, &n))
		return egl_fail("eglChooseConfig");
	if (!n) {
		fprintf(stderr, "no RGBA8888 GLES2 window config\n");
		return 1;
	}

	surface = eglCreateWindowSurface(dpy, config, native, NULL);
	if (surface == EGL_NO_SURFACE)
		return egl_fail("eglCreateWindowSurface");
	eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
	eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
	printf("window surface %dx%d\n", w, h);

	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (ctx == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(dpy, surface, surface, ctx))
		return egl_fail("eglMakeCurrent");

	prog = program();
	if (!prog)
		return 1;

	for (i = 0; i < FRAMES; i++) {
		int e = render(prog, i, no_check);

		if (!eglSwapBuffers(dpy, surface))
			return egl_fail("eglSwapBuffers");
		printf("frame %d %s\n", i, e ? "FAIL" : no_check ? "swapped" : "ok");
		err |= e;
	}
	printf("%s\n", err ? "FAIL" : "PASS");

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surface);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);

	return err;
}

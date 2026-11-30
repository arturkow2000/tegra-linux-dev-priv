// SPDX-License-Identifier: GPL-2.0-only
/*
 * Creates a headless GLES2 context, renders into an FBO and checks the result
 * with glReadPixels. Uses EGL_KHR_surfaceless_context when the driver has it,
 * a 1x1 pbuffer otherwise or if EGL_HEADLESS_PBUFFER is set.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#define SIZE 64

static int egl_fail(const char *what)
{
	fprintf(stderr, "%s failed: EGL error 0x%04x\n", what, eglGetError());
	return 1;
}

static int has_ext(const char *list, const char *ext)
{
	size_t len = strlen(ext);
	const char *p = list;

	while (p && (p = strstr(p, ext))) {
		if ((p == list || p[-1] == ' ') && (p[len] == ' ' || p[len] == '\0'))
			return 1;
		p += len;
	}
	return 0;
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

/* Returns 0 if the pixel at (x, y) matches rgba within a small tolerance. */
static int check_pixel(int x, int y, const unsigned char *rgba)
{
	unsigned char px[4];
	int i;

	glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (i = 0; i < 4; i++) {
		int d = px[i] - rgba[i];

		if (d < -2 || d > 2) {
			fprintf(stderr, "pixel (%d,%d) is %u,%u,%u,%u, expected %u,%u,%u,%u\n",
				x, y, px[0], px[1], px[2], px[3],
				rgba[0], rgba[1], rgba[2], rgba[3]);
			return 1;
		}
	}
	return 0;
}

static int render(void)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"void main() { gl_Position = vec4(pos, 0.0, 1.0); }\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
	/* covers the center but not the corners */
	static const GLfloat tri[] = { -0.5f, -0.5f, 0.5f, -0.5f, 0.0f, 0.5f };
	static const unsigned char blue[4] = { 0, 0, 255, 255 };
	static const unsigned char red[4] = { 255, 0, 0, 255 };
	GLuint tex, fbo, vs, fs, prog;
	GLint ok;
	int err = 0;

	/* render into a texture, which works the same with and without a surface */
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, SIZE, SIZE, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "framebuffer incomplete\n");
		return 1;
	}

	vs = shader(GL_VERTEX_SHADER, vs_src);
	fs = shader(GL_FRAGMENT_SHADER, fs_src);
	if (!vs || !fs)
		return 1;
	prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glBindAttribLocation(prog, 0, "pos");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		fprintf(stderr, "program link failed\n");
		return 1;
	}

	glViewport(0, 0, SIZE, SIZE);
	glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, tri);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();

	err |= check_pixel(0, 0, blue);
	err |= check_pixel(SIZE - 1, SIZE - 1, blue);
	err |= check_pixel(SIZE / 2, SIZE / 2, red);
	if (glGetError() != GL_NO_ERROR) {
		fprintf(stderr, "GL error\n");
		err = 1;
	}
	return err;
}

int main(void)
{
	static const EGLint config_attrs[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8,
		EGL_NONE,
	};
	static const EGLint pbuffer_attrs[] = {
		EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE,
	};
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	EGLSurface surface = EGL_NO_SURFACE;
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig config;
	EGLint major, minor, n;
	const char *exts;
	int err;

	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (dpy == EGL_NO_DISPLAY)
		return egl_fail("eglGetDisplay");
	if (!eglInitialize(dpy, &major, &minor))
		return egl_fail("eglInitialize");

	exts = eglQueryString(dpy, EGL_EXTENSIONS);
	printf("EGL %d.%d, vendor: %s, version: %s\n", major, minor,
	       eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION));
	printf("EGL extensions: %s\n", exts);

	if (!eglBindAPI(EGL_OPENGL_ES_API))
		return egl_fail("eglBindAPI");
	if (!eglChooseConfig(dpy, config_attrs, &config, 1, &n))
		return egl_fail("eglChooseConfig");
	if (!n) {
		fprintf(stderr, "no RGBA8888 GLES2 pbuffer config\n");
		return 1;
	}

	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (ctx == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");

	/* EGL_HEADLESS_PBUFFER=1 uses a pbuffer even if surfaceless works */
	if (!has_ext(exts, "EGL_KHR_surfaceless_context") ||
	    getenv("EGL_HEADLESS_PBUFFER")) {
		surface = eglCreatePbufferSurface(dpy, config, pbuffer_attrs);
		if (surface == EGL_NO_SURFACE)
			return egl_fail("eglCreatePbufferSurface");
	}
	printf("using %s\n", surface == EGL_NO_SURFACE ? "surfaceless context" : "pbuffer");

	if (!eglMakeCurrent(dpy, surface, surface, ctx))
		return egl_fail("eglMakeCurrent");

	printf("GL vendor: %s, renderer: %s, version: %s\n",
	       glGetString(GL_VENDOR), glGetString(GL_RENDERER),
	       glGetString(GL_VERSION));
	printf("GL extensions: %s\n", glGetString(GL_EXTENSIONS));

	err = render();
	printf("%s\n", err ? "FAIL" : "PASS");

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (surface != EGL_NO_SURFACE)
		eglDestroySurface(dpy, surface);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);

	return err;
}

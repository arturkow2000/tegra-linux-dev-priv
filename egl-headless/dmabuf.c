// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercises EGL_EXT_image_dma_buf_import of the EGL proxy with Tegra DRM dumb
 * buffers, in every supported format: renders into one through an EGL image
 * texture and checks the bytes in memory, then samples it and checks what is
 * read back. Uses a context without a config, current without surfaces, like
 * wlroots.
 *
 * dmabuf [/dev/dri/cardN]
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm.h>
#include <drm_mode.h>

#define W 64
#define H 64

#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif

#define FOURCC(a, b, c, d) \
	((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

/* the bytes of red and green in memory */
static const struct {
	uint32_t fourcc;
	unsigned int bpp;
	uint8_t red[4], green[4];
	unsigned int cmp;	/* bytes to compare, alpha may be X */
} formats[] = {
	{ FOURCC('A', 'R', '2', '4'), 32, { 0, 0, 255, 255 }, { 0, 255, 0, 255 }, 4 },
	{ FOURCC('X', 'R', '2', '4'), 32, { 0, 0, 255 }, { 0, 255, 0 }, 3 },
	{ FOURCC('A', 'B', '2', '4'), 32, { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, 4 },
	{ FOURCC('X', 'B', '2', '4'), 32, { 255, 0, 0 }, { 0, 255, 0 }, 3 },
	{ FOURCC('R', 'G', '1', '6'), 16, { 0x00, 0xf8 }, { 0xe0, 0x07 }, 2 },
};

static PFNEGLCREATEIMAGEKHRPROC create_image;
static PFNEGLDESTROYIMAGEKHRPROC destroy_image;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture;
static int failures;

static GLuint program(void)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"varying vec2 uv;\n"
		"void main() { uv = pos * 0.5 + 0.5; gl_Position = vec4(pos, 0.0, 1.0); }\n";
	static const char *fs_src =
		"precision mediump float;\n"
		"uniform sampler2D tex;\n"
		"varying vec2 uv;\n"
		"void main() { gl_FragColor = texture2D(tex, uv); }\n";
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
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	return ok ? prog : 0;
}

static GLuint fbo_of(GLuint tex)
{
	GLuint fbo;

	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, tex, 0);
	return fbo;
}

/* which of red and green the pixel is, '?' if neither */
static char colour(const uint8_t *px, int f)
{
	if (!memcmp(px, formats[f].red, formats[f].cmp))
		return 'R';
	if (!memcmp(px, formats[f].green, formats[f].cmp))
		return 'G';
	return '?';
}

static void test_format(int drm, GLuint prog, int f)
{
	struct drm_mode_create_dumb dumb = {
		.width = W, .height = H, .bpp = formats[f].bpp,
	};
	struct drm_mode_map_dumb map = { 0 };
	struct drm_mode_destroy_dumb destroy = { 0 };
	struct drm_prime_handle prime = { 0 };
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	unsigned int bytes = formats[f].bpp / 8;
	const char *name = (const char *)&formats[f].fourcc;
	uint8_t *mem, back[4];
	char top, bottom, s_top, s_bottom;
	GLuint tex, fbo, out, out_fbo;
	EGLImageKHR image;
	EGLint attribs[] = {
		EGL_WIDTH, W, EGL_HEIGHT, H,
		EGL_LINUX_DRM_FOURCC_EXT, formats[f].fourcc,
		EGL_DMA_BUF_PLANE0_FD_EXT, -1,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, 0,
		EGL_NONE,
	};

	if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) ||
	    (map.handle = dumb.handle,
	     ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &map))) {
		perror("dumb buffer");
		failures++;
		return;
	}
	mem = mmap(NULL, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm,
		   map.offset);
	memset(mem, 0x55, dumb.size);
	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
	attribs[7] = prime.fd;
	attribs[11] = dumb.pitch;

	image = create_image(eglGetCurrentDisplay(), EGL_NO_CONTEXT,
			     EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
	/* the image keeps the buffer, the fd isn't needed any more */
	close(prime.fd);
	if (image == EGL_NO_IMAGE_KHR) {
		printf("%.4s: eglCreateImageKHR failed: 0x%04x\n", name,
		       eglGetError());
		failures++;
		goto out;
	}

	/* render: red, green on the lower half in GL's coordinates */
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	image_target_texture(GL_TEXTURE_2D, image);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	fbo = fbo_of(tex);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		printf("%.4s: image not renderable\n", name);
		failures++;
		goto out_image;
	}
	glViewport(0, 0, W, H);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glEnable(GL_SCISSOR_TEST);
	glScissor(0, 0, W, H / 2);
	glClearColor(0, 1, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glDisable(GL_SCISSOR_TEST);
	glFinish();

	top = colour(mem, f);
	bottom = colour(mem + (H - 1) * dumb.pitch, f);

	/* sample it into a texture of ours, GL's lower half first */
	glGenTextures(1, &out);
	glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	out_fbo = fbo_of(out);
	glBindTexture(GL_TEXTURE_2D, tex);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, back);
	s_bottom = back[1] == 255 && !back[0] ? 'G' : back[0] == 255 ? 'R' : '?';
	glReadPixels(0, H - 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, back);
	s_top = back[1] == 255 && !back[0] ? 'G' : back[0] == 255 ? 'R' : '?';

	printf("%.4s pitch %u: memory row 0 %c, last %c (bytes %02x %02x %02x %02x); sampled GL bottom %c top %c\n",
	       name, dumb.pitch, top, bottom, mem[0], mem[1],
	       bytes > 2 ? mem[2] : 0, bytes > 3 ? mem[3] : 0, s_bottom, s_top);
	/* either orientation, but consistent and the right bytes */
	if (top == '?' || bottom == '?' || top == bottom ||
	    s_bottom != 'G' || s_top != 'R') {
		printf("%.4s: FAIL\n", name);
		failures++;
	}

	glDeleteFramebuffers(1, &out_fbo);
	glDeleteTextures(1, &out);
out_image:
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &tex);
	destroy_image(eglGetCurrentDisplay(), image);
out:
	munmap(mem, dumb.size);
	destroy.handle = dumb.handle;
	ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
}

int main(int argc, char **argv)
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats;
	EGLint fmts[16], n, i;
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint prog;
	int drm;
	unsigned int f;

	drm = open(card, O_RDWR | O_CLOEXEC);
	if (drm < 0) {
		perror(card);
		return 1;
	}
	dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, NULL, NULL))
		return 1;
	printf("extensions: %s\n", strstr(eglQueryString(dpy, EGL_EXTENSIONS),
					  "EGL_KHR_no_config"));
	create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	image_target_texture = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	query_formats = (PFNEGLQUERYDMABUFFORMATSEXTPROC)
		eglGetProcAddress("eglQueryDmaBufFormatsEXT");
	if (!create_image || !destroy_image || !image_target_texture ||
	    !query_formats) {
		fprintf(stderr, "missing entry points\n");
		return 1;
	}
	query_formats(dpy, 16, fmts, &n);
	printf("dma-buf formats:");
	for (i = 0; i < n; i++)
		printf(" %.4s", (char *)&fmts[i]);
	printf("\n");

	eglBindAPI(EGL_OPENGL_ES_API);
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	if (ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "context failed: 0x%04x\n", eglGetError());
		return 1;
	}
	prog = program();
	if (!prog)
		return 1;

	for (f = 0; f < sizeof(formats) / sizeof(formats[0]); f++)
		test_format(drm, prog, f);

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	printf("%s\n", failures ? "FAIL" : "PASS");
	return failures != 0;
}

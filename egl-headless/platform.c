// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exercises EGL_EXT_platform_base with the GBM platform, as provided by the
 * EGL proxy: checks the client extensions, gets the display of a GBM device
 * with eglGetPlatformDisplayEXT(), renders a frame into a GBM surface made a
 * window with eglCreatePlatformWindowSurfaceEXT() and locks it as the front
 * buffer. Then makes a context without a config (EGL_KHR_no_config_context)
 * current without surfaces and renders into an FBO with it, like wlroots,
 * and into a gbm_bo_create() buffer imported as an EGL image.
 * Needs the GBM backend, but no DRM master.
 *
 * platform [/dev/dri/cardN]. libgbm is loaded at run time.
 */

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <gbm.h>

#define W 256
#define H 256

#ifndef EGL_NO_CONFIG_KHR
#define EGL_NO_CONFIG_KHR ((EGLConfig)0)
#endif

#ifndef EGL_PLATFORM_GBM_KHR
#define EGL_PLATFORM_GBM_KHR 0x31D7
#endif

static struct {
	struct gbm_device *(*create_device)(int fd);
	void (*device_destroy)(struct gbm_device *gbm);
	struct gbm_surface *(*surface_create)(struct gbm_device *gbm,
					      uint32_t width, uint32_t height,
					      uint32_t format, uint32_t flags);
	void (*surface_destroy)(struct gbm_surface *surf);
	struct gbm_bo *(*lock_front_buffer)(struct gbm_surface *surf);
	void (*release_buffer)(struct gbm_surface *surf, struct gbm_bo *bo);
	uint32_t (*bo_get_format)(struct gbm_bo *bo);
	uint32_t (*bo_get_stride)(struct gbm_bo *bo);
	struct gbm_bo *(*bo_create)(struct gbm_device *gbm, uint32_t width,
				    uint32_t height, uint32_t format,
				    uint32_t flags);
	int (*bo_get_fd)(struct gbm_bo *bo);
	void (*bo_destroy)(struct gbm_bo *bo);
} gbm;

static int load_gbm(void)
{
	void *lib = dlopen("libgbm.so.1", RTLD_NOW);

	if (!lib) {
		fprintf(stderr, "%s\n", dlerror());
		return 1;
	}
	gbm.create_device = dlsym(lib, "gbm_create_device");
	gbm.device_destroy = dlsym(lib, "gbm_device_destroy");
	gbm.surface_create = dlsym(lib, "gbm_surface_create");
	gbm.surface_destroy = dlsym(lib, "gbm_surface_destroy");
	gbm.lock_front_buffer = dlsym(lib, "gbm_surface_lock_front_buffer");
	gbm.release_buffer = dlsym(lib, "gbm_surface_release_buffer");
	gbm.bo_get_format = dlsym(lib, "gbm_bo_get_format");
	gbm.bo_get_stride = dlsym(lib, "gbm_bo_get_stride");
	gbm.bo_create = dlsym(lib, "gbm_bo_create");
	gbm.bo_get_fd = dlsym(lib, "gbm_bo_get_fd");
	gbm.bo_destroy = dlsym(lib, "gbm_bo_destroy");
	return !gbm.create_device || !gbm.bo_get_stride || !gbm.bo_destroy;
}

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

static GLuint program(void)
{
	static const char *vs_src =
		"attribute vec2 pos;\n"
		"attribute vec3 color;\n"
		"varying vec3 v_color;\n"
		"void main() { v_color = color; gl_Position = vec4(pos, 0.0, 1.0); }\n";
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

/* Picks the config whose native visual is the GBM format, like kmscube. */
static int choose_config(EGLDisplay dpy, EGLint visual, EGLConfig *config)
{
	static const EGLint attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_NONE,
	};
	EGLConfig configs[64];
	EGLint n, i, id;

	if (!eglChooseConfig(dpy, attribs, configs, 64, &n))
		return 1;
	for (i = 0; i < n; i++) {
		if (eglGetConfigAttrib(dpy, configs[i], EGL_NATIVE_VISUAL_ID, &id) &&
		    id == visual) {
			*config = configs[i];
			return 0;
		}
	}
	return 1;
}

/*
 * A context without a config, current without surfaces, rendering into a
 * texture FBO: a red triangle on blue, checked with glReadPixels().
 */
static int no_config(EGLDisplay dpy, GLuint (*make_program)(void))
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const GLfloat verts[] = {
		 0.0f,  0.8f, 1.0f, 0.0f, 0.0f,
		-0.8f, -0.8f, 1.0f, 0.0f, 0.0f,
		 0.8f, -0.8f, 1.0f, 0.0f, 0.0f,
	};
	unsigned char corner[4], center[4];
	EGLint id = -1;
	EGLContext ctx;
	GLuint tex, fbo, prog;

	if (!has_ext(eglQueryString(dpy, EGL_EXTENSIONS),
		     "EGL_KHR_no_config_context")) {
		fprintf(stderr, "no EGL_KHR_no_config_context\n");
		return 1;
	}
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	if (ctx == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext(EGL_NO_CONFIG_KHR)");
	if (!eglQueryContext(dpy, ctx, EGL_CONFIG_ID, &id) || id != 0) {
		fprintf(stderr, "EGL_CONFIG_ID %d, expected 0\n", id);
		return 1;
	}
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return egl_fail("eglMakeCurrent(no config, no surface)");
	/* wlroots releases it after setting up and makes it current again */
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return egl_fail("eglMakeCurrent(no config, no surface) again");

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA,
		     GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, tex, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		fprintf(stderr, "framebuffer incomplete\n");
		return 1;
	}
	prog = make_program();
	if (!prog)
		return 1;
	glViewport(0, 0, W, H);
	glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat),
			      verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
	printf("no config context: corner %u,%u,%u center %u,%u,%u\n",
	       corner[0], corner[1], corner[2], center[0], center[1], center[2]);
	if (corner[2] != 255 || corner[0] || center[0] != 255 || center[2]) {
		fprintf(stderr, "wrong pixels\n");
		return 1;
	}

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	return 0;
}

/*
 * A gbm_bo_create() buffer of an odd width, imported as an EGL image and
 * cleared red through an FBO, checked through a mapping of its dma-buf.
 */
static int bo_test(EGLDisplay dpy, struct gbm_device *dev)
{
	static const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)
		eglGetProcAddress("eglCreateImageKHR");
	PFNEGLDESTROYIMAGEKHRPROC destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)
		eglGetProcAddress("eglDestroyImageKHR");
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	EGLint img_attrs[] = {
		EGL_WIDTH, 100, EGL_HEIGHT, 64,
		EGL_LINUX_DRM_FOURCC_EXT, GBM_FORMAT_XRGB8888,
		EGL_DMA_BUF_PLANE0_FD_EXT, -1,
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
		EGL_DMA_BUF_PLANE0_PITCH_EXT, 0,
		EGL_NONE,
	};
	struct gbm_bo *bo;
	EGLImageKHR image;
	EGLContext ctx;
	GLuint tex, fbo;
	uint8_t *px;
	uint32_t stride;
	int fd, ok;

	bo = gbm.bo_create(dev, 100, 64, GBM_FORMAT_XRGB8888,
			   GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!bo) {
		fprintf(stderr, "gbm_bo_create() failed\n");
		return 1;
	}
	stride = gbm.bo_get_stride(bo);
	fd = gbm.bo_get_fd(bo);
	img_attrs[7] = fd;
	img_attrs[11] = stride;

	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
	if (ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return egl_fail("no config context");
	image = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL,
			     img_attrs);
	if (image == EGL_NO_IMAGE_KHR)
		return egl_fail("eglCreateImageKHR(gbm_bo)");

	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	target(GL_TEXTURE_2D, image);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
			       GL_TEXTURE_2D, tex, 0);
	glViewport(0, 0, 100, 64);
	glClearColor(1, 0, 0, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glFinish();

	px = mmap(NULL, stride * 64, PROT_READ, MAP_SHARED, fd, 0);
	ok = px != MAP_FAILED && px[0] == 0 && px[1] == 0 && px[2] == 255 &&
	     px[63 * stride + 99 * 4 + 2] == 255;
	printf("gbm_bo 100x64 XR24 stride %u: %s\n", stride, ok ? "red" : "wrong");
	if (px != MAP_FAILED)
		munmap(px, stride * 64);

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fbo);
	glDeleteTextures(1, &tex);
	destroy_image(dpy, image);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	close(fd);
	gbm.bo_destroy(bo);
	return !ok;
}

int main(int argc, char **argv)
{
	static const EGLint context_attrs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE,
	};
	static const GLfloat verts[] = {
		 0.0f,  0.8f, 1.0f, 0.0f, 0.0f,
		-0.8f, -0.8f, 0.0f, 1.0f, 0.0f,
		 0.8f, -0.8f, 0.0f, 0.0f, 1.0f,
	};
	const char *card = argc > 1 ? argv[1] : "/dev/dri/card0";
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display;
	PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC create_platform_window;
	struct gbm_device *dev;
	struct gbm_surface *gs;
	struct gbm_bo *bo;
	const char *exts;
	EGLDisplay dpy;
	EGLSurface surface;
	EGLContext ctx;
	EGLConfig config;
	EGLint major, minor;
	GLuint prog;
	int fd;

	exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
	printf("client extensions: %s\n", exts ? exts : "(none)");
	if (!has_ext(exts, "EGL_EXT_platform_base") ||
	    !has_ext(exts, "EGL_KHR_platform_gbm")) {
		fprintf(stderr, "no EGL_EXT_platform_base or EGL_KHR_platform_gbm\n");
		return 1;
	}
	get_platform_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)
		eglGetProcAddress("eglGetPlatformDisplayEXT");
	create_platform_window = (PFNEGLCREATEPLATFORMWINDOWSURFACEEXTPROC)
		eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
	if (!get_platform_display || !create_platform_window) {
		fprintf(stderr, "eglGetProcAddress() failed\n");
		return 1;
	}

	/* an unsupported platform must fail */
	if (get_platform_display(0x31D8 /* X11 */, NULL, NULL) != EGL_NO_DISPLAY ||
	    eglGetError() != EGL_BAD_PARAMETER) {
		fprintf(stderr, "unsupported platform not refused\n");
		return 1;
	}

	if (load_gbm())
		return 1;
	fd = open(card, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror(card);
		return 1;
	}
	dev = gbm.create_device(fd);
	if (!dev) {
		fprintf(stderr, "gbm_create_device() failed\n");
		return 1;
	}

	dpy = get_platform_display(EGL_PLATFORM_GBM_KHR, dev, NULL);
	if (dpy == EGL_NO_DISPLAY)
		return egl_fail("eglGetPlatformDisplayEXT");
	if (!eglInitialize(dpy, &major, &minor))
		return egl_fail("eglInitialize");
	printf("EGL %d.%d %s\n", major, minor, eglQueryString(dpy, EGL_VENDOR));
	if (choose_config(dpy, GBM_FORMAT_XRGB8888, &config)) {
		fprintf(stderr, "no XRGB8888 config\n");
		return 1;
	}

	gs = gbm.surface_create(dev, W, H, GBM_FORMAT_XRGB8888,
				GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!gs) {
		fprintf(stderr, "gbm_surface_create() failed\n");
		return 1;
	}
	surface = create_platform_window(dpy, config, gs, NULL);
	if (surface == EGL_NO_SURFACE)
		return egl_fail("eglCreatePlatformWindowSurfaceEXT");

	eglBindAPI(EGL_OPENGL_ES_API);
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (ctx == EGL_NO_CONTEXT)
		return egl_fail("eglCreateContext");
	if (!eglMakeCurrent(dpy, surface, surface, ctx))
		return egl_fail("eglMakeCurrent");

	prog = program();
	if (!prog) {
		fprintf(stderr, "program failed\n");
		return 1;
	}
	glViewport(0, 0, W, H);
	glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(prog);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), verts);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat),
			      verts + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);

	if (!eglSwapBuffers(dpy, surface))
		return egl_fail("eglSwapBuffers");
	bo = gbm.lock_front_buffer(gs);
	if (!bo) {
		fprintf(stderr, "gbm_surface_lock_front_buffer() failed\n");
		return 1;
	}
	printf("front buffer %.4s, stride %u\n",
	       (char *)&(uint32_t){ gbm.bo_get_format(bo) },
	       gbm.bo_get_stride(bo));
	gbm.release_buffer(gs, bo);

	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(dpy, surface);
	eglDestroyContext(dpy, ctx);

	if (no_config(dpy, program) || bo_test(dpy, dev))
		return 1;
	eglTerminate(dpy);
	gbm.surface_destroy(gs);
	gbm.device_destroy(dev);
	close(fd);
	printf("PASS\n");
	return 0;
}

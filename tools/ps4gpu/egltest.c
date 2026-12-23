#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;
typedef int EGLint;

#define EGL_PLATFORM_GBM_KHR 0x31D7
#define EGL_VENDOR 0x3053
#define EGL_VERSION 0x3054
#define EGL_EXTENSIONS 0x3055
#define EGL_CLIENT_APIS 0x308D
#define EGL_NONE 0x3038
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_OPENGL_API 0x30A2
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_VENDOR 0x1F00

int main(void)
{
	void *egl, *gbm;
	void *gbmdev;
	int fd;
	EGLDisplay dpy;
	EGLBoolean ok;
	EGLint major, minor;
	const char *(*query_string)(EGLDisplay, EGLint);
	EGLint (*get_error)(void);
	EGLBoolean (*bind_api)(EGLenum);
	EGLContext (*create_context)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
	EGLBoolean (*make_current)(EGLDisplay, EGLContext, EGLContext, void *);
	EGLBoolean (*create_pbuffer)(EGLDisplay, EGLConfig, const EGLint *, void **);
	EGLBoolean (*choose_config)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
	EGLDisplay (*get_platform_display)(EGLenum, void *, const EGLint *);
	EGLBoolean (*initialize)(EGLDisplay, EGLint *, EGLint *);
	void *(*gbm_create_device)(int);
	const char *(*gbm_backend_name)(void *);
	const unsigned char *(*egl_get_proc_address)(const char *);
	const unsigned char *(*gl_get_string)(unsigned int);

	gbm = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_GLOBAL);
	if (gbm == NULL) {
		printf("dlopen gbm failed: %s\n", dlerror());
		return (1);
	}
	*(void **)(&gbm_create_device) = dlsym(gbm, "gbm_create_device");
	*(void **)(&gbm_backend_name) = dlsym(gbm, "gbm_device_get_backend_name");

	fd = open("/dev/dri/renderD128", O_RDWR);
	if (fd < 0) {
		printf("open renderD128 failed\n");
		return (1);
	}
	gbmdev = gbm_create_device(fd);
	printf("gbm_create_device -> %p backend=%s\n", gbmdev,
	    gbmdev != NULL ? gbm_backend_name(gbmdev) : "(none)");
	if (gbmdev == NULL)
		return (1);

	egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_GLOBAL);
	if (egl == NULL) {
		printf("dlopen EGL failed: %s\n", dlerror());
		return (1);
	}
	*(void **)(&get_platform_display) = dlsym(egl, "eglGetPlatformDisplay");
	*(void **)(&initialize) = dlsym(egl, "eglInitialize");
	*(void **)(&query_string) = dlsym(egl, "eglQueryString");
	*(void **)(&get_error) = dlsym(egl, "eglGetError");
	*(void **)(&bind_api) = dlsym(egl, "eglBindAPI");
	*(void **)(&create_context) = dlsym(egl, "eglCreateContext");
	*(void **)(&make_current) = dlsym(egl, "eglMakeCurrent");
	*(void **)(&choose_config) = dlsym(egl, "eglChooseConfig");
	*(void **)(&create_pbuffer) = dlsym(egl, "eglCreatePbufferSurface");
	*(void **)(&egl_get_proc_address) = dlsym(egl, "eglGetProcAddress");

	dpy = get_platform_display(EGL_PLATFORM_GBM_KHR, gbmdev, NULL);
	printf("eglGetPlatformDisplay(GBM) -> %p\n", dpy);
	if (dpy == EGL_NO_DISPLAY) {
		printf("egl error 0x%x\n", get_error());
		return (1);
	}
	ok = initialize(dpy, &major, &minor);
	printf("eglInitialize -> %d (%d.%d) err=0x%x\n", ok, major, minor, get_error());
	if (!ok)
		return (1);
	printf("EGL_VENDOR    = %s\n", query_string(dpy, EGL_VENDOR));
	printf("EGL_VERSION   = %s\n", query_string(dpy, EGL_VERSION));
	printf("EGL_CLIENT_APIS = %s\n", query_string(dpy, EGL_CLIENT_APIS));

	{
		EGLConfig cfgs[8];
		EGLint n = 0;
		EGLint attrs[] = { 0x3040 /*RENDERABLE_TYPE*/, 0x0008 /*OPENGL_BIT*/,
		    EGL_NONE };
		ok = choose_config(dpy, attrs, cfgs, 8, &n);
		printf("eglChooseConfig -> %d n=%d err=0x%x\n", ok, n, get_error());
		if (ok && n > 0) {
			EGLint ctxattr[] = { 0x3098, 3, 0x30FB, 2, EGL_NONE };
			EGLContext ctx;

			bind_api(EGL_OPENGL_API);
			ctx = create_context(dpy, cfgs[0], EGL_NO_CONTEXT, ctxattr);
			printf("eglCreateContext -> %p err=0x%x\n", ctx, get_error());
			if (ctx != EGL_NO_CONTEXT) {
				ok = make_current(dpy, ctx, EGL_NO_CONTEXT, NULL);
				printf("eglMakeCurrent(surfaceless) -> %d err=0x%x\n", ok,
				    get_error());
				printf("eglMakeCurrent -> %d err=0x%x\n", ok, get_error());
				if (ok) {
					*(void **)(&gl_get_string) =
					    egl_get_proc_address("glGetString");
					if (gl_get_string != NULL) {
						printf("GL_VENDOR   = %s\n",
						    (const char *)gl_get_string(GL_VENDOR));
						printf("GL_RENDERER = %s\n",
						    (const char *)gl_get_string(GL_RENDERER));
						printf("GL_VERSION  = %s\n",
						    (const char *)gl_get_string(GL_VERSION));
					}
				}
			}
		}
	}
	return (0);
}

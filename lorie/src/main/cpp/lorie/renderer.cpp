#pragma clang diagnostic ignored "-Wunknown-pragmas"
#pragma ide diagnostic ignored "UnusedParameter"
#pragma ide diagnostic ignored "DanglingPointer"
#pragma ide diagnostic ignored "ConstantConditionsOC"
#pragma ide diagnostic ignored "OCUnusedGlobalDeclarationInspection"
#pragma ide diagnostic ignored "UnreachableCode"
#pragma ide diagnostic ignored "OCUnusedMacroInspection"
#pragma ide diagnostic ignored "misc-no-recursion"
#pragma ide diagnostic ignored "readability-redundant-declaration"
#pragma ide diagnostic ignored "bugprone-reserved-identifier"
#pragma clang diagnostic ignored "-Wincompatible-pointer-types-discards-qualifiers"
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__

#define CVT_H_GRANULARITY 8

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/native_window_jni.h>
#include <android/log.h>
#include <media/NdkImageReader.h>
#include <dlfcn.h>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <unistd.h>
#include "list.h"
#include "lorie.h"

// libEGL exports this only since API 26, weak so the library still loads below that.
__attribute__((weak)) EGLClientBuffer eglGetNativeClientBufferANDROID(const struct AHardwareBuffer* buffer);

#define log(...) __android_log_print(ANDROID_LOG_DEBUG, "gles-renderer", __VA_ARGS__)
#define loge(...) __android_log_print(ANDROID_LOG_ERROR, "gles-renderer", __VA_ARGS__)

static constexpr EGLTimeKHR FENCE_TIMEOUT_NANOS = 100000000;

static void waitForFence(EGLDisplay egl_display, EGLSync fence, EGLint flags) {
    if (eglClientWaitSyncKHR(egl_display, fence, flags, FENCE_TIMEOUT_NANOS) == EGL_TIMEOUT_EXPIRED_KHR)
        loge("GPU fence wasn't signalled within %lldns, proceeding without it", (long long) FENCE_TIMEOUT_NANOS);
    eglDestroySyncKHR(egl_display, fence);
}

#define withStateLock(body) do { \
    pthread_mutex_lock(&stateLock); \
    body \
    if (state) \
        state->drawRequested = true; \
    pthread_cond_signal(stateCond); \
    pthread_mutex_unlock(&stateLock); \
} while (0)

static GLuint createProgram(const char* p_vertex_source, const char* p_fragment_source);

static void* printEglError(const char* msg, int line) {
    char descBuf[32] = {0};
    char* desc;
    int err = eglGetError();
    switch(err) {
#define E(code, text) case code: desc = (char*) text; break
        case EGL_SUCCESS: desc = nullptr; // "No error"
        E(EGL_NOT_INITIALIZED, "EGL not initialized or failed to initialize");
        E(EGL_BAD_ACCESS, "Resource inaccessible");
        E(EGL_BAD_ALLOC, "Cannot allocate resources");
        E(EGL_BAD_ATTRIBUTE, "Unrecognized attribute or attribute value");
        E(EGL_BAD_CONTEXT, "Invalid EGL context");
        E(EGL_BAD_CONFIG, "Invalid EGL frame buffer configuration");
        E(EGL_BAD_CURRENT_SURFACE, "Current surface is no longer valid");
        E(EGL_BAD_DISPLAY, "Invalid EGL display");
        E(EGL_BAD_SURFACE, "Invalid surface");
        E(EGL_BAD_MATCH, "Inconsistent arguments");
        E(EGL_BAD_PARAMETER, "Invalid argument");
        E(EGL_BAD_NATIVE_PIXMAP, "Invalid native pixmap");
        E(EGL_BAD_NATIVE_WINDOW, "Invalid native window");
        E(EGL_CONTEXT_LOST, "Context lost");
#undef E
        default:
            snprintf(descBuf, sizeof(descBuf) - 1, "Unknown error (%d)", err);
            desc = descBuf;
    }

    if (desc)
        log("renderer: %s: %s (%s:%d)\n", msg, desc, __FILE__, line);

    return nullptr;
}

static inline __always_inline void vprintEglError(const char* msg, int line) {
    printEglError(msg, line);
}

static void checkGlError(int line) {
    GLenum error;
    char *desc = nullptr;
    for (error = glGetError(); error; error = glGetError()) {
        switch (error) {
#define E(code) case code: desc = (char*)#code; break
            E(GL_INVALID_ENUM);
            E(GL_INVALID_VALUE);
            E(GL_INVALID_OPERATION);
            E(GL_STACK_OVERFLOW_KHR);
            E(GL_STACK_UNDERFLOW_KHR);
            E(GL_OUT_OF_MEMORY);
            E(GL_INVALID_FRAMEBUFFER_OPERATION);
            E(GL_CONTEXT_LOST_KHR);
            default:
                continue;
#undef E
        }
        log("Xlorie: GLES %d ERROR: %s.\n", line, desc);
        return;
    }
}

#define checkGlError() checkGlError(__LINE__)

static const char vertexShaderSrc[] =
    "attribute vec4 position;\n"
    "attribute vec2 texCoords;"
    "varying vec2 outTexCoords;\n"
    "void main(void) {\n"
    "   outTexCoords = texCoords;\n"
    "   gl_Position = position;\n"
    "}\n";

#define FRAGMENT_SHADER(texture) \
    "precision mediump float;\n" \
    "varying vec2 outTexCoords;\n" \
    "uniform sampler2D texture;\n" \
    "void main(void) {\n" \
    "   gl_FragColor = texture2D(texture, outTexCoords)" texture ";\n" \
    "}\n"

static const char fragmentShaderSrc[] = FRAGMENT_SHADER();
static const char fragmentShaderBgraSrc[] = FRAGMENT_SHADER(".bgra");

/*
 * Draws a picture smaller. GL_LINEAR looks at 2x2 pixels of the picture for each pixel of the display, which is not enough here: when 3 pixels become 2
 * a line of one pixel is dark or pale depending on where it is, and letters come out grey and uneven. This is a cubic filter as wide as the reduction asks
 * for, with a somewhat stronger negative part than usual (Catmull-Rom has 0.5 in place of 1.25) which gives letters the contrast they lost.
 * TAPS is defined before it, it depends on the reduction.
 */
#define REDUCING_SHADER(texture) \
    "precision highp float;\n" \
    "varying vec2 outTexCoords;\n" \
    "uniform sampler2D texture;\n" \
    "uniform vec2 size;\n"      /* of the texture, in pixels */ \
    "uniform vec2 reduction;\n" /* pixels of the picture for each pixel of the display */ \
    "uniform vec4 bounds;\n"    /* first and last pixels of the picture, the texture can contain another one beside it */ \
    "float weight(float x) {\n" \
    "   x = abs(x);\n" \
    "   if (x < 1.0) return (0.75 * x - 1.75) * x * x + 1.0;\n" \
    "   if (x < 2.0) return ((-1.25 * x + 6.25) * x - 10.0) * x + 5.0;\n" \
    "   return 0.0;\n" \
    "}\n" \
    "void main(void) {\n" \
    "   vec2 center = outTexCoords * size - 0.5;\n" \
    "   vec2 first = floor(center) - float(TAPS / 2 - 1);\n" \
    "   vec4 sum = vec4(0.0);\n" \
    "   float total = 0.0;\n" \
    "   for (int j = 0; j < TAPS; j++) {\n" \
    "       float y = first.y + float(j), wy = weight((y - center.y) / reduction.y);\n" \
    "       for (int i = 0; i < TAPS; i++) {\n" \
    "           float x = first.x + float(i), w = wy * weight((x - center.x) / reduction.x);\n" \
    "           sum += w * texture2D(texture, (clamp(vec2(x, y), bounds.xy, bounds.zw) + 0.5) / size);\n" \
    "           total += w;\n" \
    "       }\n" \
    "   }\n" \
    "   gl_FragColor = (sum / total)" texture ";\n" \
    "}\n"

static const char reducingShaderSrc[] = REDUCING_SHADER();
static const char reducingShaderBgraSrc[] = REDUCING_SHADER(".bgra");

void Renderer::bindTexture(GLuint id) const {
    glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filtering);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filtering);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

void Renderer::reportViewport(int dstX, int dstY, int dstW, int dstH, float left, float top, float width, float height) {
    JNIEnv* env = rendererEnv;
    if (!env || !thiz || !setRendererViewportMethod)
        return;

    if (reportedViewportX == dstX && reportedViewportY == dstY &&
        reportedViewportW == dstW && reportedViewportH == dstH &&
        reportedSourceLeft == left && reportedSourceTop == top &&
        reportedSourceWidth == width && reportedSourceHeight == height)
        return;

    env->CallVoidMethod(thiz, setRendererViewportMethod, dstX, dstY, dstW, dstH, left, top, width, height);
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
    } else {
        reportedViewportX = dstX;
        reportedViewportY = dstY;
        reportedViewportW = dstW;
        reportedViewportH = dstH;
        reportedSourceLeft = left;
        reportedSourceTop = top;
        reportedSourceWidth = width;
        reportedSourceHeight = height;
    }
}

static const EGLint ctxattribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE
};

// The window the context is kept current on while the real surface is gone. Nothing ever reads
// from the texture behind it, and neither it nor the surface is released, both live as long as
// the renderer does.
//
// Weird devices without proper EGL_KHR_surfaceless_context support
// We can not use pbuffer-based surfaces because it will require searching for configs supporting it
// and I am not sure all devices have configs supporting both pbuffers and regular surfaces simultaneously
static ANativeWindow* createDefaultWindow(JNIEnv* env) {
    if (__builtin_available(android 24, *)) {
        AImageReader* reader = nullptr; // Never released, lives as long as the renderer does, same as the window
        ANativeWindow* win = nullptr;
        if (AImageReader_new(1, 1, AIMAGE_FORMAT_RGBA_8888, 2, &reader) != AMEDIA_OK) {
            log("Failed to initialise ImageReader");
        } else {
            AImageReader_ImageListener listener = { .context = nullptr, .onImageAvailable = [](void* context, AImageReader* reader) {
                AImage* image = nullptr;
                if (AImageReader_acquireLatestImage(reader, &image) == AMEDIA_OK && image)
                    AImage_delete(image);
            } };
            if (AImageReader_setImageListener(reader, &listener) != AMEDIA_OK) {
                log("Failed to set ImageReader listener");
                AImageReader_delete(reader);
            } else if (AImageReader_getWindow(reader, &win) != AMEDIA_OK) {
                log("Failed to obtain ImageReader native window");
                AImageReader_delete(reader);
            }
        }

        if (win)
            return win;
    }

    jclass surfaceTextureClass = env->FindClass("android/graphics/SurfaceTexture");
    jclass surfaceClass = env->FindClass("android/view/Surface");
    if (!surfaceTextureClass || !surfaceClass) {
        log("Failed to find SurfaceTexture or Surface class");
        return nullptr;
    }

    jobject surfaceTexture = env->NewObject(surfaceTextureClass, env->GetMethodID(surfaceTextureClass, "<init>", "(Z)V"), true);
    jobject surface = surfaceTexture ? env->NewObject(surfaceClass, env->GetMethodID(surfaceClass, "<init>", "(Landroid/graphics/SurfaceTexture;)V"), surfaceTexture) : nullptr;
    if (!surface) {
        log("Failed to instantiate SurfaceTexture or Surface");
        env->ExceptionClear();
        return nullptr;
    }

    env->NewGlobalRef(surfaceTexture);
    env->NewGlobalRef(surface);
    return ANativeWindow_fromSurface(env, surface);
}

void* Renderer::initThread() {
    JavaVMAttachArgs attachArgs = { JNI_VERSION_1_6, "LorieRendererThread", nullptr };
    if (jvm->AttachCurrentThread(&rendererEnv, &attachArgs) != JNI_OK) {
        log("Failed to attach renderer thread to JVM");
        return nullptr;
    }

    EGLint major, minor;
    EGLint numConfigs;
    EGLint *const alphaAttrib = &configAttribs[11];

    xorg_list_init(&addedBuffers);
    xorg_list_init(&buffers);
    xorg_list_init(&removedBuffers);

    egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (egl_display == EGL_NO_DISPLAY)
        return printEglError("Got no EGL display", __LINE__);

    if (eglInitialize(egl_display, &major, &minor) != EGL_TRUE)
        return printEglError("Unable to initialize EGL", __LINE__);

    log("Xlorie: Initialized EGL version %d.%d\n", major, minor);
    eglBindAPI(EGL_OPENGL_ES_API);

    if (eglChooseConfig(egl_display, configAttribs, &cfg, 1, &numConfigs) != EGL_TRUE &&
        (*alphaAttrib = 8) &&
        eglChooseConfig(egl_display, configAttribs, &cfg, 1, &numConfigs) != EGL_TRUE)
        return printEglError("eglChooseConfig failed", __LINE__);

    ctx = eglCreateContext(egl_display, cfg, nullptr, ctxattribs);
    if (ctx == EGL_NO_CONTEXT)
        return printEglError("eglCreateContext failed", __LINE__);

    win = defaultWin = createDefaultWindow(rendererEnv);
    if (!defaultWin)
        return printEglError("Got no window to keep the context current on", __LINE__);

    ANativeWindow_acquire(defaultWin);

    sfc = defaultSfc = eglCreateWindowSurface(egl_display, cfg, win, nullptr);

    eglMakeCurrent(egl_display, sfc, sfc, ctx);
    eglSwapInterval(egl_display, 0);

    g_texture_program = createProgram(vertexShaderSrc, fragmentShaderSrc);
    if (!g_texture_program)
        log("Xlorie: GLESv2: Unable to create shader program.\n");

    g_texture_program_bgra = createProgram(vertexShaderSrc, fragmentShaderBgraSrc);
    if (!g_texture_program_bgra)
        log("Xlorie: GLESv2: Unable to create bgra shader program.\n");

    gv_pos = (GLuint) glGetAttribLocation(g_texture_program, "position");
    gv_coords = (GLuint) glGetAttribLocation(g_texture_program, "texCoords");

    gv_pos_bgra = (GLuint) glGetAttribLocation(g_texture_program_bgra, "position");
    gv_coords_bgra = (GLuint) glGetAttribLocation(g_texture_program_bgra, "texCoords");

    glActiveTexture(GL_TEXTURE0);
    glGenTextures(1, &cursor.id);

    threadLoop();
    return nullptr;
}

void Renderer::init(JNIEnv* env, jobject view) {
    if (ctx)
        return;

    env->GetJavaVM(&jvm);
    thiz = env->NewGlobalRef(view);
    jclass clazz = env->FindClass("com/termux/x11/LorieView");
    lorieViewClass = (jclass) env->NewGlobalRef(clazz);
    setRendererViewportMethod = env->GetMethodID(lorieViewClass, "setRendererViewport", "(IIIIFFFF)V");

    pthread_mutex_init(&stateLock, nullptr);

    // Created once, never recreated; only the fd is (re)sent to the X server whenever it (re)connects.
    pthread_condattr_t cond_attr;
    pthread_condattr_init(&cond_attr);
    pthread_condattr_setpshared(&cond_attr, PTHREAD_PROCESS_SHARED);
    stateCondFd = LorieBuffer_createRegion("renderer-cond", sizeof(pthread_cond_t));
    stateCond = stateCondFd == -1 ? (pthread_cond_t*) MAP_FAILED : (pthread_cond_t*) mmap(nullptr, sizeof(pthread_cond_t), PROT_READ|PROT_WRITE, MAP_SHARED, stateCondFd, 0);
    if (stateCond == MAP_FAILED) {
        loge("Failed to allocate renderer wakeup cond var, aborting");
        abort();
    }
    pthread_cond_init(stateCond, &cond_attr);

    pthread_cond_init(&stateChangeFinishCond, nullptr);
    pthread_spin_init(&bufferLock, false);

    stopping = false;
    pthread_create(&thread, nullptr, +[](void* cookie) -> void* {
        return ((Renderer*) cookie)->initThread();
    }, this);
}

void Renderer::destroy() {
    if (!ctx)
        return; // never initialized, or already destroyed

    pthread_mutex_lock(&stateLock);
    stopping = true;
    pthread_cond_signal(stateCond);
    pthread_mutex_unlock(&stateLock);

    pthread_join(thread, nullptr);
    thread = 0;
    ctx = EGL_NO_CONTEXT; // re-passes init()'s `if (ctx) return;` guard for a future re-init
}

int Renderer::getWakeupCondFd() const {
    return stateCondFd;
}

void Renderer::setFiltering(jint f) {
    filtering = f;
}

static const int relockProbeSize = 64;
static const uint64_t relockProbeCpuUsage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;

static const uint32_t relockProbeRed = 0xff0000ff, relockProbeBlue = 0xffff0000;

// Probe process: locks the parent's red buffer, paints it blue and sends back verdict bits (locked, saw red).
int rendererRelockProbeChild(int fd) {
    AHardwareBuffer *buf = nullptr;
    AHardwareBuffer_Desc desc;
    volatile uint32_t *pixels = nullptr;
    uint8_t verdict = 0;

    if (__builtin_available(android 26, *)) {
        if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &buf) == 0) {
            AHardwareBuffer_describe(buf, &desc);
            if (AHardwareBuffer_lock(buf, relockProbeCpuUsage, -1, nullptr, (void **) &pixels) == 0 && pixels) {
                verdict = 1;
                bool red = true;
                for (int y = 0; y < relockProbeSize; y++)
                    for (int x = 0; x < relockProbeSize; x++) {
                        red &= pixels[(size_t) y * desc.stride + x] == relockProbeRed;
                        pixels[(size_t) y * desc.stride + x] = relockProbeBlue;
                    }
                if (red)
                    verdict |= 2;
            }
        }
    }
    write(fd, &verdict, 1);
    pause(); // keeps the lock until the parent kills us
    return verdict == 3 ? 0 : 1;
}

// Whether a second process can lock a write-locked AHardwareBuffer coherently.
static bool rendererCanRelockWhileLocked() {
    AHardwareBuffer_Desc desc = {.width = relockProbeSize, .height = relockProbeSize, .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM,
            .usage = relockProbeCpuUsage | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER};
    AHardwareBuffer *buf = nullptr;
    volatile uint32_t *pixels = nullptr;
    uint8_t verdict = 0;
    bool coherent = false;
    Dl_info info;

    if (!__builtin_available(android 26, *) || !dladdr((void *) rendererCanRelockWhileLocked, &info) || !info.dli_fname)
        return false;
    if (AHardwareBuffer_allocate(&desc, &buf) != 0 || !buf)
        return false;
    AHardwareBuffer_describe(buf, &desc);
    if (AHardwareBuffer_lock(buf, relockProbeCpuUsage, -1, nullptr, (void **) &pixels) != 0 || !pixels) {
        AHardwareBuffer_release(buf);
        return false;
    }
    for (int y = 0; y < relockProbeSize; y++)
        for (int x = 0; x < relockProbeSize; x++)
            pixels[(size_t) y * desc.stride + x] = relockProbeRed;

    char preload[PATH_MAX + 16];
    snprintf(preload, sizeof(preload), "LD_PRELOAD=%s", info.dli_fname);
    char *env[] = {preload, nullptr};
    int sv[2];
    pid_t pid = -1;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        if (AHardwareBuffer_sendHandleToUnixSocket(buf, sv[0]) == 0) {
            char fdArg[16];
            snprintf(fdArg, sizeof(fdArg), "%d", sv[1]);
            char *argv[] = {(char *) "sh", (char *) "--relock-probe", fdArg, nullptr};
            pid = vfork();
            if (pid == 0) {
                // Without exec, gfxstream usually crashes the whole emulator on a probe like this.
#ifdef __LP64__
                execve("/system/bin/sh", argv, env);
                execve("/system/bin/app_process64", argv, env);
#else
                execve("/system/bin/app_process32", argv, env);
#endif
                _exit(1);
            }
        }
        close(sv[1]);
        if (pid > 0) {
            struct pollfd pfd = {sv[0], POLLIN, 0};
            // Both processes still hold their locks here.
            coherent = poll(&pfd, 1, 3000) > 0 && read(sv[0], &verdict, 1) == 1 && verdict == 3;
            for (int y = 0; y < relockProbeSize; y++)
                for (int x = 0; x < relockProbeSize; x++)
                    coherent &= pixels[(size_t) y * desc.stride + x] == relockProbeBlue;
            kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
        }
        close(sv[0]);
    }

    AHardwareBuffer_unlock(buf, nullptr);
    AHardwareBuffer_release(buf);
    log("Xlorie: second process lock of a write-locked AHardwareBuffer: child verdict %d, data %s in both processes, preload %s",
        verdict, coherent ? "coherent" : "not coherent", info.dli_fname);
    return coherent;
}

void Renderer::testCapabilities(int* legacy_drawing, int* renderer_relock) {
    *renderer_relock = 0;
    // Some devices do not support sampling from HAL_PIXEL_FORMAT_BGRA_8888, here we are checking it.
    const EGLint imageAttributes[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    EGLint numConfigs;
    EGLClientBuffer clientBuffer;
    EGLImageKHR img;
    EGLint major, minor;
    AHardwareBuffer *new_ = nullptr;
    int status;
    AHardwareBuffer_Desc d0 = {
            .width = 64,
            .height = 64,
            .layers = 1,
            .format = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM,
            .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN
    };

    if (!__builtin_available(android 26, *)) {
        loge("No AHardwareBuffer on this platform, forcing legacy drawing");
        *legacy_drawing = 1;
        return;
    }

    if (egl_display == EGL_NO_DISPLAY) {
        egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (egl_display == EGL_NO_DISPLAY)
            return vprintEglError("Got no EGL display", __LINE__);
    }

    if (eglInitialize(egl_display, &major, &minor) != EGL_TRUE)
        return vprintEglError("Unable to initialize EGL", __LINE__);

    loge("Xlorie: Initialized EGL version %d.%d\n", major, minor);
    eglBindAPI(EGL_OPENGL_ES_API);

    status = AHardwareBuffer_allocate(&d0, &new_);
    if (status != 0 || new_ == nullptr) {
        loge("Failed to allocate native buffer (%p, error %d)", new_, status);
        loge("Forcing legacy drawing");
        *legacy_drawing = 1;
        return;
    }

    uint32_t *pixels;
    if (AHardwareBuffer_lock(new_, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, (void **) &pixels) == 0) {
        pixels[0] = 0xAABBCCDD;
        AHardwareBuffer_unlock(new_, nullptr);
    } else {
        loge("Failed to lock native buffer (%p, error %d)", new_, status);
        loge("Forcing legacy drawing");
        *legacy_drawing = 1;
        AHardwareBuffer_release(new_);
        return;
    }

    clientBuffer = eglGetNativeClientBufferANDROID(new_);
    if (!clientBuffer) {
        *legacy_drawing = 1;
        AHardwareBuffer_release(new_);
        return vprintEglError("Failed to obtain EGLClientBuffer from AHardwareBuffer, forcing legacy drawing", __LINE__);
    }

    if (!(img = eglCreateImageKHR(egl_display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, clientBuffer, imageAttributes))) {
        loge("Failed to obtain EGLImageKHR from EGLClientBuffer");
        loge("Forcing legacy drawing");
        *legacy_drawing = 1;
        AHardwareBuffer_release(new_);
    } else {
        // For some reason all devices I checked had no GL_EXT_texture_format_BGRA8888 support, but some of them still provided BGRA extension.
        // EGL does not provide functions to query texture format in runtime.
        // Workarounds are less performant but at least they let us use Termux:X11 on devices with missing BGRA support.
        // We handle two cases.
        // If resulting texture has BGRA format but still drawing RGBA we should flip format to RGBA and flip pixels manually in shader.
        // In the case if for some reason we can not use HAL_PIXEL_FORMAT_BGRA_8888 we should fallback to legacy drawing method (uploading pixels via glTexImage2D).
        configAttribs[1] = EGL_PBUFFER_BIT;
        EGLConfig checkcfg = nullptr;
        GLuint fbo = 0, texture = 0;
        if (eglChooseConfig(egl_display, configAttribs, &checkcfg, 1, &numConfigs) != EGL_TRUE)
            return vprintEglError("check eglChooseConfig failed", __LINE__);

        EGLContext testctx = eglCreateContext(egl_display, checkcfg, nullptr, ctxattribs);
        if (testctx == EGL_NO_CONTEXT)
            return vprintEglError("check eglCreateContext failed", __LINE__);

        const EGLint pbufferAttributes[] = {
                EGL_WIDTH, 64,
                EGL_HEIGHT, 64,
                EGL_NONE,
        };
        EGLSurface checksfc = eglCreatePbufferSurface(egl_display, checkcfg, pbufferAttributes);

        if (eglMakeCurrent(egl_display, checksfc, checksfc, testctx) != EGL_TRUE)
            return vprintEglError("check eglMakeCurrent failed", __LINE__);

        *renderer_relock = rendererCanRelockWhileLocked();

        glActiveTexture(GL_TEXTURE0); checkGlError();
        glGenTextures(1, &texture); checkGlError();
        bindTexture(texture);
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, img); checkGlError();
        glGenFramebuffers(1, &fbo); checkGlError();
        glBindFramebuffer(GL_FRAMEBUFFER, fbo); checkGlError();
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0); checkGlError();
        uint32_t pixel[64*64];
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel); checkGlError();
        if (pixel[0] != 0xAABBCCDD && pixel[0] != 0xFFBBCCDD) {
            log("Xlorie: GLES receives broken pixels. Forcing legacy drawing. 0x%X\n", pixel[0]);
            *legacy_drawing = 1;
        }
        eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(egl_display, testctx);
        eglDestroyImageKHR(egl_display, img);
        eglDestroySurface(egl_display, checksfc);
        AHardwareBuffer_release(new_);
    }
}

void rendererTestCapabilities(int* legacy_drawing, int* renderer_relock) {
    Renderer scratch;
    scratch.testCapabilities(legacy_drawing, renderer_relock);
}

void Renderer::setSharedState(struct lorie_shared_server_state* newState) {
    pthread_mutex_lock(&stateLock);
    pendingState = newState;
    stateChanged = true;
    pthread_cond_signal(stateCond);

    while(stateChanged)
        pthread_cond_wait(&stateChangeFinishCond, &stateLock);

    pthread_mutex_unlock(&stateLock);
}

void Renderer::addBuffer(LorieBuffer* buf) {
    pthread_spin_lock(&bufferLock);
    LorieBuffer_addToList(buf, &addedBuffers);
    pthread_cond_signal(stateCond);
    pthread_spin_unlock(&bufferLock);
}

void Renderer::removeBuffer(uint64_t id) {
    pthread_spin_lock(&bufferLock);
    LorieBuffer* buf = LorieBufferList_findById(&addedBuffers, id);
    if (buf)
        // Buffer was not attached to GL yet, it is safe to release it now.
        LorieBuffer_release(buf);
    else {
        buf = LorieBufferList_findById(&buffers, id);
        if (buf) {
            // The buffer is attached to GL so we should release it from renderer thread.
            LorieBuffer_removeFromList(buf);
            LorieBuffer_addToList(buf, &removedBuffers);
        }
    }
    pthread_spin_unlock(&bufferLock);
}

void Renderer::removeAllBuffers() {
    LorieBuffer *buf = nullptr;

    pthread_spin_lock(&bufferLock);
    while ((buf = LorieBufferList_first(&addedBuffers))) {
        // These buffers are not yet attached to GL, it is safe to release them
        LorieBuffer_release(buf);
    }
    while ((buf = LorieBufferList_first(&buffers))) {
        // These buffers are attached to GL, we must release them from renderer thread.
        LorieBuffer_removeFromList(buf);
        LorieBuffer_addToList(buf, &removedBuffers);
    }
    pthread_spin_unlock(&bufferLock);
}

void Renderer::setWindow(JNIEnv *env, jobject jsfc) {
    ANativeWindow* newWin = jsfc ? ANativeWindow_fromSurface(env, jsfc) : nullptr;
    if (newWin)
        ANativeWindow_acquire(newWin);

    pthread_mutex_lock(&stateLock);
    if (newWin && pendingWin == newWin) {
        ANativeWindow_release(newWin);
        pthread_mutex_unlock(&stateLock);
        return;
    }

    if (pendingWin)
        ANativeWindow_release(pendingWin);

    pendingWin = newWin;
    expectedW = expectedH = 0;
    windowChanged = TRUE;

    pthread_cond_signal(stateCond);

    // We should wait until renderer destroys EGLSurface before SurfaceCallback::surfaceDestroyed finishes
    // Otherwise we will have weird errors like
    // `freeAllBuffers: 1 buffers were freed while being dequeued!`
    // or
    // `query: BufferQueue has been abandoned`
    while(windowChanged)
        pthread_cond_wait(&stateChangeFinishCond, &stateLock);

    pthread_mutex_unlock(&stateLock);
}

void Renderer::setSecondWindow(JNIEnv *env, jobject jsfc) {
    ANativeWindow* newWin = jsfc ? ANativeWindow_fromSurface(env, jsfc) : nullptr;

    pthread_mutex_lock(&stateLock);
    if (pendingSecondWin)
        ANativeWindow_release(pendingSecondWin);

    pendingSecondWin = newWin;
    secondWindowChanged = true;
    pthread_cond_signal(stateCond);

    // Same as in setWindow(), the surface must not be used after SurfaceCallback::surfaceDestroyed
    while(secondWindowChanged)
        pthread_cond_wait(&stateChangeFinishCond, &stateLock);

    pthread_mutex_unlock(&stateLock);
}

void Renderer::updateSurfaceAvailable() {
    if (state)
        state->surfaceAvailable = win != defaultWin || secondSfc != EGL_NO_SURFACE;
}

void Renderer::refreshSecondWindow() {
    if (secondSfc != EGL_NO_SURFACE) {
        eglMakeCurrent(egl_display, sfc, sfc, ctx);
        if (eglDestroySurface(egl_display, secondSfc) != EGL_TRUE)
            printEglError("eglDestroySurface failed (second monitor)", __LINE__);
        secondSfc = EGL_NO_SURFACE;
    }
    if (secondWin)
        ANativeWindow_release(secondWin);

    secondWin = pendingSecondWin;
    pendingSecondWin = nullptr;
    secondWindowChanged = false;

    if (secondWin && (ANativeWindow_getWidth(secondWin) <= 0 || ANativeWindow_getHeight(secondWin) <= 0)) {
        ANativeWindow_release(secondWin);
        secondWin = nullptr;
    }

    if (secondWin) {
        secondSfc = eglCreateWindowSurface(egl_display, cfg, secondWin, nullptr);
        if (secondSfc == EGL_NO_SURFACE)
            printEglError("eglCreateWindowSurface failed (second monitor)", __LINE__);
        else if (eglMakeCurrent(egl_display, secondSfc, secondSfc, ctx) != EGL_TRUE) {
            printEglError("eglMakeCurrent failed (second monitor)", __LINE__);
            eglDestroySurface(egl_display, secondSfc);
            secondSfc = EGL_NO_SURFACE;
        } else {
            // Swap interval belongs to the surface
            eglSwapInterval(egl_display, 0);
            glDisable(GL_SCISSOR_TEST);
            glClearColor(0.f, 0.f, 0.f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
            eglSwapBuffers(egl_display, secondSfc);
        }
        eglMakeCurrent(egl_display, sfc, sfc, ctx);
        if (secondSfc == EGL_NO_SURFACE) {
            ANativeWindow_release(secondWin);
            secondWin = nullptr;
        }
    }

    updateSurfaceAvailable();
    if (state)
        state->secondDrawRequested = secondSfc != EGL_NO_SURFACE;
    log("Xlorie: second monitor surface applied: %p\n", secondSfc);
}

void Renderer::releaseWinAndSurface(ANativeWindow** anw, EGLSurface *esfc) {
    if (esfc && *esfc && *esfc != defaultSfc) {
        // Requeue the dequeued buffer, causes flickering during window reconfiguring
        eglSwapBuffers(egl_display, *esfc);
        if (eglMakeCurrent(egl_display, defaultSfc, defaultSfc, ctx) != EGL_TRUE)
            return vprintEglError("eglMakeCurrent failed (EGL_NO_SURFACE)", __LINE__);
        if (eglDestroySurface(egl_display, *esfc) != EGL_TRUE)
            return vprintEglError("eglDestoySurface failed", __LINE__);
        *esfc = defaultSfc;
    }

    if (anw && *anw && *anw != defaultWin) {
        ANativeWindow_release(*anw);
        *anw = defaultWin;
    }
}

void Renderer::setViewport(int x, int y, int w, int h, int ew, int eh, int hidden) {
    withStateLock({
        viewportX = x;
        viewportY = y;
        viewportW = w;
        viewportH = h;
        expectedW = ew;
        expectedH = eh;
        hiddenBottom = hidden;
        viewportChanged = true;
        reportedViewportX = reportedViewportY = reportedViewportW = reportedViewportH = -1;
        reportedSourceLeft = reportedSourceTop = reportedSourceWidth = reportedSourceHeight = -1.f;
    });
}

void Renderer::setZoom(int percent) {
    withStateLock({
        zoomPercent = percent < 100 ? 100 : (percent > 400 ? 400 : percent);
        reportedViewportX = reportedViewportY = reportedViewportW = reportedViewportH = -1;
        reportedSourceLeft = reportedSourceTop = reportedSourceWidth = reportedSourceHeight = -1.f;
    });
}

void Renderer::setZoomAnchor(float sourceX, float sourceY, float fracX, float fracY) {
    withStateLock({
        pinchAnchorSourceX = sourceX;
        pinchAnchorSourceY = sourceY;
        pinchAnchorFracX = fracX;
        pinchAnchorFracY = fracY;
    });
}

void Renderer::clearZoomAnchor() {
    withStateLock({ pinchAnchorSourceX = -1.f; });
}

void Renderer::setFollowCursorPan(bool enabled) {
    withStateLock({ followCursorPan = enabled; });
}

void Renderer::refreshContext() {
    int width = pendingWin ? ANativeWindow_getWidth(pendingWin) : 0;
    int height = pendingWin ? ANativeWindow_getHeight(pendingWin) : 0;
    log("rendererSetWindow %p %d %d", pendingWin, width, height);

    releaseWinAndSurface(&win, &sfc);

    if (pendingWin && (width <= 0 || height <= 0)) {
        log("Xlorie: We've got invalid surface. Probably it became invalid before we started working with it.\n");
        releaseWinAndSurface(&pendingWin, nullptr);
    }

    win = pendingWin;
    pendingWin = nullptr;
    windowChanged = FALSE;

    if (!win) {
        win = defaultWin;
        eglMakeCurrent(egl_display, defaultSfc, defaultSfc, ctx);
        updateSurfaceAvailable();
        return;
    }

    sfc = eglCreateWindowSurface(egl_display, cfg, win, nullptr);
    if (sfc == EGL_NO_SURFACE)
        return vprintEglError("eglCreateWindowSurface failed", __LINE__);

    if (eglMakeCurrent(egl_display, sfc, sfc, ctx) != EGL_TRUE) {
        updateSurfaceAvailable();
        return vprintEglError("eglMakeCurrent failed", __LINE__);
    }

    eglSwapInterval(egl_display, 0);

    // We should redraw image at least once right after surface change
    if (state)
        state->surfaceAvailable = state->drawRequested = state->cursor.updated = win != defaultWin;

    glViewport(0, 0, ANativeWindow_getWidth(win), ANativeWindow_getHeight(win));
    log("Xlorie: new surface applied: %p\n", sfc);
}

static void lockServerState(struct lorie_shared_server_state *state, int connFd) {
    state->rendererWaiting = TRUE;
    lorie_mutex_lock(&state->lock, &state->lockingPid, connFd);
    __atomic_store_n(&state->rendererWaiting, 0, __ATOMIC_RELEASE);
    syscall(SYS_futex, &state->rendererWaiting, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

static void syncRootForGpu(LorieBuffer *root) {
    void *mapped;
    if (LorieBuffer_description(root)->type != LORIEBUFFER_AHARDWAREBUFFER)
        return;
    if (LorieBuffer_isLocked(root))
        LorieBuffer_unlock(root);
    LorieBuffer_lock(root, &mapped);
}

// Keeps the shown region still while the cursor stays inside it, panning only when the cursor
// enters the 5% band near an edge.
static float panToCursor(float offset, float cursor, float shown, float total) {
    float edge = shown * 0.05f;
    if (cursor < offset + edge)
        offset = cursor - edge;
    else if (cursor > offset + shown - edge)
        offset = cursor - shown + edge;
    return fmaxf(0.f, fminf(offset, total - shown));
}

void Renderer::uploadCursor() {
    log("Xlorie: updating cursor\n");
    lorie_mutex_lock(&state->cursor.lock, &state->cursor.lockingPid, connFd());
    state->cursor.updated = false;
    bindTexture(cursor.id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei) state->cursor.width, (GLsizei) state->cursor.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, state->cursor.bits);
    lorie_mutex_unlock(&state->cursor.lock, &state->cursor.lockingPid);
}

// Draws a part of the root window belonging to the second monitor to the window at the external display.
void Renderer::redrawSecondLocked(LorieBuffer* buffer, const struct lorie_monitor_area* area, float cursorX, float cursorY) {
    int surfaceW = ANativeWindow_getWidth(secondWin), surfaceH = ANativeWindow_getHeight(secondWin);
    float scale = fminf((float) surfaceW / (float) area->width, (float) surfaceH / (float) area->height);
    int w = (int) lroundf((float) area->width * scale), h = (int) lroundf((float) area->height * scale);
    EGLSync fence;

    // The mode is up to 7 pixels narrower than the window, it is better to stretch it than to show a black line
    if (surfaceW - w < CVT_H_GRANULARITY)
        w = surfaceW;
    if (surfaceH - h < CVT_H_GRANULARITY)
        h = surfaceH;

    if (eglMakeCurrent(egl_display, secondSfc, secondSfc, ctx) != EGL_TRUE)
        return (void) printEglError("eglMakeCurrent failed (second monitor)", __LINE__);

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, surfaceW, surfaceH);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport((surfaceW - w) / 2, (surfaceH - h) / 2, w, h);

    lockServerState(state, connFd());
    if (state->rendererRelock)
        syncRootForGpu(buffer);

    LorieBuffer_bindTexture(buffer);
    drawPicture(buffer, (float) area->x, (float) area->y, (float) area->width, (float) area->height, area, (float) w, (float) h);
    fence = eglCreateSyncKHR(egl_display, EGL_SYNC_FENCE_KHR, nullptr);
    glFlush();
    drawCursor((float) area->width, (float) area->height, (float) area->x, (float) area->y, cursorX, cursorY);
    glFlush();

    waitForFence(egl_display, fence, 0);
    lorie_mutex_unlock(&state->lock, &state->lockingPid);

    if (eglSwapBuffers(egl_display, secondSfc) != EGL_TRUE)
        printEglError("Failed to swap buffers (second monitor)", __LINE__);

    eglMakeCurrent(egl_display, sfc, sfc, ctx);
}

void Renderer::redrawLocked(bool* waitingForBuffers) {
    const LorieBuffer_Desc *desc = nullptr;
    EGLSync fence;

    // The buffer will not be released until this function ends, but main thread can modify buffer list
    pthread_spin_lock(&bufferLock);
    LorieBuffer *buffer = LorieBufferList_findById(&buffers, state->rootWindowTextureID);
    // Probably X server requested us to draw removed buffer and immediately requested to remove it. Let's display it one last time.
    if (!buffer)
        buffer = LorieBufferList_findById(&removedBuffers, state->rootWindowTextureID);
    if (!buffer)
        *waitingForBuffers = true;
    pthread_spin_unlock(&bufferLock);
    if (!buffer) {
        log("Buffer %llu not found", state->rootWindowTextureID);
        return;
    }

    desc = LorieBuffer_description(buffer);

    // Part of the root window the main display shows, the rest of it belongs to the second monitor.
    const struct lorie_monitor_area area = state->layout.main, secondArea = state->layout.second;
    if (desc->width != state->layout.rootWidth || desc->height != state->layout.rootHeight) {
        log("Buffer %llu does not fit the layout, expecting %dx%d, got %dx%d", state->rootWindowTextureID,
            state->layout.rootWidth, state->layout.rootHeight, desc->width, desc->height);
        // Otherwise rendererShouldWait sees drawRequested or a pending cursor update and busy-spins
        // retrying this same mismatch instead of waiting for the buffer of the requested size.
        state->drawRequested = state->secondDrawRequested = FALSE;
        *waitingForBuffers = true;
        return;
    }

    const bool hasSecond = secondSfc != EGL_NO_SURFACE && secondArea.width;
    const bool cursorChanged = state->cursor.moved || state->cursor.updated;
    if (hasSecond) {
        state->cursor.moved = FALSE;
        if (state->cursor.updated)
            uploadCursor();
    }

    auto cursorX = (float) state->cursor.x, cursorY = (float) state->cursor.y; // snapshot, cursor.x/y is updated lock-free
    if (hasSecond) {
        // Only the monitor having something changed is redrawn. The cursor must be erased from the one it left,
        // and it is considered to be on both of them near the border, its image is up to 512 pixels wide.
        const bool onMain = cursorX - 512.f < (float) area.width, onSecond = cursorX + 512.f >= (float) secondArea.x;
        const bool redrawMain = state->drawRequested || (cursorChanged && (onMain || cursorWasOnMain));
        const bool redrawSecond = state->secondDrawRequested || (cursorChanged && (onSecond || cursorWasOnSecond));
        cursorWasOnMain = onMain;
        cursorWasOnSecond = onSecond;

        state->secondDrawRequested = false;
        if (redrawSecond)
            redrawSecondLocked(buffer, &secondArea, cursorX, cursorY);

        if (win != defaultWin && !redrawMain) {
            // Do not touch drawRequested here, it could be set after we checked it
            state->waitForNextFrame = true;
            state->renderedFrames++;
            return;
        }
    } else {
        state->secondDrawRequested = false;
        cursorWasOnMain = cursorWasOnSecond = true;
    }

    if (win == defaultWin) {
        // Only the second monitor is visible. The main window is redrawn completely once its surface is back
        if (state->cursor.updated)
            uploadCursor();
        state->cursor.moved = state->drawRequested = FALSE;
        state->waitForNextFrame = true;
        return;
    }

    int alignedExpectedW = expectedW - (expectedW % CVT_H_GRANULARITY);

    if (!expectedW || !expectedH || area.height != expectedH ||
        (area.width != alignedExpectedW && area.width != expectedW)) {
        log("Buffer %llu is not of expected size, expecting %dx%d or %dx%d, got %dx%d",
            state->rootWindowTextureID, alignedExpectedW, expectedH, expectedW, expectedH,
            area.width, area.height);
        // Otherwise rendererShouldWait sees drawRequested or a pending cursor update and busy-spins
        // retrying this same mismatch instead of waiting for the buffer of the requested size.
        state->drawRequested = FALSE;
        *waitingForBuffers = !hasSecond;
        return;
    }

    int surfaceH = ANativeWindow_getHeight(win);
    int surfaceW = ANativeWindow_getWidth(win);
    int renderViewportX = viewportX, renderViewportY = viewportY, renderViewportW = viewportW, renderViewportH = viewportH;
    float destinationScaleX = 1.f, destinationScaleY = 1.f;
    if (zoomPercent > 100 && viewportW > 0 && viewportH > 0) {
        float requestedScale = (float) zoomPercent / 100.f;
        float centerX = (float) viewportX + (float) viewportW / 2.f;
        float centerY = (float) viewportY + (float) viewportH / 2.f;
        float maxW = 2.f * fminf(centerX, (float) surfaceW - centerX);
        float maxH = 2.f * fminf(centerY, (float) surfaceH - centerY);
        destinationScaleX = fminf(requestedScale, maxW / (float) viewportW);
        destinationScaleY = fminf(requestedScale, maxH / (float) viewportH);
        if (destinationScaleX < 1.f)
            destinationScaleX = 1.f;
        if (destinationScaleY < 1.f)
            destinationScaleY = 1.f;

        renderViewportW = (int) lroundf((float) viewportW * destinationScaleX);
        renderViewportH = (int) lroundf((float) viewportH * destinationScaleY);
        renderViewportX = (int) lroundf(centerX - (float) renderViewportW / 2.f);
        renderViewportY = (int) lroundf(centerY - (float) renderViewportH / 2.f);
    }

    auto sourceWidth = (float) area.width, sourceHeight = (float) area.height;
    auto logicalSourceWidth = (float) expectedW, logicalSourceHeight = (float) expectedH;
    if (zoomPercent > 100) {
        float requestedScale = (float) zoomPercent / 100.f;
        sourceWidth = (float) expectedW * destinationScaleX / requestedScale;
        sourceHeight = (float) expectedH * destinationScaleY / requestedScale;
        logicalSourceWidth = sourceWidth;
        logicalSourceHeight = sourceHeight;
    }

    // The soft keyboard hides the bottom of the picture instead of the picture shrinking for it,
    // so only the part fitting above it is drawn, at the same scale as the whole picture.
    int cut = renderViewportY + renderViewportH - (viewportY + viewportH - hiddenBottom);
    bool bottomHidden = hiddenBottom > 0 && cut > 0 && cut < renderViewportH;
    if (bottomHidden) {
        float shown = (float) (renderViewportH - cut) / (float) renderViewportH;
        sourceHeight *= shown;
        logicalSourceHeight *= shown;
        renderViewportH -= cut;
    }

    // The keyboard swaps the zone the picture is at for the one it was left at on the other side of
    // the switch. Zoomed in the picture pans on its own while the keyboard is away, so there it is
    // only put back once the keyboard is gone, to where it was before the keyboard covered it.
    if (bottomHidden != bottomWasHidden) {
        bottomWasHidden = bottomHidden;
        float other = hiddenPanSourceTop;
        hiddenPanSourceTop = panSourceTop;
        if (other >= 0.f && (!bottomHidden || zoomPercent == 100))
            panSourceTop = other;
    }

    if (pinchAnchorSourceX >= 0.f) {
        panSourceLeft = fmaxf(0.f, fminf(pinchAnchorSourceX - pinchAnchorFracX * sourceWidth, (float) expectedW - sourceWidth));
        panSourceTop = fmaxf(0.f, fminf(pinchAnchorSourceY - pinchAnchorFracY * sourceHeight, (float) expectedH - sourceHeight));
    } else {
        // Cursor tracking while zoomed in is opt-out; a vertical shrink caused by the keyboard
        // hiding the bottom (rather than by zoom) always tracks the cursor regardless of that.
        bool trackCursor = followCursorPan || zoomPercent == 100;

        // The buffer can be a few pixels narrower than the screen because of the mode granularity,
        // so panning horizontally only makes sense when zoomed in.
        panSourceLeft = zoomPercent > 100 && trackCursor
                        ? panToCursor(panSourceLeft, cursorX, sourceWidth, (float) expectedW)
                        : (zoomPercent > 100 ? panSourceLeft : 0.f);
        panSourceTop = sourceHeight < (float) expectedH && trackCursor
                       ? panToCursor(panSourceTop, cursorY, sourceHeight, (float) expectedH)
                       : (sourceHeight < (float) expectedH ? panSourceTop : 0.f);
    }
    float sourceLeft = panSourceLeft, sourceTop = panSourceTop;

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, surfaceW, surfaceH);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glViewport(renderViewportX, surfaceH - renderViewportY - renderViewportH, renderViewportW, renderViewportH);

    reportViewport(renderViewportX, renderViewportY, renderViewportW, renderViewportH,
                   sourceLeft, sourceTop, logicalSourceWidth, logicalSourceHeight);

    // We should signal X server to not use root window while we actively copy it
    lockServerState(state, connFd());
    if (state->rendererRelock)
        syncRootForGpu(buffer);
    state->drawRequested = FALSE;

    LorieBuffer_bindTexture(buffer);
    drawPicture(buffer, sourceLeft, sourceTop, sourceWidth, sourceHeight, &area, (float) renderViewportW, (float) renderViewportH);
    fence = eglCreateSyncKHR(egl_display, EGL_SYNC_FENCE_KHR, nullptr);
    glFlush();

    if (!hasSecond) {
        if (state->cursor.updated)
            uploadCursor();
        state->cursor.moved = FALSE;
    }
    drawCursor(sourceWidth, sourceHeight, sourceLeft, sourceTop, cursorX, cursorY);
    glFlush();

    // Wait until root window drawing is finished before giving control back to X server
    waitForFence(egl_display, fence, 0);
    state->waitForNextFrame = true;
    lorie_mutex_unlock(&state->lock, &state->lockingPid);

    if (eglSwapBuffers(egl_display, sfc) != EGL_TRUE)
        printEglError("Failed to swap buffers", __LINE__);

    // Perform a little drawing operation to make sure the next buffer is ready on the next invocation of drawing
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 1, 1);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    fence = eglCreateSyncKHR(egl_display, EGL_SYNC_FENCE_KHR, nullptr);
    waitForFence(egl_display, fence, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR);

    state->renderedFrames++;
}

bool Renderer::shouldWait(bool *waitingForBuffers) {
    bool buffersChanged;
    if (viewportChanged) {
        // setWindow drops the expected size, so the buffer rejected right after it fits again
        // as soon as the viewport is reapplied, and no new buffer is going to arrive.
        viewportChanged = false;
        *waitingForBuffers = false;
        if (state)
            state->drawRequested = true;
    }
    pthread_spin_lock(&bufferLock);
    buffersChanged = !xorg_list_is_empty(&addedBuffers) || !xorg_list_is_empty(&removedBuffers);
    pthread_spin_unlock(&bufferLock);
    if (stateChanged || windowChanged || secondWindowChanged || buffersChanged)
        // If there are pending changes we should process them immediately.
        return false;

    if (state) {
        if (lastRequestedBufferId != state->rootWindowTextureID)
            *waitingForBuffers = false;
        lastRequestedBufferId = state->rootWindowTextureID;
    }

    if (!state || !state->surfaceAvailable || state->waitForNextFrame || *waitingForBuffers)
        // Even in the case if there are pending changes, we can not draw it without rendering surface
        return true;

    if (state->drawRequested || state->secondDrawRequested || state->cursor.moved || state->cursor.updated)
        // X server reported drawing or cursor changes, no need to wait.
        return false;

    // Probably spurious wake, no changes we can work with.
    return true;
}

void Renderer::threadLoop() {
    LorieBuffer* buf;
    bool waitingForBuffers = false;
    while (!stopping) {
        while (!stopping && shouldWait(&waitingForBuffers))
            pthread_cond_wait(stateCond, &stateLock);
        if (stopping)
            break;

        if (stateChanged) {
            struct lorie_shared_server_state* oldState = nullptr;
            if (state && pendingState != state)
                oldState = state;

            state = pendingState;
            pendingState = nullptr;
            stateChanged = false;
            waitingForBuffers = false;

            if (state)
                updateSurfaceAvailable();
            else {
                if (win != defaultWin) {
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                    eglSwapBuffers(egl_display, sfc);
                }
                if (secondSfc != EGL_NO_SURFACE && eglMakeCurrent(egl_display, secondSfc, secondSfc, ctx) == EGL_TRUE) {
                    glClearColor(0, 0, 0, 1);
                    glClear(GL_COLOR_BUFFER_BIT);
                    eglSwapBuffers(egl_display, secondSfc);
                    eglMakeCurrent(egl_display, sfc, sfc, ctx);
                }
            }

            if (oldState)
                munmap(oldState, sizeof(*oldState));
        }

        if (windowChanged)
            refreshContext();

        if (secondWindowChanged)
            refreshSecondWindow();

        // Attach all pending buffers to GL.
        pthread_spin_lock(&bufferLock);
        while((buf = LorieBufferList_first(&addedBuffers))) {
            LorieBuffer_attachToGL(buf);
            LorieBuffer_addToList(buf, &buffers);
            waitingForBuffers = false;
        }
        pthread_spin_unlock(&bufferLock);

        pthread_cond_signal(&stateChangeFinishCond);
        pthread_mutex_unlock(&stateLock);

        if (state && state->surfaceAvailable && !state->waitForNextFrame &&
            (state->drawRequested || state->secondDrawRequested || state->cursor.moved || state->cursor.updated))
            redrawLocked(&waitingForBuffers);

        pthread_spin_lock(&bufferLock);
        // Remove all buffers which were attached to GL.
        while((buf = LorieBufferList_first(&removedBuffers)))
            LorieBuffer_release(buf);
        pthread_spin_unlock(&bufferLock);
        pthread_mutex_lock(&stateLock);
    }
    pthread_mutex_unlock(&stateLock);

    // Runs on the renderer thread: safe to touch GL/EGL here, they are thread-affine.
    removeAllBuffers();
    pthread_spin_lock(&bufferLock);
    while ((buf = LorieBufferList_first(&removedBuffers)))
        LorieBuffer_release(buf);
    pthread_spin_unlock(&bufferLock);

    if (state) {
        munmap(state, sizeof(*state));
        state = nullptr;
    }

    glDeleteProgram(g_texture_program);
    glDeleteProgram(g_texture_program_bgra);
    for (auto& p: reducing)
        glDeleteProgram(p.program);
    glDeleteTextures(1, &cursor.id);
    eglMakeCurrent(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (secondSfc != EGL_NO_SURFACE)
        eglDestroySurface(egl_display, secondSfc);
    if (secondWin)
        ANativeWindow_release(secondWin);
    if (sfc != defaultSfc) // defensive; setWindow(nullptr) already reverts this before onDetachedFromWindow runs
        eglDestroySurface(egl_display, sfc);
    eglDestroySurface(egl_display, defaultSfc);
    eglDestroyContext(egl_display, ctx);
    // Intentionally not calling eglTerminate(egl_display): the EGLDisplay is a process-wide
    // driver connection, not a per-instance resource.
    ANativeWindow_release(defaultWin);
    munmap(stateCond, sizeof(pthread_cond_t));
    close(stateCondFd);
    jvm->DetachCurrentThread();
}

static GLuint loadShader(GLenum shaderType, const char* pSource) {
    GLint compiled = 0, infoLen = 0;
    GLuint shader = glCreateShader(shaderType);
    if (!shader)
        return 0;

    glShaderSource(shader, 1, &pSource, nullptr);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled)
        return shader;

    glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &infoLen);
    if (infoLen) {
        char buf[infoLen];
        glGetShaderInfoLog(shader, infoLen, nullptr, buf);
        log("renderer: Could not compile shader %d:\n%s\n", shaderType, buf);
    }
    glDeleteShader(shader);

    return 0;
}

static GLuint createProgram(const char* p_vertex_source, const char* p_fragment_source) {
    GLuint program, vertexShader, pixelShader;
    GLint linkStatus = GL_FALSE, bufLength = 0;
    vertexShader = loadShader(GL_VERTEX_SHADER, p_vertex_source);
    pixelShader = loadShader(GL_FRAGMENT_SHADER, p_fragment_source);
    if (!pixelShader || !vertexShader) {
        return 0;
    }

    program = glCreateProgram();
    if (!program)
        return 0;

    glAttachShader(program, vertexShader);
    glAttachShader(program, pixelShader);
    glLinkProgram(program);
    glGetProgramiv(program, GL_LINK_STATUS, &linkStatus);
    if (linkStatus == GL_TRUE)
        return program;

    glGetProgramiv(program, GL_INFO_LOG_LENGTH, &bufLength);
    if (bufLength) {
        char buf[bufLength];
        glGetProgramInfoLog(program, bufLength, nullptr, buf);
        log("renderer: Could not link program:\n%s\n", buf);
    }
    glDeleteProgram(program);

    return 0;
}

void Renderer::drawRegion(GLuint id, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint8_t flip) {
    float coords[16] = {
        x0, -y0, u0, v0,
        x1, -y0, u1, v0,
        x0, -y1, u0, v1,
        x1, -y1, u1, v1,
    };

    GLuint p = flip ? gv_pos_bgra : gv_pos, c = flip ? gv_coords_bgra : gv_coords;

    glActiveTexture(GL_TEXTURE0);
    glUseProgram(flip ? g_texture_program_bgra : g_texture_program);
    if (id)
        glBindTexture(GL_TEXTURE_2D, id);

    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filtering);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filtering);
    glVertexAttribPointer(p, 2, GL_FLOAT, GL_FALSE, 16, coords);
    glVertexAttribPointer(c, 2, GL_FLOAT, GL_FALSE, 16, &coords[2]);
    glEnableVertexAttribArray(p);
    glEnableVertexAttribArray(c);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); checkGlError();
}

// The program which reduces the picture, compiled again when another number of pixels has to be read
bool Renderer::prepareReducing(int taps) {
    if (taps == reducingTaps)
        return reducing[0].program && reducing[1].program;

    for (int i = 0; i < 2; i++) {
        char source[sizeof(reducingShaderBgraSrc) + 32];
        auto& p = reducing[i];
        if (p.program)
            glDeleteProgram(p.program);
        snprintf(source, sizeof(source), "#define TAPS %d\n%s", taps, i ? reducingShaderBgraSrc : reducingShaderSrc);
        p.program = createProgram(vertexShaderSrc, source);
        if (p.program) {
            p.position = glGetAttribLocation(p.program, "position");
            p.texCoords = glGetAttribLocation(p.program, "texCoords");
            p.size = glGetUniformLocation(p.program, "size");
            p.reduction = glGetUniformLocation(p.program, "reduction");
            p.bounds = glGetUniformLocation(p.program, "bounds");
        }
    }
    reducingTaps = taps;
    log("renderer: the picture is reduced reading %dx%d pixels%s", taps, taps, reducing[0].program && reducing[1].program ? "" : ": FAILED");
    return reducing[0].program && reducing[1].program;
}

// Draws a part of the root window to the current viewport, which has the given size. The texture of the buffer is already bound.
void Renderer::drawPicture(LorieBuffer* buffer, float left, float top, float width, float height, const struct lorie_monitor_area* area, float targetW, float targetH) {
    const LorieBuffer_Desc *desc = LorieBuffer_description(buffer);
    const float textureW = desc->type == LORIEBUFFER_FD ? (float) desc->stride : (float) desc->width, textureH = (float) desc->height;
    const float u0 = left / textureW, v0 = top / textureH, u1 = (left + width) / textureW, v1 = (top + height) / textureH;
    const bool rgba = LorieBuffer_isRgba(buffer);
    const float reductionX = fmaxf(1.f, width / targetW), reductionY = fmaxf(1.f, height / targetH), reductionMax = fmaxf(reductionX, reductionY);

    // The picture can be some pixels wider or narrower than the window because of the mode granularity, that is not a reduction.
    // GL_NEAREST is a choice of the user.
    if (filtering != GL_LINEAR || reductionMax < 1.05f || !prepareReducing(2 * (int) ceilf(2.f * fminf(reductionMax, 3.f) - 0.02f))) {
        drawRegion(0, -1.f, -1.f, 1.f, 1.f, u0, v0, u1, v1, rgba);
        return;
    }

    const float coords[16] = {
        -1.f, 1.f, u0, v0,
        1.f, 1.f, u1, v0,
        -1.f, -1.f, u0, v1,
        1.f, -1.f, u1, v1,
    };
    const auto& p = reducing[rgba ? 1 : 0];

    glActiveTexture(GL_TEXTURE0);
    glUseProgram(p.program);
    // Exactly one pixel is read each time
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glUniform2f(p.size, textureW, textureH);
    glUniform2f(p.reduction, fminf(reductionX, 3.f), fminf(reductionY, 3.f));
    glUniform4f(p.bounds, (float) area->x, (float) area->y, (float) (area->x + area->width - 1), (float) (area->y + area->height - 1));
    glVertexAttribPointer(p.position, 2, GL_FLOAT, GL_FALSE, 16, coords);
    glVertexAttribPointer(p.texCoords, 2, GL_FLOAT, GL_FALSE, 16, &coords[2]);
    glEnableVertexAttribArray(p.position);
    glEnableVertexAttribArray(p.texCoords);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); checkGlError();
}

void Renderer::drawCursor(float displayWidth, float displayHeight, float sourceLeft, float sourceTop, float cursorX, float cursorY) {
    float x, y, w, h;

    if (!state->cursor.width || !state->cursor.height || !state->cursor.visible)
        return;

    x = 2.f * (cursorX - sourceLeft - (float) state->cursor.xhot) / displayWidth - 1.f;
    y = 2.f * (cursorY - sourceTop - (float) state->cursor.yhot) / displayHeight - 1.f;
    w = 2.f * (float) state->cursor.width / displayWidth;
    h = 2.f * (float) state->cursor.height / displayHeight;
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    drawRegion(cursor.id, x, y, x + w, y + h, 0.f, 0.f, 1.f, 1.f, false);
    glDisable(GL_BLEND);
}

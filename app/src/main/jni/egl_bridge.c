/*
 * DroidBridge Launcher native runtime bridge component.
 *
 * Original project:
 *
 * Original license: GNU Lesser General Public License v3.0,
 * unless this file or a bundled component states a different license.
 *
 * DroidBridge modifications:
 * Copyright (c) 2026 DNA Mobile Applications.
 *
 * SPDX-License-Identifier: LGPL-3.0-only
 */

#include <jni.h>
#include <assert.h>
#include <dlfcn.h>

#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>

#include <EGL/egl.h>
#include <GL/osmesa.h>
#include "ctxbridges/egl_loader.h"
#include "ctxbridges/osmesa_loader.h"
#include "ctxbridges/renderer_config.h"
#include "ctxbridges/virgl_bridge.h"
#include "driver_helper/nsbypass.h"

#ifdef GLES_TEST
#include <GLES2/gl2.h>
#endif

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/rect.h>
#include <string.h>
#include <environ/environ.h>
#include <android/dlext.h>
#include <time.h>
#include <android/looper.h>
#include <sys/eventfd.h>
#include "utils.h"
#include "ctxbridges/bridge_tbl.h"
#include "ctxbridges/osm_bridge.h"

#define GLFW_CLIENT_API 0x22001
/* Consider GLFW_NO_API as Vulkan API */
#define GLFW_NO_API 0
#define GLFW_OPENGL_API 0x30001

// This means that the function is an external API and that it will be used
#define EXTERNAL_API __attribute__((used))
// This means that you are forced to have this function/variable for ABI compatibility
#define ABI_COMPAT __attribute__((unused))

static bool env_enabled(const char* value);

/* Cleanroom 0.7+ (lwjgly) owns its SDL3 GL context. These helpers are provided
 * by sdl3_native_window_bridge.c in the same runtime image and are used only
 * when DROIDBRIDGE_CLEANROOM_OWNS_SDL3=1. */
void* droidbridge_sdl3_get_current_gl_context(void);
int droidbridge_sdl3_make_existing_gl_context_current(void* context, const char* reason);
int droidbridge_sdl3_swap_existing_gl_window(void);
int droidbridge_sdl3_set_existing_gl_swap_interval(int interval);
/* Defined later in this file; used by the Cleanroom render-thread VSync drain. */
EXTERNAL_API void droidbridgeSwapInterval(int interval);

static bool db_cleanroom_owns_sdl3(void) {
    return env_enabled(getenv("DROIDBRIDGE_CLEANROOM_OWNS_SDL3"));
}
/*
 * Cleanroom 0.7+ owns an SDL3/MobileGlues context whose EGL cache lives on
 * Minecraft's client/render thread. GameActivity's live options observer may
 * reach native code from another thread. Never call SDL_GL_SetSwapInterval or
 * the wrapped EGL interval helper from that foreign thread: the provider's
 * thread-local cached display/context is intentionally absent there.
 *
 * Store the requested interval here and consume it at the next
 * droidbridgeSwapBuffers() on the render thread.
 */
static volatile int g_cleanroomPendingSwapInterval = -1;
/* Diagnostic-only Cleanroom world-entry probe. Keep this completely outside
 * presentation behavior: it only records successful frame boundaries after
 * Minecraft switches to grabbed gameplay. v71 extends the first-frame window
 * so a post-grab native abort cannot hide behind the old 8-line log cap. */
static uint64_t g_cleanroomGrabbedSwapProbeCount = 0;
#define DROIDBRIDGE_CLEANROOM_SWAP_PROBE_VERBOSE_FRAMES 64ULL
#define DROIDBRIDGE_CLEANROOM_SWAP_PROBE_PERIODIC_FRAMES 60ULL
typedef const char* (*db_native_glfw_abi_version_fn)(void);
typedef int (*db_native_glfw_has_required_exports_fn)(void);
typedef void (*db_native_glfw_configure_global_fn)(const char*, const char*, int);
typedef void (*db_native_glfw_surface_window_fn)(ANativeWindow*, int, int);
typedef void (*db_native_glfw_resize_fn)(int, int);
typedef void (*db_native_glfw_void_fn)(void);
typedef void* (*db_native_glfw_create_context_fn)(void*);
typedef void (*db_native_glfw_make_current_fn)(void*);
typedef void (*db_native_glfw_swap_buffers_fn)(void);
typedef EGLDisplay (*db_egl_get_current_display_fn)(void);
typedef EGLContext (*db_egl_get_current_context_fn)(void);
typedef EGLBoolean (*db_egl_swap_interval_fn)(EGLDisplay, EGLint);
typedef EGLBoolean (*db_egl_make_current_fn)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef EGLint (*db_egl_get_error_fn)(void);

static void* db_native_glfw_handle = NULL;
static int db_native_glfw_surface_attached = 0;
/*
 * Set only after droidbridgeCreateContext() has successfully rebound the
 * NativeGLFW EGL context on Minecraft's game/render thread. 26.x may resolve
 * libGLDroidBridge.so after this point; releasing the context from the linker
 * hook then leaves LWJGL GL.createCapabilities() with no current context.
 * Keep the old handoff behavior only for the true pre-context preload path.
 */
static int db_native_glfw_game_context_ready = 0;
/* Snapshot 4+ SDL3 pre-context ownership. This extra ANativeWindow reference and
 * the NativeGLFW EGLWindowSurface exist only while LWJGL resolves Mesa symbols.
 * They must be destroyed before SDL3 calls eglCreateWindowSurface on the same
 * Android window, otherwise Mesa correctly returns EGL_BAD_ALLOC. */
static ANativeWindow* db_native_glfw_sdl3_precontext_window = NULL;
static int db_native_glfw_sdl3_precontext_window_owned = 0;
static uint64_t db_native_glfw_swap_counter = 0;

/*
 * NativeGLFW owns the Mesa EGLDisplay/EGLContext. The generic GLBridge table
 * therefore cannot apply eglSwapInterval for this route. Resolve the EGL
 * functions from the exact provider NativeGLFW uses and apply the interval on
 * the render thread while that context is current.
 */
static void* db_native_glfw_egl_handle = NULL;
static db_egl_get_current_display_fn db_native_glfw_egl_get_current_display = NULL;
static db_egl_get_current_context_fn db_native_glfw_egl_get_current_context = NULL;
static db_egl_swap_interval_fn db_native_glfw_egl_swap_interval = NULL;
static db_egl_make_current_fn db_native_glfw_egl_make_current = NULL;
static db_egl_get_error_fn db_native_glfw_egl_get_error = NULL;
static volatile int db_native_glfw_requested_swap_interval = -1;
static volatile int db_native_glfw_swap_interval_dirty = 0;
static int db_native_glfw_egl_symbols_logged = 0;
static int db_native_glfw_swap_deferred_logged = 0;
static void db_native_glfw_reapply_swap_interval_if_needed(const char* reason);
static void* db_fast_exit_watchdog_thread(void* unused) {
    (void) unused;
    sleep(4);
    printf("EGLBridge: fast exit watchdog exiting cleanly before Minecraft shutdown watchdog\n");
    fflush(stdout);
    _exit(0);
    return NULL;
}

static void db_arm_fast_exit_watchdog(void) {
    pthread_t thread;
    int rc = pthread_create(&thread, NULL, db_fast_exit_watchdog_thread, NULL);
    if (rc == 0) {
        pthread_detach(thread);
        printf("EGLBridge: fast exit watchdog armed\n");
        fflush(stdout);
    } else {
        printf("EGLBridge: fast exit watchdog failed to arm rc=%d\n", rc);
        fflush(stdout);
    }
}


static int db_native_glfw_enabled(void) {
    const char* value = getenv("DROIDBRIDGE_NATIVE_GLFW_KGSL");
    return env_enabled(value);
}

/*
 * Minecraft 26.x preloads OpenGL on a bootstrap thread before its render thread
 * starts. That route must release the context after resolving the GL library so
 * the render thread can claim it. Legacy LWJGLX/Cleanroom/BTA and the established
 * LWJGL 3 paths initialize capabilities immediately on the same thread, so they
 * must keep the context current.
 *
 * The launcher enables this only for 26.x+ profiles through:
 *   DROIDBRIDGE_NATIVE_GLFW_CONTEXT_HANDOFF=1
 *
 * Defaulting to disabled preserves the known-working behavior for every older
 * Minecraft/LWJGL profile.
 */
static int db_native_glfw_linkerhook_handoff_enabled(void) {
    return env_enabled(getenv("DROIDBRIDGE_NATIVE_GLFW_CONTEXT_HANDOFF"));
}

/*
 * Minecraft 26.3 Direct Freedreno creates RenderPearl utility/test SDL windows
 * immediately after the linker bootstrap. Keeping NativeGLFW's bootstrap Mesa
 * context alive after destroying its EGLSurface leaves a context whose drawable
 * lifetime no longer matches SDL's real drawable ownership. Fully terminate only
 * that temporary owner before SDL creates its own Mesa context/display state.
 *
 * This is launcher-gated so 26.2, legacy LWJGL, Zink and every non-KGSL route keep
 * their established NativeGLFW handoff semantics.
 */
static int db_native_glfw_full_precontext_teardown_enabled(void) {
    return env_enabled(getenv("DROIDBRIDGE_NATIVE_GLFW_FULL_PRECONTEXT_TEARDOWN"));
}

static void db_native_glfw_fully_terminate_precontext(void* handle, const char* reason) {
    if (!db_native_glfw_full_precontext_teardown_enabled() || handle == NULL) return;

    typedef void (*db_native_glfw_terminate_fn)(void);
    db_native_glfw_terminate_fn terminate =
            (db_native_glfw_terminate_fn)dlsym(handle, "droidbridge_native_glfw_terminate");
    if (terminate == NULL) {
        const char* error = dlerror();
        printf("DroidBridgeNativeGLFW: 26.3 full precontext teardown unavailable reason=%s error=%s\n",
               reason ? reason : "unknown", error ? error : "unknown");
        fflush(stdout);
        return;
    }

    terminate();
    printf("DroidBridgeNativeGLFW: 26.3 full precontext teardown complete reason=%s state=surface+context+display-destroyed eglLibraryHandle=kept-open\n",
           reason ? reason : "unknown");
    fflush(stdout);
}

static void db_native_glfw_log_exports(void* handle) {
    if (handle == NULL) return;
    db_native_glfw_abi_version_fn version =
            (db_native_glfw_abi_version_fn) dlsym(handle, "droidbridge_native_glfw_abi_version");
    db_native_glfw_has_required_exports_fn has_exports =
            (db_native_glfw_has_required_exports_fn) dlsym(handle, "droidbridge_native_glfw_has_required_exports");
    printf("DroidBridgeNativeGLFW: loaded ABI=%s requiredExports=%d\n",
           version != NULL ? version() : "<missing-version-symbol>",
           has_exports != NULL ? has_exports() : 0);
}

static void* db_native_glfw_open(void) {
    if (db_native_glfw_handle != NULL) return db_native_glfw_handle;

    const char* explicit_path = getenv("DROIDBRIDGE_NATIVE_GLFW_LIB");
    if (explicit_path != NULL && explicit_path[0] != '\0') {
        dlerror();
        db_native_glfw_handle = dlopen(explicit_path, RTLD_NOW | RTLD_GLOBAL);
        if (db_native_glfw_handle != NULL) {
            printf("DroidBridgeNativeGLFW: dlopen explicit %s handle=%p\n", explicit_path, db_native_glfw_handle);
            db_native_glfw_log_exports(db_native_glfw_handle);
            return db_native_glfw_handle;
        }
        const char* error = dlerror();
        printf("DroidBridgeNativeGLFW: explicit dlopen failed %s error=%s\n", explicit_path, error ? error : "unknown");
    }

    dlerror();
    db_native_glfw_handle = dlopen("libdroidbridge_native_glfw_v82.so", RTLD_NOW | RTLD_GLOBAL);
    if (db_native_glfw_handle != NULL) {
        printf("DroidBridgeNativeGLFW: dlopen soname handle=%p\n", db_native_glfw_handle);
        db_native_glfw_log_exports(db_native_glfw_handle);
        return db_native_glfw_handle;
    }

    const char* error = dlerror();
    printf("DroidBridgeNativeGLFW: dlopen libdroidbridge_native_glfw_v82.so failed: %s\n", error ? error : "unknown");
    return NULL;
}

static int db_native_glfw_resolve_egl_swap_symbols(void) {
    if (db_native_glfw_egl_swap_interval != NULL &&
        db_native_glfw_egl_make_current != NULL &&
        db_native_glfw_egl_get_current_display != NULL &&
        db_native_glfw_egl_get_current_context != NULL) {
        return 1;
    }

    const char* egl_path = getenv("DROIDBRIDGE_NATIVE_GLFW_EGL");
    if (egl_path == NULL || egl_path[0] == '\0') egl_path = getenv("DROIDBRIDGE_MESA_EGL");
    if (egl_path == NULL || egl_path[0] == '\0') egl_path = getenv("DROIDBRIDGE_EGL");
    if (egl_path == NULL || egl_path[0] == '\0') egl_path = "libEGL_mesa.so";

    if (db_native_glfw_egl_handle == NULL) {
        dlerror();
        db_native_glfw_egl_handle = dlopen(egl_path, RTLD_NOW | RTLD_LOCAL);
        if (db_native_glfw_egl_handle == NULL) {
            const char* error = dlerror();
            if (!db_native_glfw_egl_symbols_logged) {
                printf("DroidBridgeNativeGLFW: VSync provider dlopen failed egl=%s error=%s\n",
                       egl_path, error ? error : "unknown");
                fflush(stdout);
                db_native_glfw_egl_symbols_logged = 1;
            }
            return 0;
        }
    }

    dlerror();
    db_native_glfw_egl_get_current_display =
            (db_egl_get_current_display_fn) dlsym(db_native_glfw_egl_handle, "eglGetCurrentDisplay");
    db_native_glfw_egl_get_current_context =
            (db_egl_get_current_context_fn) dlsym(db_native_glfw_egl_handle, "eglGetCurrentContext");
    db_native_glfw_egl_swap_interval =
            (db_egl_swap_interval_fn) dlsym(db_native_glfw_egl_handle, "eglSwapInterval");
    db_native_glfw_egl_make_current =
            (db_egl_make_current_fn) dlsym(db_native_glfw_egl_handle, "eglMakeCurrent");
    db_native_glfw_egl_get_error =
            (db_egl_get_error_fn) dlsym(db_native_glfw_egl_handle, "eglGetError");

    if (db_native_glfw_egl_get_current_display == NULL ||
        db_native_glfw_egl_get_current_context == NULL ||
        db_native_glfw_egl_swap_interval == NULL ||
        db_native_glfw_egl_make_current == NULL) {
        const char* error = dlerror();
        if (!db_native_glfw_egl_symbols_logged) {
            printf("DroidBridgeNativeGLFW: VSync provider missing EGL symbols egl=%s error=%s\n",
                   egl_path, error ? error : "unknown");
            fflush(stdout);
            db_native_glfw_egl_symbols_logged = 1;
        }
        return 0;
    }

    if (!db_native_glfw_egl_symbols_logged) {
        printf("DroidBridgeNativeGLFW: VSync provider ready egl=%s handle=%p\n",
               egl_path, db_native_glfw_egl_handle);
        fflush(stdout);
        db_native_glfw_egl_symbols_logged = 1;
    }
    return 1;
}

static int db_native_glfw_current_context_state(const char* reason) {
    if (!db_native_glfw_resolve_egl_swap_symbols()) {
        printf("DroidBridgeNativeGLFW: context validation unavailable reason=%s\n",
               reason ? reason : "unknown");
        fflush(stdout);
        return -1;
    }

    EGLDisplay display = db_native_glfw_egl_get_current_display();
    EGLContext context = db_native_glfw_egl_get_current_context();
    int current = display != EGL_NO_DISPLAY && context != EGL_NO_CONTEXT;
    if (!current) {
        EGLint error = db_native_glfw_egl_get_error != NULL
                ? db_native_glfw_egl_get_error()
                : EGL_SUCCESS;
        printf("DroidBridgeNativeGLFW: no current EGL context reason=%s display=%p context=%p err=0x%04x\n",
               reason ? reason : "unknown",
               (void*) display,
               (void*) context,
               error);
        fflush(stdout);
    }
    return current;
}

static int db_native_glfw_release_current_context(const char* reason) {
    if (!db_native_glfw_resolve_egl_swap_symbols()) return 0;

    EGLDisplay display = db_native_glfw_egl_get_current_display();
    EGLContext context = db_native_glfw_egl_get_current_context();
    if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT) return 1;

    if (db_native_glfw_egl_get_error != NULL) {
        (void) db_native_glfw_egl_get_error();
    }
    EGLBoolean ok = db_native_glfw_egl_make_current(
            display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    EGLint error = db_native_glfw_egl_get_error != NULL
            ? db_native_glfw_egl_get_error()
            : EGL_SUCCESS;
    printf("DroidBridgeNativeGLFW: released preload-thread EGL context reason=%s ok=%d err=0x%04x\n",
           reason ? reason : "unknown", ok == EGL_TRUE ? 1 : 0, error);
    fflush(stdout);
    return ok == EGL_TRUE ? 1 : 0;
}

static int db_native_glfw_make_current_checked(
        void* handle,
        void* window,
        const char* reason
) {
    if (handle == NULL) return 0;

    db_native_glfw_make_current_fn make_current =
            (db_native_glfw_make_current_fn) dlsym(handle, "droidbridge_native_glfw_make_current");
    if (make_current == NULL) {
        const char* error = dlerror();
        printf("DroidBridgeNativeGLFW: missing droidbridge_native_glfw_make_current error=%s\n",
               error ? error : "unknown");
        fflush(stdout);
        return 0;
    }

    make_current(window);
    int current = db_native_glfw_current_context_state(reason);
    if (current == 1) {
        db_native_glfw_reapply_swap_interval_if_needed(
                reason ? reason : "makeCurrent");
        return 1;
    }

    if (current < 0) {
        // Validation is unavailable on this provider. Preserve the prior behavior
        // rather than breaking renderers that do not export EGL query symbols.
        printf("DroidBridgeNativeGLFW: %s makeCurrent validation unavailable; preserving compatibility\n",
               reason ? reason : "unknown");
        fflush(stdout);
        return 1;
    }

    printf("DroidBridgeNativeGLFW: %s failed to make nativeglfw context current\n",
           reason ? reason : "unknown");
    fflush(stdout);
    return 0;
}

static int db_native_glfw_apply_swap_interval(int interval, const char* reason) {
    int normalized = interval > 0 ? 1 : 0;
    __atomic_store_n(&db_native_glfw_requested_swap_interval, normalized, __ATOMIC_RELAXED);
    __atomic_store_n(&db_native_glfw_swap_interval_dirty, 1, __ATOMIC_RELAXED);

    if (!db_native_glfw_enabled() || !db_native_glfw_resolve_egl_swap_symbols()) {
        return 0;
    }

    EGLDisplay display = db_native_glfw_egl_get_current_display();
    EGLContext context = db_native_glfw_egl_get_current_context();
    if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT) {
        if (!db_native_glfw_swap_deferred_logged) {
            printf("DroidBridgeNativeGLFW: eglSwapInterval(%d) deferred reason=%s display=%p context=%p\n",
                   normalized, reason ? reason : "unknown", (void*) display, (void*) context);
            fflush(stdout);
            db_native_glfw_swap_deferred_logged = 1;
        }
        return 0;
    }

    if (db_native_glfw_egl_get_error != NULL) {
        (void) db_native_glfw_egl_get_error();
    }
    EGLBoolean ok = db_native_glfw_egl_swap_interval(display, normalized);
    EGLint error = db_native_glfw_egl_get_error != NULL ? db_native_glfw_egl_get_error() : EGL_SUCCESS;
    if (ok == EGL_TRUE) {
        __atomic_store_n(&db_native_glfw_swap_interval_dirty, 0, __ATOMIC_RELAXED);
        db_native_glfw_swap_deferred_logged = 0;
    }

    printf("DroidBridgeNativeGLFW: eglSwapInterval(%d) reason=%s ok=%d err=0x%04x display=%p context=%p\n",
           normalized,
           reason ? reason : "unknown",
           ok == EGL_TRUE ? 1 : 0,
           error,
           (void*) display,
           (void*) context);
    fflush(stdout);
    return ok == EGL_TRUE ? 1 : 0;
}

static void db_native_glfw_reapply_swap_interval_if_needed(const char* reason) {
    int requested = __atomic_load_n(&db_native_glfw_requested_swap_interval, __ATOMIC_RELAXED);
    int dirty = __atomic_load_n(&db_native_glfw_swap_interval_dirty, __ATOMIC_RELAXED);
    if (requested >= 0 && dirty) {
        db_native_glfw_apply_swap_interval(requested, reason);
    }
}

static void db_native_glfw_configure_if_available(void* handle) {
    if (handle == NULL) return;
    db_native_glfw_configure_global_fn configure =
            (db_native_glfw_configure_global_fn) dlsym(handle, "droidbridge_native_glfw_configure_global");
    if (configure == NULL) {
        const char* error = dlerror();
        printf("DroidBridgeNativeGLFW: missing droidbridge_native_glfw_configure_global error=%s\n", error ? error : "unknown");
        return;
    }

    const char* egl = getenv("DROIDBRIDGE_NATIVE_GLFW_EGL");
    if (egl == NULL || egl[0] == '\0') egl = getenv("DROIDBRIDGE_MESA_EGL");
    if (egl == NULL || egl[0] == '\0') egl = getenv("DROIDBRIDGE_EGL");
    if (egl == NULL || egl[0] == '\0') egl = "libEGL_mesa.so";

    const char* driver = getenv("DROIDBRIDGE_NATIVE_GLFW_DRIVER");
    if (driver == NULL || driver[0] == '\0') driver = getenv("DROIDBRIDGE_MESA_DRIVER");
    if (driver == NULL || driver[0] == '\0') driver = "kgsl";

    configure(egl, driver, 1);
    printf("DroidBridgeNativeGLFW: configured egl=%s driver=%s desktopGl=1\n", egl, driver);
}

/*
 * Minecraft 26.3 Snapshot 4+ publishes its Android Surface through SDL3 instead
 * of calling the legacy JREUtils.setupBridgeWindow() path. The SDL bridge stores
 * the acquired ANativeWindow pointer in this process-wide environment variable.
 *
 * LWJGL resolves desktop OpenGL entry points before SDL3 creates its real render
 * context. Adopt the already-published window here so NativeGLFW can create a
 * short-lived Mesa context for function resolution, matching the working
 * Snapshot 3 startup order. The linker-hook handoff releases that context before
 * SDL3 creates and owns the actual game context.
 */
static ANativeWindow* db_native_glfw_adopt_sdl3_published_window(const char* reason) {
    if (droidbridge_environ == NULL) return NULL;

    const char* pointer_text = getenv("DROIDBRIDGE_SDL3_ANATIVEWINDOW_PTR");
    if (pointer_text == NULL || pointer_text[0] == '\0') return droidbridge_environ->droidbridgeWindow;

    errno = 0;
    char* end = NULL;
    uintptr_t pointer_value = (uintptr_t) strtoull(pointer_text, &end, 16);
    if (errno != 0 || end == pointer_text || (end != NULL && *end != '\0') || pointer_value == 0) {
        printf("DroidBridgeNativeGLFW: invalid SDL3 published window token reason=%s value=%s\n",
               reason ? reason : "unknown", pointer_text);
        fflush(stdout);
        return droidbridge_environ->droidbridgeWindow;
    }

    ANativeWindow* published = (ANativeWindow*) pointer_value;
    if (droidbridge_environ->droidbridgeWindow == published) return published;

    ANativeWindow_acquire(published);
    db_native_glfw_sdl3_precontext_window = published;
    db_native_glfw_sdl3_precontext_window_owned = 1;
    ANativeWindow* old = droidbridge_environ->droidbridgeWindow;
    droidbridge_environ->droidbridgeWindow = published;
    droidbridge_environ->savedWidth = ANativeWindow_getWidth(published);
    droidbridge_environ->savedHeight = ANativeWindow_getHeight(published);
    if (droidbridge_environ->savedWidth <= 0) droidbridge_environ->savedWidth = 1;
    if (droidbridge_environ->savedHeight <= 0) droidbridge_environ->savedHeight = 1;
    db_native_glfw_surface_attached = 0;

    if (old != NULL) ANativeWindow_release(old);

    printf("DroidBridgeNativeGLFW: adopted SDL3 published window reason=%s window=%p size=%dx%d\n",
           reason ? reason : "unknown",
           (void*) published,
           droidbridge_environ->savedWidth,
           droidbridge_environ->savedHeight);
    fflush(stdout);
    return published;
}


/*
 * Minecraft 26.3+ SDL3 creates the SDL_Window after the Android Surface has
 * already been published by sdl3_native_window_bridge.c.  The direct
 * NativeGLFW-owned GL route deliberately bypasses SDL_GL_CreateContext(), so
 * JREUtils.setupBridgeWindow() is never called and droidbridgeWindow may still
 * be NULL here even though DROIDBRIDGE_SDL3_ANATIVEWINDOW_PTR is valid.
 *
 * Adopt that published ANativeWindow as the *game* window before NativeGLFW
 * attaches/creates its EGL surface.  Unlike the preload helper above, this is
 * not marked as a temporary precontext owner; releaseBridgeWindow() remains the
 * normal owner cleanup path for droidbridge_environ->droidbridgeWindow.
 */
static ANativeWindow* db_native_glfw_adopt_sdl3_game_window(const char* reason) {
    if (droidbridge_environ == NULL) return NULL;
    if (droidbridge_environ->droidbridgeWindow != NULL) {
        return droidbridge_environ->droidbridgeWindow;
    }

    const char* pointer_text = getenv("DROIDBRIDGE_SDL3_ANATIVEWINDOW_PTR");
    if (pointer_text == NULL || pointer_text[0] == '\0') {
        printf("DroidBridgeNativeGLFW: no SDL3 published window token for game owner reason=%s\n",
               reason ? reason : "unknown");
        fflush(stdout);
        return NULL;
    }

    errno = 0;
    char* end = NULL;
    uintptr_t pointer_value = (uintptr_t) strtoull(pointer_text, &end, 16);
    if (errno != 0 || end == pointer_text || (end != NULL && *end != '\0') || pointer_value == 0) {
        printf("DroidBridgeNativeGLFW: invalid SDL3 game window token reason=%s value=%s\n",
               reason ? reason : "unknown", pointer_text);
        fflush(stdout);
        return NULL;
    }

    ANativeWindow* published = (ANativeWindow*) pointer_value;
    ANativeWindow_acquire(published);
    droidbridge_environ->droidbridgeWindow = published;
    droidbridge_environ->savedWidth = ANativeWindow_getWidth(published);
    droidbridge_environ->savedHeight = ANativeWindow_getHeight(published);
    if (droidbridge_environ->savedWidth <= 0) droidbridge_environ->savedWidth = 1;
    if (droidbridge_environ->savedHeight <= 0) droidbridge_environ->savedHeight = 1;
    db_native_glfw_surface_attached = 0;

    printf("DroidBridgeNativeGLFW: adopted SDL3 published ANativeWindow as game owner reason=%s window=%p size=%dx%d\n",
           reason ? reason : "unknown",
           (void*) published,
           droidbridge_environ->savedWidth,
           droidbridge_environ->savedHeight);
    fflush(stdout);
    return published;
}

static void db_native_glfw_destroy_sdl3_precontext_surface(void* handle, const char* reason) {
    if (!db_native_glfw_sdl3_precontext_window_owned ||
        db_native_glfw_sdl3_precontext_window == NULL) {
        return;
    }

    /* NativeGLFW owns the temporary EGLWindowSurface. Releasing only the
     * current context is insufficient: EGL permits one active window surface
     * per native window, so SDL3's later eglCreateWindowSurface would fail with
     * EGL_BAD_ALLOC until this surface is actually destroyed. */
    if (handle != NULL && db_native_glfw_surface_attached) {
        dlerror();
        db_native_glfw_void_fn surface_destroyed =
                (db_native_glfw_void_fn) dlsym(handle,
                        "droidbridge_native_glfw_surface_destroyed");
        if (surface_destroyed != NULL) {
            surface_destroyed();
            printf("DroidBridgeNativeGLFW: destroyed temporary SDL3 preload EGL window surface reason=%s\n",
                   reason ? reason : "unknown");
        } else {
            const char* error = dlerror();
            printf("DroidBridgeNativeGLFW: missing temporary surface teardown export reason=%s error=%s\n",
                   reason ? reason : "unknown", error ? error : "unknown");
        }
        fflush(stdout);
    }
    db_native_glfw_surface_attached = 0;

    /* Drop only the reference acquired by db_native_glfw_adopt_sdl3_published_window().
     * SDL3 keeps its own published-window reference and remains the sole owner
     * of the real game EGL surface/context. */
    if (droidbridge_environ != NULL &&
        droidbridge_environ->droidbridgeWindow == db_native_glfw_sdl3_precontext_window) {
        droidbridge_environ->droidbridgeWindow = NULL;
    }
    ANativeWindow_release(db_native_glfw_sdl3_precontext_window);
    printf("DroidBridgeNativeGLFW: released temporary SDL3 preload ANativeWindow reason=%s window=%p\n",
           reason ? reason : "unknown",
           (void*) db_native_glfw_sdl3_precontext_window);
    fflush(stdout);
    db_native_glfw_sdl3_precontext_window = NULL;
    db_native_glfw_sdl3_precontext_window_owned = 0;
}

static void db_native_glfw_attach_existing_window(const char* reason) {
    if (!db_native_glfw_enabled()) return;
    if (db_native_glfw_surface_attached) {
        printf("DroidBridgeNativeGLFW: surface already attached, skip reason=%s\n", reason ? reason : "unknown");
    }

    void* handle = db_native_glfw_open();
    db_native_glfw_configure_if_available(handle);
    if (handle == NULL) return;

    if (droidbridge_environ->droidbridgeWindow == NULL) {
        printf("DroidBridgeNativeGLFW: no ANativeWindow available for reason=%s\n", reason ? reason : "unknown");
        return;
    }

    if (!db_native_glfw_surface_attached) {
        int width = ANativeWindow_getWidth(droidbridge_environ->droidbridgeWindow);
        int height = ANativeWindow_getHeight(droidbridge_environ->droidbridgeWindow);
        if (width <= 0) width = droidbridge_environ->savedWidth > 0 ? droidbridge_environ->savedWidth : 1;
        if (height <= 0) height = droidbridge_environ->savedHeight > 0 ? droidbridge_environ->savedHeight : 1;

        db_native_glfw_surface_window_fn surface_window =
                (db_native_glfw_surface_window_fn) dlsym(handle, "droidbridge_native_glfw_surface_window");
        if (surface_window == NULL) {
            const char* error = dlerror();
            printf("DroidBridgeNativeGLFW: missing droidbridge_native_glfw_surface_window error=%s\n", error ? error : "unknown");
            return;
        }

        surface_window(droidbridge_environ->droidbridgeWindow, width, height);
        db_native_glfw_surface_attached = 1;
        printf("DroidBridgeNativeGLFW: %s handed Surface to nativeglfw size=%dx%d\n",
               reason ? reason : "unknown", width, height);
    }

    (void) db_native_glfw_make_current_checked(
            handle,
            (void*) droidbridge_environ->droidbridgeWindow,
            reason ? reason : "attach/makeCurrent"
    );
}


static int db_native_glfw_align_resize_dimension(int value) {
    const int alignment = 4;
    if (value <= 0) return 1;
    int aligned = (value / alignment) * alignment;
    if (aligned <= 0) aligned = value;
    return aligned > 0 ? aligned : 1;
}

static void db_native_glfw_resize_existing_window(int width, int height, const char* reason) {
    if (!db_native_glfw_enabled()) return;
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    int requested_width = width;
    int requested_height = height;
    width = db_native_glfw_align_resize_dimension(width);
    height = db_native_glfw_align_resize_dimension(height);
    if (width != requested_width || height != requested_height) {
        printf("DroidBridgeNativeGLFW: resizeBridgeWindow snapped unsafe size %dx%d -> %dx%d\n",
               requested_width, requested_height, width, height);
        fflush(stdout);
    }

    if (droidbridge_environ == NULL || droidbridge_environ->droidbridgeWindow == NULL) {
        printf("DroidBridgeNativeGLFW: resizeBridgeWindow skipped, no ANativeWindow reason=%s size=%dx%d\n",
               reason ? reason : "unknown", width, height);
        fflush(stdout);
        return;
    }

    ANativeWindow_setBuffersGeometry(
            droidbridge_environ->droidbridgeWindow,
            width,
            height,
            AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
    );
    droidbridge_environ->savedWidth = width;
    droidbridge_environ->savedHeight = height;

    void* handle = db_native_glfw_open();
    db_native_glfw_configure_if_available(handle);
    if (handle == NULL) return;

    db_native_glfw_resize_fn resize =
            (db_native_glfw_resize_fn) dlsym(handle, "droidbridge_native_glfw_resize");
    if (resize != NULL) {
        resize(width, height);
        __atomic_store_n(&db_native_glfw_swap_interval_dirty,
                         __atomic_load_n(&db_native_glfw_requested_swap_interval, __ATOMIC_RELAXED) >= 0 ? 1 : 0,
                         __ATOMIC_RELAXED);
        db_native_glfw_reapply_swap_interval_if_needed("resize");
        printf("DroidBridgeNativeGLFW: resizeBridgeWindow updated existing NativeGLFW surface reason=%s size=%dx%d\n",
               reason ? reason : "unknown", width, height);
        fflush(stdout);
        return;
    }

    const char* error = dlerror();
    printf("DroidBridgeNativeGLFW: missing droidbridge_native_glfw_resize reason=%s size=%dx%d error=%s\n",
           reason ? reason : "unknown", width, height, error ? error : "unknown");
    fflush(stdout);
}

__attribute__((visibility("default"), used)) void* droidbridge_runtime_native_glfw_acquire_opengl_handle(void) {
    if (!db_native_glfw_enabled()) return NULL;

    /* SDL3 snapshots no longer call setupBridgeWindow(). Recover the published
     * ANativeWindow before opening/resolving Mesa so a context exists while
     * LWJGL caches OpenGL function addresses. */
    (void) db_native_glfw_adopt_sdl3_published_window("linkerhook-acquire");

    void* handle = db_native_glfw_open();
    if (handle == NULL) return NULL;

    if (!db_native_glfw_surface_attached && droidbridge_environ != NULL && droidbridge_environ->droidbridgeWindow != NULL) {
        db_native_glfw_attach_existing_window("linkerhook-acquire");
    } else {
        db_native_glfw_configure_if_available(handle);
    }

    (void) db_native_glfw_make_current_checked(
            handle,
            droidbridge_environ != NULL ? (void*) droidbridge_environ->droidbridgeWindow : NULL,
            "linkerhook-acquire-before"
    );

    typedef void* (*db_native_glfw_acquire_opengl_handle_fn)(void);
    db_native_glfw_acquire_opengl_handle_fn acquire =
            (db_native_glfw_acquire_opengl_handle_fn) dlsym(handle, "droidbridge_native_glfw_acquire_opengl_handle");
    if (acquire == NULL) {
        const char* error = dlerror();
        printf("DroidBridgeNativeGLFW: droidbridge_runtime acquire missing native acquire symbol error=%s\n", error ? error : "unknown");
        return NULL;
    }

    void* egl_handle = acquire();
    printf("DroidBridgeNativeGLFW: droidbridge_runtime acquire_opengl_handle returned %p\n", egl_handle);

    /*
     * 26.x can hit this function in two different phases:
     *   1) an early preload phase before the game/render context exists, where
     *      the temporary context must still be handed off;
     *   2) the render-thread libGLDroidBridge.so resolve after
     *      droidbridgeCreateContext(), where LWJGL calls GL.createCapabilities()
     *      immediately after this function returns.
     *
     * Releasing in phase (2) is the crash seen on Freedreno: the log reports a
     * successful makeCurrent/acquire, then explicitly clears the context, and
     * GL.createCapabilities() fails with "There is no OpenGL context current".
     */
    if (egl_handle != NULL) {
        if (db_native_glfw_linkerhook_handoff_enabled()
                && !db_native_glfw_game_context_ready) {
            (void) db_native_glfw_release_current_context("linkerhook-acquire-after");
            db_native_glfw_destroy_sdl3_precontext_surface(
                    handle, "linkerhook-acquire-after");
            db_native_glfw_fully_terminate_precontext(
                    handle, "linkerhook-acquire-after");
        } else {
            printf("DroidBridgeNativeGLFW: keeping linkerhook EGL context current gameContextReady=%d handoffPolicy=%d\n",
                   db_native_glfw_game_context_ready,
                   db_native_glfw_linkerhook_handoff_enabled() ? 1 : 0);
            fflush(stdout);
        }
    } else if (db_native_glfw_linkerhook_handoff_enabled()
            && !db_native_glfw_game_context_ready) {
        /* Do not leak a temporary window surface when provider acquisition
         * fails and the linker hook falls back to another OpenGL route. */
        (void) db_native_glfw_release_current_context("linkerhook-acquire-failed");
        db_native_glfw_destroy_sdl3_precontext_surface(
                handle, "linkerhook-acquire-failed");
        db_native_glfw_fully_terminate_precontext(
                handle, "linkerhook-acquire-failed");
    }
    return egl_handle;
}

__attribute__((visibility("default"), used))
int droidbridge_runtime_native_glfw_release_current_context(void) {
    if (!db_native_glfw_linkerhook_handoff_enabled()) {
        printf("DroidBridgeNativeGLFW: external linkerhook context release skipped by compatibility policy\n");
        fflush(stdout);
        return 0;
    }
    if (db_native_glfw_game_context_ready) {
        printf("DroidBridgeNativeGLFW: external linkerhook context release skipped; game/render context is already current\n");
        fflush(stdout);
        return 0;
    }
    return db_native_glfw_release_current_context("external-linkerhook-release");
}


EGLConfig config;
struct PotatoBridge potatoBridge;

void* loadTurnipVulkan(void);
void calculateFPS(void);
static void droidbridgeFramePaceIfNeeded(const char* reason, bool vulkanFrame);
static int64_t droidbridgeMonotonicNs(void);
static void droidbridgeResetGlAdaptivePacing(void);
static void droidbridgeObserveGlSwap(
        int64_t presentEntryNs,
        int64_t swapStartNs,
        int64_t swapEndNs);
static bool env_enabled(const char* value);
static void droidbridgePerfRecordFrame(int64_t presentEntryNs, int64_t swapDurationNs);
void load_vulkan(void);

EXTERNAL_API void droidbridgeTerminate(void) {
    printf("EGLBridge: Terminating\n");
    fflush(stdout);
    db_arm_fast_exit_watchdog();

    if (db_cleanroom_owns_sdl3()) {
        /* Cleanroom owns the SDL window/context lifetime. Do not tear down the
         * legacy GLBridge EGL objects because this compatibility route never
         * creates them. */
        printf("DroidBridgeCleanroomSDL3: terminate leaves SDL-owned GL context to Cleanroom\n");
        fflush(stdout);
        return;
    }

    if (db_native_glfw_enabled()) {
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            db_native_glfw_void_fn terminate =
                    (db_native_glfw_void_fn) dlsym(handle, "droidbridge_native_glfw_terminate");
            if (terminate != NULL) terminate();
        }
        return;
    }

    switch (droidbridge_environ->config_renderer) {
        case RENDERER_GL4ES: {
            eglMakeCurrent_p(potatoBridge.eglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface_p(potatoBridge.eglDisplay, potatoBridge.eglSurface);
            eglDestroyContext_p(potatoBridge.eglDisplay, potatoBridge.eglContext);
            eglTerminate_p(potatoBridge.eglDisplay);
            eglReleaseThread_p();

            potatoBridge.eglContext = EGL_NO_CONTEXT;
            potatoBridge.eglDisplay = EGL_NO_DISPLAY;
            potatoBridge.eglSurface = EGL_NO_SURFACE;
        } break;

        case RENDERER_VK_ZINK: {
            /*
             * GLFW normally destroys the OSMesa bundle before terminate(), but
             * keep a final bridge-aware cleanup here for shutdown paths that skip
             * glfwDestroyWindow(). The callback clears mainWindowBundle, so this
             * is naturally a no-op after normal destruction.
             */
            if (droidbridge_environ->mainWindowBundle != NULL
                    && br_destroy_context != NULL) {
                printf("EGLBridge: final renderer bundle cleanup bundle=%p destroy=%p\n",
                       (void*) droidbridge_environ->mainWindowBundle,
                       (void*) br_destroy_context);
                fflush(stdout);
                br_destroy_context(droidbridge_environ->mainWindowBundle);
            }
        } break;
    }
}

JNIEXPORT void JNICALL Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_setupBridgeWindow(JNIEnv* env,
                                                                                 ABI_COMPAT jclass clazz,
                                                                                 jobject surface) {
    if (droidbridge_environ == NULL || surface == NULL) return;

    ANativeWindow* replacement = ANativeWindow_fromSurface(env, surface);
    if (replacement == NULL) {
        printf("DroidBridgeNativeGLFW: setupBridgeWindow received invalid Android Surface\n");
        fflush(stdout);
        return;
    }

    ANativeWindow* previous = droidbridge_environ->droidbridgeWindow;
    droidbridge_environ->droidbridgeWindow = replacement;
    droidbridge_environ->savedWidth = ANativeWindow_getWidth(replacement);
    droidbridge_environ->savedHeight = ANativeWindow_getHeight(replacement);
    if (droidbridge_environ->savedWidth <= 0) droidbridge_environ->savedWidth = 1;
    if (droidbridge_environ->savedHeight <= 0) droidbridge_environ->savedHeight = 1;
    if (previous != NULL) {
        ANativeWindow_release(previous);
    }

    if (db_native_glfw_enabled()) {
        db_native_glfw_surface_attached = 0;
        void* handle = db_native_glfw_open();
        db_native_glfw_configure_if_available(handle);

        if (handle != NULL && db_native_glfw_game_context_ready) {
            db_native_glfw_surface_window_fn publish =
                    (db_native_glfw_surface_window_fn) dlsym(
                            handle, "droidbridge_native_glfw_surface_window");
            if (publish != NULL) {
                publish(replacement,
                        droidbridge_environ->savedWidth,
                        droidbridge_environ->savedHeight);
                db_native_glfw_surface_attached = 1;
                if (__atomic_load_n(&db_native_glfw_requested_swap_interval, __ATOMIC_RELAXED) >= 0) {
                    __atomic_store_n(&db_native_glfw_swap_interval_dirty, 1, __ATOMIC_RELAXED);
                }
                printf("DroidBridgeNativeGLFW: queued replacement Android surface for render-thread adoption window=%p size=%dx%d\n",
                       (void*) replacement,
                       droidbridge_environ->savedWidth,
                       droidbridge_environ->savedHeight);
                fflush(stdout);
                return;
            }
        }

        db_native_glfw_attach_existing_window("setupBridgeWindow");

        /* Startup can run on Android's Surface callback thread before the game
         * render thread exists. Release only that thread's current EGL binding;
         * the context and surface stay alive for the render thread to claim. */
        (void) db_native_glfw_release_current_context(
                "setupBridgeWindow-after-attach");
        return;
    }

    if (br_setup_window) {
        br_setup_window();
    }
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_releaseBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                            ABI_COMPAT jclass clazz) {
    if (db_native_glfw_enabled()) {
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            db_native_glfw_void_fn surface_destroyed =
                    (db_native_glfw_void_fn) dlsym(handle, "droidbridge_native_glfw_surface_destroyed");
            if (surface_destroyed != NULL) surface_destroyed();
        }
        db_native_glfw_surface_attached = 0;
        if (__atomic_load_n(&db_native_glfw_requested_swap_interval, __ATOMIC_RELAXED) >= 0) {
            __atomic_store_n(&db_native_glfw_swap_interval_dirty, 1, __ATOMIC_RELAXED);
        }
    }

    if (droidbridge_environ->droidbridgeWindow != NULL) {
        ANativeWindow_release(droidbridge_environ->droidbridgeWindow);
        droidbridge_environ->droidbridgeWindow = NULL;
    }
    // The UI thread never destroys Mesa EGL objects. Notify the GL bridge so
    // its render thread can unbind the window surface and move to a pbuffer.
    const char* mesa_mode = getenv("DROIDBRIDGE_MESA_MODE");
    if (mesa_mode != NULL && strcmp(mesa_mode, "freedreno_kgsl") == 0
            && br_setup_window != NULL) {
        br_setup_window();
    }
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_resizeBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                           ABI_COMPAT jclass clazz,
                                                           jint width,
                                                           jint height) {
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    width = db_native_glfw_align_resize_dimension(width);
    height = db_native_glfw_align_resize_dimension(height);

    if (droidbridge_environ != NULL && droidbridge_environ->droidbridgeWindow != NULL) {
        const char* mesa_mode = getenv("DROIDBRIDGE_MESA_MODE");
        const bool direct_kgsl = mesa_mode != NULL
                && strcmp(mesa_mode, "freedreno_kgsl") == 0;
        if (!direct_kgsl) {
            ANativeWindow_setBuffersGeometry(
                    droidbridge_environ->droidbridgeWindow,
                    width,
                    height,
                    AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
            );
        }
        // For direct KGSL the Java SurfaceHolder owns physical buffer geometry.
        // Do not mutate it from this JNI callback while Mesa has a live EGLSurface.
        droidbridge_environ->savedWidth = width;
        droidbridge_environ->savedHeight = height;
    }

    if (db_native_glfw_enabled()) {
        db_native_glfw_resize_existing_window(width, height, "JREUtils.resizeBridgeWindow");

        /* resize() binds the EGL context on the Android callback thread too. */
        (void) db_native_glfw_release_current_context(
                "JREUtils.resizeBridgeWindow-after-resize");
    }
}

// Package-compatibility aliases: the same native library is used by both
// ca.dnamobile.dbridgelauncher (Re-Write) and ca.dnamobile.javalauncher (Original).
// Keep both JNI exports so either package can attach the Android surface.
JNIEXPORT void JNICALL Java_ca_dnamobile_javalauncher_runtime_utils_JREUtils_setupBridgeWindow(JNIEnv* env,
                                                                                 ABI_COMPAT jclass clazz,
                                                                                 jobject surface) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_setupBridgeWindow(env, clazz, surface);
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_runtime_utils_JREUtils_releaseBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                            ABI_COMPAT jclass clazz) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_releaseBridgeWindow(env, clazz);
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_runtime_utils_JREUtils_resizeBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                           ABI_COMPAT jclass clazz,
                                                           jint width,
                                                           jint height) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_resizeBridgeWindow(env, clazz, width, height);
}

/* Final Google Play package aliases. The implementation stays shared with the
 * rewrite/original entry points so every package resolves the same JNI bridge. */
JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_runtime_utils_JREUtils_setupBridgeWindow(JNIEnv* env,
                                                                              ABI_COMPAT jclass clazz,
                                                                              jobject surface) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_setupBridgeWindow(env, clazz, surface);
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_runtime_utils_JREUtils_releaseBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                                                ABI_COMPAT jclass clazz) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_releaseBridgeWindow(env, clazz);
}

JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_runtime_utils_JREUtils_resizeBridgeWindow(ABI_COMPAT JNIEnv* env,
                                                                               ABI_COMPAT jclass clazz,
                                                                               jint width,
                                                                               jint height) {
    Java_ca_dnamobile_dbridgelauncher_runtime_utils_JREUtils_resizeBridgeWindow(env, clazz, width, height);
}

EXTERNAL_API void* droidbridgeGetCurrentContext(void) {
    /*
     * SDL3/Vulkan Minecraft 26.3 does not create an OpenGL context. Some mods
     * still probe GLFW's current-context entry point during renderer/resource
     * initialization. GLFW semantics for a GLFW_NO_API/Vulkan window are to
     * report no current OpenGL context, not to manufacture one.
     *
     * On the SDL3-only Vulkan route droidbridgeInitOpenGL() may never install a
     * legacy bridge table, leaving br_get_current == NULL. Calling it here used
     * to jump to address 0x0 (seen as droidbridgeGetCurrentContext+0xb0 in the
     * JVM native crash log). Keep this query side-effect free and null-safe.
     */
    if (droidbridge_environ == NULL) {
        return NULL;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VULKAN) {
        return NULL;
    }

    if (db_cleanroom_owns_sdl3()) {
        return droidbridge_sdl3_get_current_gl_context();
    }

    if (db_native_glfw_enabled()) {
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            db_native_glfw_create_context_fn create_context =
                    (db_native_glfw_create_context_fn) dlsym(handle, "droidbridge_native_glfw_create_context");
            if (create_context != NULL) return create_context(NULL);
        }
        return droidbridge_environ->droidbridgeWindow;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VIRGL) {
        return virglGetCurrentContext();
    }

    if (br_get_current != NULL) {
        return br_get_current();
    }

    /* No legacy GL bridge exists (normal for SDL3/Vulkan). */
    return NULL;
}

extern void* droidbridge_vulkan_compat_select_loader(void* realLoaderHandle);

static void set_vulkan_ptr(void* ptr) {
    if (ptr == NULL) {
        unsetenv("VULKAN_PTR");
        return;
    }

    char envval[64];
    sprintf(envval, "%" PRIxPTR, (uintptr_t) ptr);
    setenv("VULKAN_PTR", envval, 1);
}

static void* try_open_vulkan_loader(void) {
    dlerror();
    void* vulkanPtr = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (vulkanPtr != NULL) {
        printf("OSMDroid: Loaded Vulkan via libvulkan.so.1, ptr=%p\n", vulkanPtr);
        return vulkanPtr;
    }

    const char* firstError = dlerror();
    printf("OSMDroid: libvulkan.so.1 failed: %s\n", firstError != NULL ? firstError : "unknown error");

    dlerror();
    vulkanPtr = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (vulkanPtr != NULL) {
        printf("OSMDroid: Loaded Vulkan via libvulkan.so, ptr=%p\n", vulkanPtr);
        return vulkanPtr;
    }

    const char* secondError = dlerror();
    printf("OSMDroid: libvulkan.so failed: %s\n", secondError != NULL ? secondError : "unknown error");
    return NULL;
}

void load_vulkan(void) {
    const char* zinkPreferSystemDriver = getenv("DROIDBRIDGE_ZINK_PREFER_SYSTEM_DRIVER");
    const bool explicitSystemVulkan = env_enabled(getenv("DROIDBRIDGE_USE_SYSTEM_VULKAN"));
    const bool preferSystemVulkan = explicitSystemVulkan
            || (zinkPreferSystemDriver != NULL && zinkPreferSystemDriver[0] != '\0'
                && strcmp(zinkPreferSystemDriver, "0") != 0);
    const bool customVulkanRequested = env_enabled(getenv("DROIDBRIDGE_LOAD_CUSTOM_VULKAN"))
            && !preferSystemVulkan;
    const bool kopperRequireCustom = env_enabled(getenv("DROIDBRIDGE_KOPPER_FORCE_NAMESPACE_VULKAN"))
            && !preferSystemVulkan;
    int deviceApiLevel = android_get_device_api_level();

    if (!preferSystemVulkan && deviceApiLevel >= 28) {
#ifdef ADRENO_POSSIBLE
        /*
         * v9: Do not introduce a new DT_NEEDED ABI from libdroidbridge_runtime
         * to driver_helper just for Kopper. The v8 direct reference to
         * loadTurnipVulkanKopper() made the entire runtime fail dlopen when an
         * incrementally packaged driver_helper did not yet export that symbol.
         *
         * DROIDBRIDGE_KOPPER_FORCE_NAMESPACE_VULKAN is already set before this
         * call, so the long-standing loadTurnipVulkan() ABI selects the Kopper
         * original-SONAME namespace path in the updated helper. Successful
         * helper setup publishes DROIDBRIDGE_KOPPER_TURNIP_READY=1.
         */
        void* result = loadTurnipVulkan();
        if (result != NULL) {
            const bool kopperReady = env_enabled(getenv("DROIDBRIDGE_KOPPER_TURNIP_READY"));
            const char* selectedIcd = getenv("DROIDBRIDGE_CUSTOM_VULKAN_DRIVER_NAME");
            printf("AdrenoSupp-v80: Loaded Turnip, loader address: %p kopper=%d ready=%d\n",
                   result,
                   kopperRequireCustom ? 1 : 0,
                   kopperReady ? 1 : 0);
            printf("DroidBridgeVulkanDriver: selected Vulkan loader ready handle=%p ICD=%s report=%s\n",
                   result,
                   selectedIcd != NULL && selectedIcd[0] != '\0' ? selectedIcd : "system/default",
                   getenv("DROIDBRIDGE_VULKAN_DRIVER_REPORT") != NULL
                           ? getenv("DROIDBRIDGE_VULKAN_DRIVER_REPORT") : "<unset>");
            fflush(stdout);
            if (kopperRequireCustom && !kopperReady) {
                printf("AdrenoSupp-v80: Kopper Turnip handle exists but namespace readiness was not published; refusing ambiguous/system Vulkan path.\n");
                fflush(stdout);
                set_vulkan_ptr(NULL);
                return;
            }
            void* selected = droidbridge_vulkan_compat_select_loader(result);
            set_vulkan_ptr(selected);
            if (kopperRequireCustom) {
                printf("AdrenoSupp-v84: Kopper VULKAN_PTR handoff=%s loader=%p strategy=alias-visible-private-loader\n",
                       getenv("VULKAN_PTR") != NULL ? getenv("VULKAN_PTR") : "<unset>",
                       selected);
                fflush(stdout);
            }
            return;
        }
        if (kopperRequireCustom || customVulkanRequested) {
            printf("DroidBridgeVulkanDriver: selected custom Vulkan ICD failed to load; refusing silent system-driver fallback.\n");
            set_vulkan_ptr(NULL);
            return;
        }
#endif
    }

    printf("OSMDroid: Loading Vulkan regularly...\n");
    void* vulkanPtr = try_open_vulkan_loader();
    void* selected = droidbridge_vulkan_compat_select_loader(vulkanPtr);
    set_vulkan_ptr(selected);
}

static bool env_is(const char* value, const char* expected) {
    return value != NULL && expected != NULL && strcmp(value, expected) == 0;
}

static bool env_enabled(const char* value) {
    return value != NULL
            && value[0] != '\0'
            && strcmp(value, "0") != 0
            && strcmp(value, "false") != 0
            && strcmp(value, "FALSE") != 0;
}


static bool is_droidbridge_mesa_zink_turnip(const char* renderer,
                                            const char* mesa_mode,
                                            const char* mesa_driver,
                                            const char* renderer_mesa_mode,
                                            const char* droidbridge_mesa) {
    if (!env_enabled(droidbridge_mesa)) {
        return false;
    }

    return env_is(mesa_mode, "zink_turnip")
            || env_is(renderer_mesa_mode, "zink_turnip")
            || (env_is(renderer, "vulkan_zink") && env_is(mesa_driver, "zink"));
}

static void configure_droidbridge_mesa_zink_turnip_desktop_gl(void) {
    printf("EGLBridge: Using DroidBridge Mesa zink_turnip desktop GL bridge\n");

    setenv("DROIDBRIDGE_MESA", "1", 1);
    setenv("DROIDBRIDGE_MESA_MODE", "zink_turnip", 1);
    setenv("DROIDBRIDGE_MESA_DRIVER", "zink", 1);
    setenv("DROIDBRIDGE_RENDERER_MESA_MODE", "zink_turnip", 1);

    setenv("GALLIUM_DRIVER", "zink", 1);
    setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
    setenv("MESA_GL_VERSION_OVERRIDE", "4.6COMPAT", 1);
    setenv("MESA_GLSL_VERSION_OVERRIDE", "460", 1);

    /*
     * Critical: Minecraft 26.x compiles desktop GLSL 330+ shaders.
     * A GLES 3.x context reports only GLSL ES versions and then crashes in Mesa.
     * These flags are consumed by DroidBridge's EGL/GL bridge implementation.
     */
    setenv("DROIDBRIDGE_MESA_DESKTOP_GL", "1", 1);
    setenv("DROIDBRIDGE_EGL_FORCE_DESKTOP_GL", "1", 1);
    setenv("DROIDBRIDGE_EGL_NO_SYSTEM_FALLBACK", "1", 1);
    unsetenv("LIBGL_ES");
}

static int droidbridgeRefreshForceVsyncFromEnvironment(const char* reason) {
    const char* forceVsync = getenv("FORCE_VSYNC");
    const char* mobileGluesForceVsync = getenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC");
    const int enabled = env_enabled(forceVsync) || env_enabled(mobileGluesForceVsync);

    if (droidbridge_environ == NULL) {
        printf("EGLBridge: VSync clamp refresh skipped; environment is unavailable reason=%s\n",
               reason != NULL ? reason : "unknown");
        fflush(stdout);
        return enabled;
    }

    const int previous = droidbridge_environ->force_vsync ? 1 : 0;
    droidbridge_environ->force_vsync = enabled != 0;

    if (previous != enabled || reason == NULL || strcmp(reason, "glfwSwapInterval") != 0) {
        printf("EGLBridge: VSync clamp refresh reason=%s enabled=%d previous=%d FORCE_VSYNC=%s DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC=%s\n",
               reason != NULL ? reason : "unknown",
               enabled,
               previous,
               forceVsync != NULL ? forceVsync : "<null>",
               mobileGluesForceVsync != NULL ? mobileGluesForceVsync : "<null>");
        fflush(stdout);
    }
    return enabled;
}

int droidbridgeInitOpenGL(void) {
    droidbridgeRefreshForceVsyncFromEnvironment("droidbridgeInitOpenGL");

    const char* renderer = getenv("DROIDBRIDGE_RENDERER");
    if (renderer == NULL) {
        printf("EGLBridge: DROIDBRIDGE_RENDERER is not set\n");
        return 0;
    }

    /*
     * Some launcher-side rollback paths accidentally pass the numeric renderer
     * sentinel "-1" while the selected instance still needs an OpenGL backend.
     * Letting that path continue can load Turnip but never install an OSMesa/GL
     * bridge table, which later crashes Minecraft with "There is no OpenGL
     * context current in the current thread". Treat -1 as Vulkan Zink when an
     * OSMesa payload is present.
     */
    if (strcmp(renderer, "-1") == 0) {
        printf("EGLBridge-v52: DROIDBRIDGE_RENDERER=-1 fallback -> vulkan_zink/libOSMesa_8.so\n");
        setenv("DROIDBRIDGE_RENDERER", "vulkan_zink", 1);
        if (getenv("LIB_MESA_NAME") == NULL || getenv("LIB_MESA_NAME")[0] == '\0') {
            setenv("LIB_MESA_NAME", "libOSMesa_8.so", 1);
        }
        renderer = getenv("DROIDBRIDGE_RENDERER");
    }

    /*
     * v57 hard guard: the Java-side legacy Freedreno alias can still be followed
     * by older launch code that copies the selected renderer library into
     * DROIDBRIDGE_EGL. The latest failed log showed exactly this mismatch:
     *   DROIDBRIDGE_RENDERER=vulkan_zink
     *   DROIDBRIDGE_EGL=libEGL_mesa.so
     *   LIB_MESA_NAME=libOSMesa_8.so
     * That route creates an OSMesa context but LWJGL later reports no current
     * OpenGL context. If the renderer is Vulkan Zink and libOSMesa_8 is the Mesa
     * frontend, force every bridge-library variable back to libOSMesa_8.so before
     * any bridge table is selected.
     */
    const char* lib_mesa_name_v57 = getenv("LIB_MESA_NAME");
    const char* droidbridge_runtime_egl_v57 = getenv("DROIDBRIDGE_EGL");
    if (renderer != NULL && strcmp(renderer, "vulkan_zink") == 0
            && lib_mesa_name_v57 != NULL
            && strstr(lib_mesa_name_v57, "libOSMesa_8.so") != NULL
            && (droidbridge_runtime_egl_v57 == NULL || strcmp(droidbridge_runtime_egl_v57, "libOSMesa_8.so") != 0)) {
        printf("EGLBridge-v61: forcing Vulkan Zink DROIDBRIDGE_EGL from %s to libOSMesa_8.so\n",
               droidbridge_runtime_egl_v57 != NULL ? droidbridge_runtime_egl_v57 : "<null>");
        setenv("DROIDBRIDGE_EGL", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_EGL_LIBRARY", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_EGL_LIBRARY", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_RENDERER_LIBRARY", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_RENDERER_LIBRARY", "libOSMesa_8.so", 1);
        setenv("OSMESA_LIB", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_OSMESA_LIBRARY", "libOSMesa_8.so", 1);
        setenv("OSMESA_LIBRARY", "libOSMesa_8.so", 1);
        setenv("LIBGL_OSMESA", "libOSMesa_8.so", 1);
        unsetenv("DROIDBRIDGE_MESA");
        unsetenv("DROIDBRIDGE_MESA_MODE");
        unsetenv("DROIDBRIDGE_MESA_DRIVER");
        unsetenv("DROIDBRIDGE_MESA_EGL");
        unsetenv("DROIDBRIDGE_MESA_GL");
        unsetenv("DROIDBRIDGE_EGL_FORCE_DESKTOP_GL");
        unsetenv("DROIDBRIDGE_EGL_NO_SYSTEM_FALLBACK");
    }

    const char* mesa_mode = getenv("DROIDBRIDGE_MESA_MODE");
    const char* mesa_driver = getenv("DROIDBRIDGE_MESA_DRIVER");
    const char* renderer_mesa_mode = getenv("DROIDBRIDGE_RENDERER_MESA_MODE");
    const char* droidbridge_mesa = getenv("DROIDBRIDGE_MESA");

    printf("EGLBridge-v71: env DROIDBRIDGE_RENDERER=%s DROIDBRIDGE_MESA_MODE=%s DROIDBRIDGE_MESA_DRIVER=%s DROIDBRIDGE_RENDERER_MESA_MODE=%s DROIDBRIDGE_MESA=%s DROIDBRIDGE_EGL=%s LIB_MESA_NAME=%s\n",
           renderer != NULL ? renderer : "<null>",
           mesa_mode != NULL ? mesa_mode : "<null>",
           mesa_driver != NULL ? mesa_driver : "<null>",
           renderer_mesa_mode != NULL ? renderer_mesa_mode : "<null>",
           droidbridge_mesa != NULL ? droidbridge_mesa : "<null>",
           getenv("DROIDBRIDGE_EGL") != NULL ? getenv("DROIDBRIDGE_EGL") : "<null>",
           getenv("LIB_MESA_NAME") != NULL ? getenv("LIB_MESA_NAME") : "<null>");

    bool mesa_zink_turnip = is_droidbridge_mesa_zink_turnip(
            renderer,
            mesa_mode,
            mesa_driver,
            renderer_mesa_mode,
            droidbridge_mesa
    );

    /*
     * Direct KGSL must be selected by DROIDBRIDGE_RENDERER itself.
     * Do NOT infer it from stale Mesa env variables. The previous v42/v43 test did
     * exactly that and broke Vulkan Zink by forcing Freedreno while
     * DROIDBRIDGE_RENDERER was still vulkan_zink.
     */
    bool direct_mesa_kgsl = (renderer != NULL && strcmp(renderer, "freedreno_kgsl") == 0);

    if (direct_mesa_kgsl) {
        /* v69: match the known working Adreno 740 path. The working log uses
         * MESA_LOADER_DRIVER_OVERRIDE=kgsl and does not force Turnip/Zink for
         * the freedreno_kgsl renderer.  The v65-v68 Zink/Turnip path boots but
         * keeps the same sky/cloud artifacts on 8 Gen 2 and can black-screen on
         * 8 Gen 3.
         */
        printf("EGLBridge-v71: direct Freedreno direct KGSL selected; using libEGL_mesa.so with MESA_LOADER_DRIVER_OVERRIDE=kgsl (no Turnip/Zink).\n");
        set_vulkan_ptr(NULL);
        setenv("DROIDBRIDGE_MESA", "1", 1);
        setenv("DROIDBRIDGE_MESA_MODE", "freedreno_kgsl", 1);
        setenv("DROIDBRIDGE_MESA_DRIVER", "kgsl", 1);
        setenv("DROIDBRIDGE_RENDERER_MESA_MODE", "freedreno_kgsl", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "kgsl", 1);
        unsetenv("GALLIUM_DRIVER");
        setenv("DROIDBRIDGE_EGL", "libEGL_mesa.so", 1);
        setenv("LIB_MESA_NAME", "libEGL_mesa.so", 1);
        setenv("DROIDBRIDGE_MESA_EGL_PLATFORM_DISPLAY", "1", 1);
        setenv("DROIDBRIDGE_MESA_DESKTOP_GL", "1", 1);
        setenv("DROIDBRIDGE_EGL_FORCE_DESKTOP_GL", "1", 1);
        setenv("DROIDBRIDGE_EGL_NO_SYSTEM_FALLBACK", "1", 1);
        setenv("LIBGL_ES", "2", 1);
        setenv("LIBGL_MIPMAP", "3", 1);
        setenv("LIBGL_NOINTOVLHACK", "1", 1);
        setenv("LIBGL_NORMALIZE", "1", 1);
        setenv("LIBGL_NOERROR", "1", 1);
        setenv("EGL_PLATFORM", "android", 1);
        setenv("allow_higher_compat_version", "true", 1);
        /*
         * Snapshot 5 compiles thousands of GLSL 1.40 pipelines. Mesa's
         * force_glsl_extensions_warn option turns the harmless core UBO usage
         * into a high-severity KHR_debug message for every shader, producing
         * several megabytes of synchronous log traffic and visible stalls.
         * Keep the compatibility allowances but disable only that forced warning
         * mode for the corrected SDL3 persistent-buffer route.
         */
        if (env_enabled(getenv("DROIDBRIDGE_SDL3_QUIET_GLSL_WARNINGS"))) {
            setenv("force_glsl_extensions_warn", "false", 1);
        } else {
            setenv("force_glsl_extensions_warn", "true", 1);
        }
        setenv("allow_glsl_extension_directive_midshader", "true", 1);
        unsetenv("DROIDBRIDGE_DIRECT_FREEDRENO_LOAD_TURNIP");
        unsetenv("DROIDBRIDGE_DIRECT_FREEDRENO_TURNIP_ZINK_V68");
        unsetenv("DROIDBRIDGE_LOAD_TURNIP");
        unsetenv("DROIDBRIDGE_LOAD_TURNIP");
        unsetenv("DROIDBRIDGE_USE_CUSTOM_TURNIP");
        unsetenv("DROIDBRIDGE_EGL_FORCE_RGBX8888");
        unsetenv("DROIDBRIDGE_DIRECT_FREEDRENO_OPAQUE_RGBX8888");
        unsetenv("MESA_EXTENSION_OVERRIDE");
        unsetenv("DROIDBRIDGE_MESA_SAFE_SWAPS");
        setenv("DROIDBRIDGE_DIRECT_FREEDRENO_NATIVE_SURFACE_V69", "1", 1);
    } else {
        load_vulkan();
    }

    if (renderer != NULL && strcmp(renderer, "opengles3_desktopgl_zink_kopper") == 0) {
        /*
         * Kopper Zink mirrors the current FCL/Zalith route: stay on the normal
         * GL bridge, but make Mesa choose Zink and disable KMS swrast fallback.
         * Vulkan has already been selected/loaded by the block above so this
         * preserves DroidBridge's System Vulkan / Turnip driver selection.
         */
        printf("EGLBridge: Using DroidBridge Kopper Zink desktop GL route\n");
        setenv("GALLIUM_DRIVER", "zink", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
        setenv("MESA_ANDROID_NO_KMS_SWRAST", "1", 1);
        setenv("MESA_NO_ERROR", "0", 1);
        setenv("LIBGL_NOERROR", "0", 1);
        /*
         * JavaRuntimeBootstrap installs a stricter BTA 8+ Kopper profile after
         * the renderer defaults are built. Do not overwrite it here during
         * native EGL bootstrap: doing so silently changed BTA back to lazy
         * descriptors + compact/noreorder even though the launch log reported
         * sync/flushsync/noreorder/nobgc. That leaves Gallium worker work in
         * flight while BTA performs its startup fullscreen/renderer transition
         * and can crash libgallium_dri.so with an invalid queued object.
         *
         * Keep the normal fast Kopper defaults for every other game.
         */
        if (env_enabled(getenv("DROIDBRIDGE_KOPPER_BTA_STABILITY"))) {
            setenv("ZINK_DESCRIPTORS", "auto", 1);
            setenv("ZINK_DEBUG", "sync,flushsync,noreorder,nobgc", 1);
            setenv("mesa_glthread", "false", 1);
            printf("EGLBridge: BTA 8+ Kopper stability profile preserved descriptors=auto debug=sync,flushsync,noreorder,nobgc glthread=off\n");
        } else {
            setenv("ZINK_DESCRIPTORS", "lazy", 1);
            setenv("ZINK_DEBUG", "compact,noreorder", 1);
            setenv("mesa_glthread", "false", 1);
        }
        setenv("DROIDBRIDGE_EGL_FORCE_DESKTOP_GL", "1", 1);
        setenv("DROIDBRIDGE_MESA_DESKTOP_GL", "1", 1);
        printf("EGLBridge: Kopper Vulkan selection system=%s custom=%s driver=%s driverPath=%s namespace=%s\n",
               getenv("DROIDBRIDGE_USE_SYSTEM_VULKAN") != NULL ? getenv("DROIDBRIDGE_USE_SYSTEM_VULKAN") : "<null>",
               getenv("DROIDBRIDGE_USE_CUSTOM_TURNIP") != NULL ? getenv("DROIDBRIDGE_USE_CUSTOM_TURNIP") : "<null>",
               getenv("DROIDBRIDGE_CUSTOM_VULKAN_DRIVER") != NULL ? getenv("DROIDBRIDGE_CUSTOM_VULKAN_DRIVER") : "<null>",
               getenv("DRIVER_PATH") != NULL ? getenv("DRIVER_PATH") : "<null>",
               getenv("DROIDBRIDGE_MESA_NAMESPACE_PATH") != NULL ? getenv("DROIDBRIDGE_MESA_NAMESPACE_PATH") : "<null>");
    }

    if (mesa_zink_turnip) {
        /*
         * DroidBridge intentionally keeps DROIDBRIDGE_RENDERER=opengles3 for this path
         * so libdroidbridge_runtime does not enter the legacy OSMesa vulkan_zink renderer.
         * However, the normal opengles branch creates a GLES context, which cannot
         * run Minecraft 26.x desktop GLSL shaders. Treat zink_turnip as a Mesa
         * desktop-GL bridge here before the generic opengles path can claim it.
         */
        configure_droidbridge_mesa_zink_turnip_desktop_gl();
        droidbridge_environ->config_renderer = RENDERER_GL4ES;
        set_gl_bridge_tbl();
    } else if (strncmp("opengles", renderer, 8) == 0) {
        droidbridge_environ->config_renderer = RENDERER_GL4ES;
        set_gl_bridge_tbl();
    }

    if (strcmp(renderer, "freedreno_kgsl") == 0) {
        printf("EGLBridge-v71: Using DroidBridge Mesa freedreno_kgsl GL bridge backend=kgsl/freedreno\n");
        setenv("DROIDBRIDGE_MESA", "1", 1);
        setenv("DROIDBRIDGE_RENDERER_MESA_MODE", "freedreno_kgsl", 1);
        setenv("DROIDBRIDGE_MESA_DRIVER", "kgsl", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "kgsl", 1);
        unsetenv("GALLIUM_DRIVER");
        setenv("LIBGL_ES", "2", 1);
        setenv("DROIDBRIDGE_MESA_DESKTOP_GL", "1", 1);
        droidbridge_environ->config_renderer = RENDERER_GL4ES;
        set_gl_bridge_tbl();
    }

    if (strcmp(renderer, "custom_gallium") == 0) {
        droidbridge_environ->config_renderer = RENDERER_VK_ZINK;
        set_osm_bridge_tbl();
    }

    if (strcmp(renderer, "vulkan_zink") == 0 && !mesa_zink_turnip) {
        printf("EGLBridge: Using DroidBridge/Mesa Zink Vulkan bridge\n");
        setenv("DROIDBRIDGE_EGL", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_EGL_LIBRARY", "libOSMesa_8.so", 1);
        setenv("DROIDBRIDGE_EGL_LIBRARY", "libOSMesa_8.so", 1);
        setenv("LIB_MESA_NAME", "libOSMesa_8.so", 1);
        droidbridge_environ->config_renderer = RENDERER_VK_ZINK;
        load_vulkan();
        setenv("GALLIUM_DRIVER", "zink", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "zink", 1);
        setenv("DROIDBRIDGE_RENDERER_MESA_MODE", "zink_turnip", 1);
        set_osm_bridge_tbl();
    }

    if (strcmp(renderer, "gallium_freedreno") == 0) {
        droidbridge_environ->config_renderer = RENDERER_VK_ZINK;
        setenv("MESA_LOADER_DRIVER_OVERRIDE", "kgsl", 1);
        setenv("GALLIUM_DRIVER", "freedreno", 1);
        set_osm_bridge_tbl();
    }

    if (strcmp(renderer, "gallium_panfrost") == 0) {
        droidbridge_environ->config_renderer = RENDERER_VK_ZINK;
        setenv("GALLIUM_DRIVER", "panfrost", 1);
        setenv("MESA_DISK_CACHE_SINGLE_FILE", "1", 1);
        set_osm_bridge_tbl();
    }

    if (strcmp(renderer, "gallium_virgl") == 0) {
        droidbridge_environ->config_renderer = RENDERER_VIRGL;
        setenv("GALLIUM_DRIVER", "virpipe", 1);
        setenv("OSMESA_NO_FLUSH_FRONTBUFFER", "1", false);
        setenv("MESA_GL_VERSION_OVERRIDE", "4.3", 1);
        setenv("MESA_GLSL_VERSION_OVERRIDE", "430", 1);

        const char* noFlushFrontbuffer = getenv("OSMESA_NO_FLUSH_FRONTBUFFER");
        if (noFlushFrontbuffer != NULL && strcmp(noFlushFrontbuffer, "1") == 0) {
            printf("VirGL: OSMesa buffer flush is DISABLED!\n");
        }

        loadSymbolsVirGL();
        virglInit();
        return 0;
    }

    if (br_init()) {
        br_setup_window();
    }

    return 0;
}

EXTERNAL_API int droidbridgeInit(void) {
    /*
     * NativeGLFW returns before droidbridgeInitOpenGL(), so initialize the
     * launcher/Minecraft VSync clamp here for every renderer route.
     */
    droidbridgeRefreshForceVsyncFromEnvironment("droidbridgeInit");

    /*
     * Cleanroom 0.7+ / lwjgly has already created and made current its SDL3
     * OpenGL context before the legacy LWJGL2 facade reaches droidbridgeInit().
     * That SDL context is created through DroidBridge's selected wrapped EGL/GL
     * provider (MobileGlues, etc.), so re-running the legacy GLBridge startup
     * here is both unnecessary and unsafe: it calls eglInitialize() again and
     * changes the Android window buffer geometry underneath SDL's live EGL
     * surface. Some wrapped providers keep thread/context state across that
     * initialization boundary; reinitializing them can leave the raw EGL handle
     * valid while their internal GL state is no longer coherent.
     *
     * Adopt the already-live SDL context instead. Do not acquire/reformat the
     * ANativeWindow and do not initialize a second EGL/GL bridge. All lifecycle
     * calls below (create/make-current/swap/destroy) already have Cleanroom-only
     * branches that reuse the SDL-owned context/window. If no SDL context is
     * current for any reason, preserve the established fallback path unchanged.
     */
    if (db_cleanroom_owns_sdl3()) {
        void *sdl_context = droidbridge_sdl3_get_current_gl_context();
        if (sdl_context != NULL) {
            if (droidbridge_environ != NULL
                    && droidbridge_environ->droidbridgeWindow != NULL) {
                droidbridge_environ->savedWidth = ANativeWindow_getWidth(
                        droidbridge_environ->droidbridgeWindow);
                droidbridge_environ->savedHeight = ANativeWindow_getHeight(
                        droidbridge_environ->droidbridgeWindow);
                /* Preserve the same renderer classification the existing
                 * opengles branch would choose, but do not overwrite other
                 * Cleanroom renderer modes. */
                const char *cleanroom_renderer = getenv("DROIDBRIDGE_RENDERER");
                if (cleanroom_renderer != NULL
                        && strncmp("opengles", cleanroom_renderer, 8) == 0) {
                    droidbridge_environ->config_renderer = RENDERER_GL4ES;
                }
            }
            printf("DroidBridgeCleanroomSDL3: adopted live SDL GL context=%p; skipping legacy GLBridge EGL reinitialization and window reformat\n",
                   sdl_context);
            fflush(stdout);
            return 1;
        }
        printf("DroidBridgeCleanroomSDL3: no live SDL GL context at droidbridgeInit; preserving legacy GLBridge fallback\n");
        fflush(stdout);
    }

    if (db_native_glfw_enabled()) {
        printf("DroidBridgeNativeGLFW: droidbridgeInit using NativeGLFW instead of GLBridge\n");
        if (droidbridge_environ->droidbridgeWindow != NULL) {
            ANativeWindow_acquire(droidbridge_environ->droidbridgeWindow);
            droidbridge_environ->savedWidth = ANativeWindow_getWidth(droidbridge_environ->droidbridgeWindow);
            droidbridge_environ->savedHeight = ANativeWindow_getHeight(droidbridge_environ->droidbridgeWindow);
            ANativeWindow_setBuffersGeometry(
                    droidbridge_environ->droidbridgeWindow,
                    droidbridge_environ->savedWidth,
                    droidbridge_environ->savedHeight,
                    AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
            );
            db_native_glfw_attach_existing_window("droidbridgeInit");
        } else {
            printf("DroidBridgeNativeGLFW: droidbridgeInit had no ANativeWindow yet\n");
        }
        return 1;
    }

    ANativeWindow_acquire(droidbridge_environ->droidbridgeWindow);
    droidbridge_environ->savedWidth = ANativeWindow_getWidth(droidbridge_environ->droidbridgeWindow);
    droidbridge_environ->savedHeight = ANativeWindow_getHeight(droidbridge_environ->droidbridgeWindow);
    const char* mesa_mode = getenv("DROIDBRIDGE_MESA_MODE");
    const bool direct_kgsl = mesa_mode != NULL
            && strcmp(mesa_mode, "freedreno_kgsl") == 0;
    // Direct Mesa's GLBridge establishes its EGLConfig/native format when it
    // creates the surface. Do not preformat the same ANativeWindow here too.
    if (!direct_kgsl) {
        ANativeWindow_setBuffersGeometry(
                droidbridge_environ->droidbridgeWindow,
                droidbridge_environ->savedWidth,
                droidbridge_environ->savedHeight,
                AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
        );
    }
    droidbridgeInitOpenGL();
    return 1;
}

/*
 * Cleanroom 0.7+ (lwjgly) + Vulkan Zink / Turnip.
 *
 * On Forge the GLFW facade creates the OSMesa/Zink context itself. Cleanroom
 * instead asks SDL3 for the context, and SDL on Android only creates contexts
 * through EGL, which the OSMesa route does not have. Before this backend existed
 * SDL produced no context, droidbridgeCreateContext() found no SDL context to
 * borrow, and the game crashed right after libOSMesa loaded.
 *
 * libdroidbridge_sdl3_zink_egl.so (sdl3_zink_egl_facade.c) is selected as SDL's
 * EGL library for this route. It never creates a real EGLSurface on the Android
 * window (OSMesa locks that window as its CPU producer), and forwards context
 * creation, make-current, swap, swap interval and GL proc lookup to the
 * functions below, which drive the same OSMesa bridge table Forge uses. Once SDL
 * holds that context, the existing Cleanroom "adopt live SDL GL context" path in
 * droidbridgeInit/CreateContext/MakeCurrent/SwapBuffers works unchanged.
 */
static int g_cleanroomZinkInitState = 0; /* 0 = not yet, 1 = ready, -1 = failed */

static int droidbridgeCleanroomZinkEnsureInit(const char* reason) {
    if (g_cleanroomZinkInitState != 0) return g_cleanroomZinkInitState > 0;
    /* droidbridgeInit()'s legacy fallback may already have installed the OSMesa
     * table (it runs when the GLFW facade initializes before SDL creates its
     * context). Never load OSMesa/Turnip a second time. */
    if (droidbridge_environ != NULL
            && droidbridge_environ->config_renderer == RENDERER_VK_ZINK
            && br_init_context != NULL && OSMesaCreateContext_p != NULL) {
        g_cleanroomZinkInitState = 1;
        printf("DroidBridgeCleanroomZink: reusing OSMesa/Zink bridge initialized by droidbridgeInit reason=%s\n",
               reason != NULL ? reason : "unknown");
        fflush(stdout);
        return 1;
    }
    if (droidbridge_environ == NULL || droidbridge_environ->droidbridgeWindow == NULL) {
        printf("DroidBridgeCleanroomZink: OSMesa/Zink init deferred; no Android window yet reason=%s\n",
               reason != NULL ? reason : "unknown");
        fflush(stdout);
        return 0; /* Do not latch: the window can still be published. */
    }

    ANativeWindow_acquire(droidbridge_environ->droidbridgeWindow);
    droidbridge_environ->savedWidth = ANativeWindow_getWidth(droidbridge_environ->droidbridgeWindow);
    droidbridge_environ->savedHeight = ANativeWindow_getHeight(droidbridge_environ->droidbridgeWindow);
    ANativeWindow_setBuffersGeometry(
            droidbridge_environ->droidbridgeWindow,
            droidbridge_environ->savedWidth,
            droidbridge_environ->savedHeight,
            AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM);
    droidbridgeInitOpenGL();

    const bool ready = droidbridge_environ->config_renderer == RENDERER_VK_ZINK
            && br_init_context != NULL
            && br_make_current != NULL
            && br_swap_buffers != NULL
            && br_get_current != NULL;
    g_cleanroomZinkInitState = ready ? 1 : -1;
    printf("DroidBridgeCleanroomZink: OSMesa/Zink bridge %s for SDL3 reason=%s renderer=%d window=%dx%d createContext=%p\n",
           ready ? "ready" : "FAILED",
           reason != NULL ? reason : "unknown",
           droidbridge_environ->config_renderer,
           droidbridge_environ->savedWidth,
           droidbridge_environ->savedHeight,
           (void*) br_init_context);
    fflush(stdout);
    return ready ? 1 : 0;
}

__attribute__((visibility("default"), used))
void* droidbridge_cleanroom_zink_create_context(void* share) {
    if (!droidbridgeCleanroomZinkEnsureInit("SDL eglCreateContext")) return NULL;
    basic_render_window_t* context = br_init_context((basic_render_window_t*) share);
    printf("DroidBridgeCleanroomZink: SDL context created context=%p share=%p\n",
           (void*) context, share);
    fflush(stdout);
    return context;
}

__attribute__((visibility("default"), used))
int droidbridge_cleanroom_zink_make_current(void* context) {
    /* OSMesa cannot unbind a context (osm_make_current(NULL) would also leave
     * the bridge without a current bundle for the next swap). SDL's release
     * calls only change its own bookkeeping; the single game context stays. */
    if (context == NULL) return 1;
    if (g_cleanroomZinkInitState <= 0 || br_make_current == NULL) return 0;
    br_make_current((basic_render_window_t*) context);
    return 1;
}

__attribute__((visibility("default"), used))
int droidbridge_cleanroom_zink_swap_buffers(void) {
    if (g_cleanroomZinkInitState <= 0 || br_swap_buffers == NULL
            || br_get_current == NULL || br_get_current() == NULL) {
        return 0;
    }
    br_swap_buffers();
    return 1;
}

__attribute__((visibility("default"), used))
int droidbridge_cleanroom_zink_swap_interval(int interval) {
    /* Logical VSync state is already recorded by droidbridgeSwapInterval();
     * this only forwards the interval to the OSMesa window producer. */
    if (g_cleanroomZinkInitState > 0 && br_swap_interval != NULL) {
        br_swap_interval(interval > 0 ? 1 : 0);
    }
    return 1;
}

__attribute__((visibility("default"), used))
void* droidbridge_cleanroom_zink_get_proc_address(const char* name) {
    if (name == NULL || name[0] == '\0') return NULL;
    if (OSMesaGetProcAddress_p == NULL
            && !droidbridgeCleanroomZinkEnsureInit("SDL eglGetProcAddress")) {
        return NULL;
    }
    return OSMesaGetProcAddress_p != NULL ? OSMesaGetProcAddress_p(name) : NULL;
}

__attribute__((visibility("default"), used))
int droidbridge_cleanroom_zink_window_size(int* width, int* height) {
    if (droidbridge_environ == NULL || droidbridge_environ->droidbridgeWindow == NULL) return 0;
    if (width != NULL) *width = ANativeWindow_getWidth(droidbridge_environ->droidbridgeWindow);
    if (height != NULL) *height = ANativeWindow_getHeight(droidbridge_environ->droidbridgeWindow);
    return 1;
}

EXTERNAL_API void droidbridgeSetWindowHint(int hint, int value) {
    if (hint != GLFW_CLIENT_API) {
        return;
    }

    switch (value) {
        case GLFW_NO_API:
            droidbridge_environ->config_renderer = RENDERER_VULKAN;
            /* Nothing to do: initialization is handled in Java-side */
            break;

        case GLFW_OPENGL_API:
            /* Nothing to do: initialization is called in droidbridgeCreateContext */
            break;

        default:
            printf("GLFW: Unimplemented API 0x%x\n", value);
            abort();
    }
}

EXTERNAL_API int droidbridgeGetWindowClientApi(void* window) {
    if (window == NULL || droidbridge_environ == NULL) return GLFW_NO_API;

    /*
     * Report the API of the queried window, not the latest global window hint.
     * Vulkan Reforged sets GLFW_NO_API before it asks whether NeoForge's already
     * existing early-display window was OpenGL. That old handle is the GL bridge
     * bundle, while a contextless Vulkan window is the process ANativeWindow.
     */
    int api;
    if (droidbridge_environ->mainWindowBundle != NULL
            && window == (void*) droidbridge_environ->mainWindowBundle) {
        api = GLFW_OPENGL_API;
    } else if (droidbridge_environ->droidbridgeWindow != NULL
            && window == (void*) droidbridge_environ->droidbridgeWindow) {
        api = GLFW_NO_API;
    } else {
        /* Non-main GL contexts are still GL bridge bundles. Keep this fallback
         * tied to the current bridge mode without overriding the two exact
         * identities above. */
        api = droidbridge_environ->config_renderer == RENDERER_VULKAN
                ? GLFW_NO_API
                : GLFW_OPENGL_API;
    }

    printf("DroidBridgeGLFW: GLFW_CLIENT_API window=%p mainBundle=%p nativeWindow=%p result=0x%x\n",
           window,
           (void*) droidbridge_environ->mainWindowBundle,
           (void*) droidbridge_environ->droidbridgeWindow,
           api);
    fflush(stdout);
    return api;
}

/*
 * Translate only DroidBridge's OpenGL early-window bundle to the real Android
 * ANativeWindow before vkCreateAndroidSurfaceKHR. All ordinary GLFW/Vulkan
 * window handles are returned unchanged so Fabric and other working paths do
 * not enter this compatibility handoff.
 */
JNIEXPORT jlong JNICALL
Java_org_lwjgl_glfw_CallbackBridge_nativeResolveVulkanSurfaceWindow(
        JNIEnv* env,
        jclass clazz,
        jlong glfwWindow) {
    (void) env;
    (void) clazz;

    void* requested = (void*) (uintptr_t) glfwWindow;
    /*
     * NeoForge 26.2 Vitrail uses the real ANativeWindow for the new Vulkan
     * window, while the FML early display has an older GLBridge window bundle.
     * The original resolver handled only bundle-shaped GLFW handles and
     * therefore skipped the real ANativeWindow case entirely. This opt-in
     * handoff is requested on the Vulkan render thread immediately before
     * vkCreateAndroidSurfaceKHR.
     *
     * Do not run this on Fabric or other NeoForge games: destroying their EGL
     * surface without the matching transition would break working launches.
     */
    static int vitrailNativeWindowHandoffComplete = 0;
    if (!vitrailNativeWindowHandoffComplete
            && env_enabled(getenv("DROIDBRIDGE_NEOFORGE_VITRAIL_GL_HANDOFF"))
            && droidbridge_environ != NULL
            && droidbridge_environ->droidbridgeWindow != NULL
            && requested == (void*) droidbridge_environ->droidbridgeWindow
            && droidbridge_environ->mainWindowBundle != NULL) {
        gl_render_window_t* loaderWindow =
                (gl_render_window_t*) droidbridge_environ->mainWindowBundle;
        printf("DroidBridgeVitrailNeoForge v45: Vulkan native window=%p; releasing early EGL window bundle=%p\n",
               requested, (void*) loaderWindow);
        fflush(stdout);
        if (gl_release_window_surface_for_vulkan(loaderWindow)) {
            vitrailNativeWindowHandoffComplete = 1;
            printf("DroidBridgeVitrailNeoForge v45: EGL window released; Vulkan can acquire native window=%p\n",
                   requested);
        } else {
            printf("DroidBridgeVitrailNeoForge v45: ERROR early EGL window release failed; inspect EGL error above\n");
        }
        fflush(stdout);
        return glfwWindow;
    }
    if (droidbridge_environ == NULL
            || droidbridge_environ->mainWindowBundle == NULL
            || requested != (void*) droidbridge_environ->mainWindowBundle) {
        return glfwWindow;
    }

    ANativeWindow* native_window = droidbridge_environ->droidbridgeWindow;
    if (native_window == NULL) {
        printf("DroidBridgeVulkanSurface: GLBridge bundle=%p has no ANativeWindow; keeping original handle\n",
               requested);
        fflush(stdout);
        return glfwWindow;
    }

    printf("DroidBridgeVulkanSurface: GLBridge early-window bundle=%p nativeWindow=%p; moving loader GL context to pbuffer\n",
           requested,
           (void*) native_window);
    fflush(stdout);

    if (!gl_release_window_surface_for_vulkan(
            (gl_render_window_t*) droidbridge_environ->mainWindowBundle)) {
        /*
         * Never pass the GL bundle into the Android Vulkan driver: that is the
         * native-crash condition this bridge exists to prevent. Returning the
         * real ANativeWindow converts any remaining ownership problem into a
         * normal Vulkan error instead of a SIGSEGV.
         */
        printf("DroidBridgeVulkanSurface: WARNING EGL window release failed for bundle=%p; using real ANativeWindow for safe Vulkan failure\n",
               requested);
        fflush(stdout);
    }

    printf("DroidBridgeVulkanSurface: resolved GLBridge bundle=%p -> ANativeWindow=%p\n",
           requested,
           (void*) native_window);
    fflush(stdout);
    return (jlong) (uintptr_t) native_window;
}

EXTERNAL_API void droidbridgeDestroyWindow(void* window) {
    if (window == NULL || droidbridge_environ == NULL) return;

    if (db_cleanroom_owns_sdl3()) {
        /* The legacy LWJGL facade is only borrowing Cleanroom's SDL context.
         * SDL/cleanroom remains the sole owner of destruction. */
        return;
    }

    /*
     * Destroy based on the handle being destroyed, not the latest global GLFW
     * hint. Vulkan Reforged may already have requested GLFW_NO_API when it
     * destroys NeoForge's old OpenGL early window. That old handle is still the
     * GL bridge's mainWindowBundle and must release its EGLWindowSurface before
     * Vulkan can reuse the underlying ANativeWindow.
     */
    if (droidbridge_environ->mainWindowBundle != NULL
            && window == (void*) droidbridge_environ->mainWindowBundle) {
        printf("DroidBridgeGLFW: destroying renderer window bundle window=%p nativeWindow=%p bridgeDestroy=%p renderer=%d\n",
               window,
               (void*) droidbridge_environ->droidbridgeWindow,
               (void*) br_destroy_context,
               droidbridge_environ->config_renderer);
        fflush(stdout);
        if (br_destroy_context != NULL) {
            br_destroy_context((basic_render_window_t*) window);
        } else {
            printf("DroidBridgeGLFW: renderer destroy callback is unavailable; leaving bundle for process teardown\n");
            fflush(stdout);
        }
    }
}

EXTERNAL_API void droidbridgeSwapBuffers(void) {
    const int64_t presentEntryNs = droidbridgeMonotonicNs();
    droidbridgeFramePaceIfNeeded("glfwSwapBuffers", false);
    calculateFPS();

    if (db_cleanroom_owns_sdl3()) {
        uint64_t cleanroom_probe_id = 0;
        int cleanroom_probe = 0;
        if (droidbridge_environ != NULL && droidbridge_environ->isGrabbing) {
            cleanroom_probe_id = ++g_cleanroomGrabbedSwapProbeCount;
            cleanroom_probe = cleanroom_probe_id <= DROIDBRIDGE_CLEANROOM_SWAP_PROBE_VERBOSE_FRAMES
                    || (cleanroom_probe_id % DROIDBRIDGE_CLEANROOM_SWAP_PROBE_PERIODIC_FRAMES) == 0;
        }
        if (cleanroom_probe) {
            printf("DroidBridgeCleanroomProbe: SWAP_ENTRY id=%" PRIu64 " pendingVsync=%d\n",
                   cleanroom_probe_id,
                   __atomic_load_n(&g_cleanroomPendingSwapInterval, __ATOMIC_ACQUIRE));
            fflush(stdout);
        }

        const int pending_interval = __atomic_exchange_n(
                &g_cleanroomPendingSwapInterval,
                -1,
                __ATOMIC_ACQ_REL);
        if (pending_interval >= 0) {
            /*
             * This function is reached from Minecraft's client/render thread,
             * where SDL's wrapped EGL provider has its valid thread-local
             * display/context cache. Apply live VSync here rather than from the
             * Android/UI options observer thread.
             */
            droidbridgeSwapInterval(pending_interval);
            printf("DroidBridgeCleanroomSDL3: applied deferred live VSync on render thread interval=%d\n",
                   pending_interval);
            fflush(stdout);
        }
        if (cleanroom_probe) {
            printf("DroidBridgeCleanroomProbe: SWAP_CALL id=%" PRIu64 "\n",
                   cleanroom_probe_id);
            fflush(stdout);
        }
        /*
         * Time the SDL-owned swap exactly like the NativeGLFW/GL4ES/Zink paths.
         * Without this the adaptive VSync observer never ran for Cleanroom, so
         * the default TextureView surface (whose producer never blocks on the
         * swap interval) rendered uncapped at 300-500 FPS with VSync on.
         */
        const int64_t cleanroomSwapStartNs = droidbridgeMonotonicNs();
        int cleanroom_swap_result = droidbridge_sdl3_swap_existing_gl_window();
        const int64_t cleanroomSwapEndNs = droidbridgeMonotonicNs();
        droidbridgeObserveGlSwap(presentEntryNs, cleanroomSwapStartNs, cleanroomSwapEndNs);
        droidbridgePerfRecordFrame(presentEntryNs, cleanroomSwapEndNs - cleanroomSwapStartNs);
        if (cleanroom_probe) {
            printf("DroidBridgeCleanroomProbe: SWAP_RETURN id=%" PRIu64 " result=%d\n",
                   cleanroom_probe_id, cleanroom_swap_result);
            fflush(stdout);
        }
        if (!cleanroom_swap_result) {
            printf("DroidBridgeCleanroomSDL3: SDL-owned swap failed; frame not presented\n");
            fflush(stdout);
        }
        return;
    }

    if (db_native_glfw_enabled()) {
        db_native_glfw_swap_counter++;
        db_native_glfw_reapply_swap_interval_if_needed("beforeSwap");
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            db_native_glfw_swap_buffers_fn swap_buffers =
                    (db_native_glfw_swap_buffers_fn) dlsym(handle, "droidbridge_native_glfw_swap_buffers");
            if (swap_buffers != NULL) {
                /* Time the real Mesa swap so VSync can fall back to adaptive
                 * pacing when the interval is accepted but does not block
                 * (Freedreno on TextureView, including Minecraft 26.3's SDL3
                 * presentation, which reaches this path through NativeGLFW). */
                const int64_t swapStartNs = droidbridgeMonotonicNs();
                swap_buffers();
                const int64_t swapEndNs = droidbridgeMonotonicNs();
                droidbridgeObserveGlSwap(presentEntryNs, swapStartNs, swapEndNs);
                droidbridgePerfRecordFrame(presentEntryNs, swapEndNs - swapStartNs);
            } else {
                const char* error = dlerror();
                printf("DroidBridgeNativeGLFW: missing droidbridge_native_glfw_swap_buffers error=%s\n", error ? error : "unknown");
                fflush(stdout);
            }
        } else {
            printf("DroidBridgeNativeGLFW: droidbridgeSwapBuffers frame=%" PRIu64 " no native handle\n", db_native_glfw_swap_counter);
            fflush(stdout);
        }
        return;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VK_ZINK ||
        droidbridge_environ->config_renderer == RENDERER_GL4ES) {
        const int64_t swapStartNs = droidbridgeMonotonicNs();
        br_swap_buffers();
        const int64_t swapEndNs = droidbridgeMonotonicNs();
        droidbridgeObserveGlSwap(presentEntryNs, swapStartNs, swapEndNs);
        droidbridgePerfRecordFrame(presentEntryNs, swapEndNs - swapStartNs);
    }

    if (droidbridge_environ->config_renderer == RENDERER_VIRGL) {
        const int64_t swapStartNs = droidbridgeMonotonicNs();
        virglSwapBuffers();
        droidbridgePerfRecordFrame(presentEntryNs, droidbridgeMonotonicNs() - swapStartNs);
    }
}

EXTERNAL_API void droidbridgeMakeCurrent(void* window) {
    if (db_cleanroom_owns_sdl3()) {
        /* ContextGL.releaseCurrent() passes NULL. The SDL context belongs to
         * Cleanroom, so do not detach/destroy it from the legacy facade. */
        if (window == NULL) return;
        if (!droidbridge_sdl3_make_existing_gl_context_current(
                window, "legacy-lwjgl-make-current")) {
            printf("DroidBridgeCleanroomSDL3: could not restore borrowed SDL GL context=%p\n", window);
            fflush(stdout);
        }
        return;
    }

    if (db_native_glfw_enabled()) {
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            if (droidbridge_environ != NULL && droidbridge_environ->droidbridgeWindow == NULL) {
                (void) db_native_glfw_adopt_sdl3_game_window("droidbridgeMakeCurrent");
            }
            if (!db_native_glfw_surface_attached) {
                db_native_glfw_attach_existing_window("droidbridgeMakeCurrent");
            }
            (void) db_native_glfw_make_current_checked(
                    handle,
                    window != NULL ? window : (void*) droidbridge_environ->droidbridgeWindow,
                    "droidbridgeMakeCurrent"
            );
        }
        return;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VK_ZINK ||
        droidbridge_environ->config_renderer == RENDERER_GL4ES) {
        br_make_current((basic_render_window_t*) window);
    }

    if (droidbridge_environ->config_renderer == RENDERER_VIRGL) {
        virglMakeCurrent(window);
    }
}

EXTERNAL_API void* droidbridgeCreateContext(void* contextSrc) {
    if (db_cleanroom_owns_sdl3()) {
        /* Cleanroom/lwjgly has already created and made current an SDL GL
         * context before legacy Display/ContextGL asks for one. Borrow that
         * handle instead of creating a second EGLWindowSurface on the same
         * ANativeWindow (Android would reject the second producer with
         * EGL_BAD_ALLOC). */
        void* context = droidbridge_sdl3_get_current_gl_context();
        if (context == NULL) {
            printf("DroidBridgeCleanroomSDL3: no current SDL GL context available for legacy LWJGL facade\n");
            fflush(stdout);
            return NULL;
        }
        printf("DroidBridgeCleanroomSDL3: legacy LWJGL facade borrowing SDL GL context=%p shared=%p\n",
               context,
               contextSrc);
        fflush(stdout);
        return context;
    }

    if (db_native_glfw_enabled()) {
        void* handle = db_native_glfw_open();
        if (handle != NULL) {
            /* 26.3+ SDL3 does not call setupBridgeWindow().  Adopt the
             * Surface that sdl3_native_window_bridge.c already published
             * before asking NativeGLFW to create the real game EGLSurface. */
            if (droidbridge_environ != NULL && droidbridge_environ->droidbridgeWindow == NULL) {
                (void) db_native_glfw_adopt_sdl3_game_window("droidbridgeCreateContext");
            }
            db_native_glfw_attach_existing_window("droidbridgeCreateContext");
            db_native_glfw_configure_if_available(handle);
            db_native_glfw_create_context_fn create_context =
                    (db_native_glfw_create_context_fn) dlsym(handle, "droidbridge_native_glfw_create_context");
            if (create_context != NULL) {
                void* ctx = create_context(contextSrc);
                printf("DroidBridgeNativeGLFW: droidbridgeCreateContext returned %p\n", ctx);
                if (ctx == NULL) {
                    printf("DroidBridgeNativeGLFW: refusing invalid NULL NativeGLFW context\n");
                    fflush(stdout);
                    return NULL;
                }

                if (!db_native_glfw_make_current_checked(
                        handle,
                        (void*) droidbridge_environ->droidbridgeWindow,
                        "droidbridgeCreateContext"
                )) {
                    db_native_glfw_game_context_ready = 0;
                    printf("DroidBridgeNativeGLFW: refusing context because eglMakeCurrent did not succeed\n");
                    fflush(stdout);
                    return NULL;
                }
                db_native_glfw_game_context_ready = 1;
                printf("DroidBridgeNativeGLFW: game/render context ready; linkerhook must preserve current context\n");
                fflush(stdout);
                return ctx;
            }
        }
        return NULL;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VULKAN) {
        /*
         * Forge 1.20.1's VulkanMod port creates its GLFW_NO_API Minecraft
         * window without first destroying Forge's early OpenGL window. On
         * Android both handles resolve to the same ANativeWindow, so EGL still
         * owns an EGLWindowSurface when vkCreateAndroidSurfaceKHR runs and the
         * Vulkan loader returns VK_ERROR_NATIVE_WINDOW_IN_USE_KHR.
         *
         * Do not make this a generic Vulkan behavior. Vulkan Reforged/NeoForge
         * already performs its own old-window handoff and depends on being able
         * to inspect/destroy that window itself. The Java compatibility layer
         * arms this flag only for the exact 0.7 Forge 1.20.1 fat-port shape.
         */
        const char* forge1201_handoff = getenv("DROIDBRIDGE_VULKANMOD_FORGE1201_GL_HANDOFF");
        if (forge1201_handoff != NULL
                && strcmp(forge1201_handoff, "1") == 0
                && droidbridge_environ->mainWindowBundle != NULL) {
            basic_render_window_t* old_gl_window =
                    droidbridge_environ->mainWindowBundle;
            printf("DroidBridgeGLFW: Forge 1.20.1 VulkanMod releasing early GL window before GLFW_NO_API handoff bundle=%p nativeWindow=%p\n",
                   (void*) old_gl_window,
                   (void*) droidbridge_environ->droidbridgeWindow);
            fflush(stdout);
            if (br_destroy_context != NULL) {
                br_destroy_context(old_gl_window);
            } else {
                printf("DroidBridgeGLFW: Forge 1.20.1 handoff could not destroy early renderer bundle because no bridge destroy callback is installed\n");
                fflush(stdout);
            }
        }
        return (void*) droidbridge_environ->droidbridgeWindow;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VIRGL) {
        return virglCreateContext(contextSrc);
    }

    return br_init_context((basic_render_window_t*) contextSrc);
}

void* maybe_load_vulkan(void) {
    const char* current = getenv("VULKAN_PTR");
    if (current == NULL || current[0] == '\0') {
        load_vulkan();
        current = getenv("VULKAN_PTR");
    }

    if (current == NULL || current[0] == '\0') {
        printf("OSMDroid: maybe_load_vulkan(): no Vulkan pointer available\n");
        return NULL;
    }

    return (void*) strtoull(current, NULL, 16);
}

static int frameCount = 0;
static int fps = 0;
static time_t lastTime = 0;

static int64_t g_framePaceLastNs = 0;
static uint64_t g_framePaceCounter = 0;
static volatile int g_glSwapIntervalEnabled = 0;
static volatile int g_glAdaptivePacingArmed = 0;
static int g_glFastSwapStreak = 0;
static int64_t g_glLastPresentEntryNs = 0;
static int g_glAdaptivePacingLogged = 0;
static int g_glBlockingSwapObserved = 0;
static int g_glBlockingSwapStreak = 0;
static volatile int g_framePaceTargetFpsOverride = 0;
/* Java frame cap (Minecraft's Max Framerate) handed to the native pacer by
 * org.lwjgl.opengl.Sync while VSync is on, so LWJGL 2's sleep limiter and this
 * pacer never run at the same time (two independent limiters at the same rate
 * drift against each other and drop whole frames: 54 FPS at a 60 cap, 70-80 at
 * 120). The cap expires a few frames after Sync stops reporting it, which is
 * what happens when Max Framerate is set to Unlimited. */
static volatile int g_javaFrameCapFps = 0;
static volatile int g_javaFrameCapFramesLeft = 0;
static int g_javaFrameCapLoggedFps = -1;
static int g_javaFrameCapLoggedHandoff = 0;
static volatile int g_vulkanStartupVsyncChecked = 0;
/* Set only after the LWJGL Vulkan present path is actually observed. The
 * launch-time System Vulkan preference is not proof that Minecraft selected
 * its Vulkan backend (26.1.x can still be OpenGL). */
static volatile int g_actualVulkanPresentationObserved = 0;
/* -1 means no live in-game override has reached native code yet. Launch-time
 * environment then decides the initial state. 0/1 are authoritative after the
 * player changes Minecraft's VSync option. */
static volatile int g_liveMinecraftVsyncOverride = -1;
/* Android can stop the BufferQueue producer before Vulkan notices Activity
 * lifecycle changes. The LWJGL acquire hook waits on this gate instead of
 * letting Minecraft turn VK_TIMEOUT into a fatal GPU-timeout crash. */
static volatile int g_vulkanPresentationPaused = 0;
/* Incremented for every pause/resume edge so an acquire that was already in
 * flight when Android detached the producer still forces one clean swapchain
 * recreation after the app returns. */
static volatile int g_vulkanPresentationGeneration = 0;

static bool droidbridgeDirectFreedrenoPresentation(void) {
    const char* mesaMode = getenv("DROIDBRIDGE_MESA_MODE");
    const char* renderer = getenv("DROIDBRIDGE_RENDERER");
    return env_enabled(getenv("DROIDBRIDGE_MESA"))
            && ((mesaMode != NULL && strcasecmp(mesaMode, "freedreno_kgsl") == 0)
                || (renderer != NULL && strcasecmp(renderer, "freedreno_kgsl") == 0));
}

static bool droidbridgeVulkanModOwnsPresentation(void) {
    return env_enabled(getenv("DROIDBRIDGE_VULKANMOD_PRESENTATION_OWNER"));
}

static bool droidbridgeFramePacingEnvEnabled(void) {
    /* Direct Freedreno/Mesa presents through the real EGL swap interval, so the
     * launcher's FRAME_PACING variable is ignored here and Minecraft's live
     * interval decides. Pacing is only *allowed* while VSync is on; it only
     * *engages* once droidbridgeObserveGlSwap() proves eglSwapInterval(1) is not
     * blocking. That happens on the default TextureView surface: TextureView's
     * consumer lives in the app, so Android makes the producer's dequeue
     * non-blocking and swaps run uncapped whatever the interval. On SurfaceView
     * the swap really waits for vsync, the observer sees that and stays
     * disarmed, so the two limiters never stack. */
    if (droidbridgeDirectFreedrenoPresentation()) return g_glSwapIntervalEnabled != 0;
    /* Cleanroom/lwjgly owns the SDL GL context and Minecraft's live VSync reaches
     * droidbridgeSwapInterval() directly. Use the same rule as direct Freedreno:
     * allowed while VSync is on, engaged only after the observer proves the swap
     * does not block (TextureView), disarmed again on a blocking SurfaceView. */
    if (db_cleanroom_owns_sdl3()) return g_glSwapIntervalEnabled != 0;
    const char* value = getenv("DROIDBRIDGE_VSYNC_FRAME_PACING");
    return env_enabled(value);
}

static bool droidbridgeVulkanFifoEnabled(void) {
    const char* value = getenv("DROIDBRIDGE_VULKAN_FORCE_FIFO");
    return env_enabled(value);
}

static int droidbridgeLogicalVsyncEnabled(void) {
    /* VulkanMod owns VkSwapchainKHR creation and present-mode selection. Never
     * let DroidBridge's live Minecraft VSync bridge rewrite that request or arm
     * the acquire-cycle pacer. ICD routing remains independent of this flag. */
    if (droidbridgeVulkanModOwnsPresentation()) return 0;

    const int liveOverride = __atomic_load_n(
            &g_liveMinecraftVsyncOverride,
            __ATOMIC_ACQUIRE);
    if (liveOverride >= 0) return liveOverride != 0;

    /* The launch-time logical pacer is authoritative for wrapped/system
     * Vulkan. Keep FORCE_FIFO as a compatibility fallback for component sets
     * installed before the Java bootstrap started exporting pacing=1. */
    return droidbridgeFramePacingEnvEnabled() || droidbridgeVulkanFifoEnabled();
}

static int droidbridgeVulkanPresentationPaused(void) {
    return __atomic_load_n(&g_vulkanPresentationPaused, __ATOMIC_ACQUIRE) != 0;
}

static void droidbridgeSetVulkanPresentationPaused(int paused, const char* reason) {
    const int normalized = paused != 0 ? 1 : 0;
    const int previous = __atomic_exchange_n(
            &g_vulkanPresentationPaused,
            normalized,
            __ATOMIC_ACQ_REL);
    if (previous != normalized) {
        const int generation = __atomic_add_fetch(
                &g_vulkanPresentationGeneration,
                1,
                __ATOMIC_ACQ_REL);
        printf("DroidBridgeVulkanLifecycle: presentationPaused=%d previous=%d generation=%d reason=%s\n",
               normalized,
               previous,
               generation,
               reason != NULL ? reason : "unknown");
        fflush(stdout);
    }
}

static int droidbridgeDisplayTargetFps(void) {
    int liveOverride = __atomic_load_n(&g_framePaceTargetFpsOverride, __ATOMIC_RELAXED);
    if (liveOverride >= 30 && liveOverride <= 360) {
        return liveOverride;
    }

    const char* value = getenv("DROIDBRIDGE_VSYNC_TARGET_FPS");
    if (value != NULL && value[0] != '\0') {
        char* end = NULL;
        long parsed = strtol(value, &end, 10);
        if (end != value && parsed >= 30 && parsed <= 360) {
            return (int) parsed;
        }
    }
    return 60;
}

/* Pacing target = display refresh, lowered to Minecraft's Max Framerate when a
 * live Java frame cap is below it. */
static int droidbridgeFramePacingTargetFps(void) {
    const int displayFps = droidbridgeDisplayTargetFps();
    const int cap = __atomic_load_n(&g_javaFrameCapFps, __ATOMIC_RELAXED);
    if (cap >= 10 && cap < displayFps
            && __atomic_load_n(&g_javaFrameCapFramesLeft, __ATOMIC_RELAXED) > 0) {
        return cap;
    }
    return displayFps;
}

static int64_t droidbridgeMonotonicNs(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((int64_t) ts.tv_sec * 1000000000LL) + (int64_t) ts.tv_nsec;
}

static void droidbridgeSleepNs(int64_t ns) {
    if (ns <= 0) return;
    struct timespec req;
    req.tv_sec = (time_t) (ns / 1000000000LL);
    req.tv_nsec = (long) (ns % 1000000000LL);
    while (nanosleep(&req, &req) != 0 && errno == EINTR) {
        // retry with remaining time
    }
}

/*
 * ===== Display-synced pacing (DroidBridgeVsyncPacer) =====
 *
 * The software pacers below exist because on TextureView (and, as the logs show,
 * on SurfaceView too) eglSwapInterval(1) is accepted but the swap never blocks.
 * Sleeping "one target period after the previous frame" keeps the average right,
 * but that free-running timer is not locked to the panel: it drifts against the
 * real refresh, so every few seconds two frames land in one refresh and the next
 * refresh repeats one. That reads as stutter at a steady "60 fps".
 *
 * Instead, a small looper thread listens to Android's Choreographer, which
 * reports the timestamp of every display refresh. The pacers then release each
 * frame at a fixed phase of the refresh cycle, stepping a whole number of
 * refreshes per frame. No drift is possible: the grid comes from the display.
 *
 * Default phase 50% (mid-refresh). TextureView's renderer takes the newest
 * queued frame a few ms after each refresh, at a moment that wobbles, so the
 * release must stay clear of that window: in simulation 33% raced it badly,
 * 40-60% was clean. On SurfaceView (latch waits for the GPU) earlier is a little
 * better; 50% is the setting that held up for both.
 *
 * Falls back to the old timer whenever the clock has no fresh reading.
 *   DROIDBRIDGE_VSYNC_ALIGNED_PACING=0            -> always use the old timer
 *   DROIDBRIDGE_VSYNC_PACE_PHASE_PERCENT=0..90    -> release phase (default 50)
 * With the Performance Logger on, one DroidBridgeVsyncPacer line per 10 s reports
 * how many frames stayed on cadence and how many cost an extra refresh.
 */
typedef struct AChoreographer AChoreographer;
typedef void (*db_choreo_frame_cb64)(int64_t frameTimeNanos, void* data);
typedef void (*db_choreo_frame_cb)(long frameTimeNanos, void* data);

static AChoreographer* (*g_vsyncGetInstance)(void) = NULL;
static void (*g_vsyncPostFrameCallback64)(AChoreographer*, db_choreo_frame_cb64, void*) = NULL;
static void (*g_vsyncPostFrameCallback)(AChoreographer*, db_choreo_frame_cb, void*) = NULL;

static int g_vsyncClockState = 0;        /* 0 not started, 1 running, -1 unavailable */
static int g_vsyncWakeFd = -1;
static int64_t g_vsyncLastNs = 0;        /* last refresh timestamp (CLOCK_MONOTONIC) */
static int64_t g_vsyncPeriodNs = 0;      /* smoothed refresh period */
static int64_t g_vsyncLastUseNs = 0;     /* last time a pacer asked for a slot */
static int g_vsyncCallbackPending = 0;   /* clock thread only */
static AChoreographer* g_vsyncChoreographer = NULL; /* clock thread only */

#define DB_VSYNC_WAKE_IDENT 1
#define DB_VSYNC_IDLE_STOP_NS 2000000000LL     /* stop listening 2 s after last use */
#define DB_VSYNC_STALE_NS 250000000LL          /* readings older than this are not used */
#define DB_VSYNC_MIN_PERIOD_NS 4000000LL       /* 250 Hz */
#define DB_VSYNC_MAX_PERIOD_NS 50000000LL      /* 20 Hz */

static void droidbridgeVsyncPost(void);

static int g_vsyncMismatchStreak = 0;   /* clock thread only */

static void droidbridgeVsyncRecord(int64_t frameTimeNs) {
    g_vsyncCallbackPending = 0;
    const int64_t last = __atomic_load_n(&g_vsyncLastNs, __ATOMIC_ACQUIRE);
    if (last > 0 && frameTimeNs > last) {
        const int64_t delta = frameTimeNs - last;
        const bool deltaInRange = delta >= DB_VSYNC_MIN_PERIOD_NS && delta <= DB_VSYNC_MAX_PERIOD_NS;
        int64_t period = __atomic_load_n(&g_vsyncPeriodNs, __ATOMIC_RELAXED);
        if (period >= DB_VSYNC_MIN_PERIOD_NS && period <= DB_VSYNC_MAX_PERIOD_NS) {
            /* A callback can miss a refresh now and then; divide by how many elapsed. */
            const int64_t elapsed = (delta + period / 2) / period;
            bool matched = false;
            if (elapsed >= 1 && elapsed <= 4) {
                const int64_t sample = delta / elapsed;
                if (sample * 4 > period * 3 && sample * 4 < period * 5) {
                    period = (period * 15 + sample) / 16;
                    matched = elapsed == 1;
                }
            }
            /* Readings that keep disagreeing mean the panel changed rate (120 <-> 60 Hz):
             * every one then looks like a "skip" (or arrives early). Real skips are
             * occasional, so six in a row is a rate change - adopt the new period. */
            if (matched) {
                g_vsyncMismatchStreak = 0;
            } else if (++g_vsyncMismatchStreak >= 6 && deltaInRange) {
                period = delta;
                g_vsyncMismatchStreak = 0;
            }
        } else if (deltaInRange) {
            period = delta;
        }
        __atomic_store_n(&g_vsyncPeriodNs, period, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_vsyncLastNs, frameTimeNs, __ATOMIC_RELEASE);

    const int64_t lastUse = __atomic_load_n(&g_vsyncLastUseNs, __ATOMIC_ACQUIRE);
    if (frameTimeNs - lastUse < DB_VSYNC_IDLE_STOP_NS) {
        droidbridgeVsyncPost(); /* keep listening while a pacer is active */
    }
}

static void droidbridgeVsyncOnFrame64(int64_t frameTimeNanos, void* data) {
    (void) data;
    droidbridgeVsyncRecord(frameTimeNanos);
}

static void droidbridgeVsyncOnFrame(long frameTimeNanos, void* data) {
    (void) data;
    droidbridgeVsyncRecord((int64_t) frameTimeNanos);
}

/* Clock thread only. */
static void droidbridgeVsyncPost(void) {
    if (g_vsyncCallbackPending || g_vsyncChoreographer == NULL) return;
    if (g_vsyncPostFrameCallback64 != NULL) {
        g_vsyncPostFrameCallback64(g_vsyncChoreographer, droidbridgeVsyncOnFrame64, NULL);
    } else {
        g_vsyncPostFrameCallback(g_vsyncChoreographer, droidbridgeVsyncOnFrame, NULL);
    }
    g_vsyncCallbackPending = 1;
}

static void* droidbridgeVsyncClockThread(void* arg) {
    (void) arg;
    /* The wake fd is registered without a callback and read back through the
     * ident pollOnce returns, which a looper only accepts when prepared with
     * ALOOPER_PREPARE_ALLOW_NON_CALLBACKS (with 0, ALooper_addFd refuses it). */
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    const char* failure = NULL;
    if (looper == NULL) {
        failure = "ALooper_prepare failed";
    } else if ((g_vsyncChoreographer = g_vsyncGetInstance()) == NULL) {
        failure = "AChoreographer_getInstance returned NULL";
    } else if (ALooper_addFd(looper, g_vsyncWakeFd, DB_VSYNC_WAKE_IDENT,
                             ALOOPER_EVENT_INPUT, NULL, NULL) != 1) {
        failure = "ALooper_addFd refused the wake fd";
    }
    if (failure != NULL) {
        __atomic_store_n(&g_vsyncClockState, -1, __ATOMIC_RELEASE);
        printf("DroidBridgeVsyncPacer: clock thread setup failed (%s); timer pacing stays in use\n", failure);
        fflush(stdout);
        return NULL;
    }
    printf("DroidBridgeVsyncPacer: Choreographer clock thread running\n");
    fflush(stdout);
    droidbridgeVsyncPost();
    for (;;) {
        const int ident = ALooper_pollOnce(-1, NULL, NULL, NULL);
        if (ident == DB_VSYNC_WAKE_IDENT) {
            uint64_t ignored = 0;
            while (read(g_vsyncWakeFd, &ignored, sizeof(ignored)) > 0) {}
            droidbridgeVsyncPost();
        }
    }
    return NULL;
}

/* Starts the clock on first use; wakes it if it went idle. Any thread. */
static void droidbridgeVsyncEnsureRunning(int64_t nowNs) {
    __atomic_store_n(&g_vsyncLastUseNs, nowNs, __ATOMIC_RELEASE);
    int state = __atomic_load_n(&g_vsyncClockState, __ATOMIC_ACQUIRE);
    if (state < 0) return;
    if (state == 0) {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&g_vsyncClockState, &expected, 1, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return; /* another thread is starting it */
        }
        void* android = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (android != NULL) {
            *(void**) &g_vsyncGetInstance = dlsym(android, "AChoreographer_getInstance");
            *(void**) &g_vsyncPostFrameCallback64 = dlsym(android, "AChoreographer_postFrameCallback64");
            *(void**) &g_vsyncPostFrameCallback = dlsym(android, "AChoreographer_postFrameCallback");
        }
        g_vsyncWakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        pthread_t thread;
        pthread_attr_t attr;
        if (g_vsyncGetInstance == NULL
                || (g_vsyncPostFrameCallback64 == NULL && g_vsyncPostFrameCallback == NULL)
                || g_vsyncWakeFd < 0
                || pthread_attr_init(&attr) != 0) {
            __atomic_store_n(&g_vsyncClockState, -1, __ATOMIC_RELEASE);
            printf("DroidBridgeVsyncPacer: Choreographer API unavailable; timer pacing stays in use\n");
            fflush(stdout);
            return;
        }
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&thread, &attr, droidbridgeVsyncClockThread, NULL) != 0) {
            __atomic_store_n(&g_vsyncClockState, -1, __ATOMIC_RELEASE);
            printf("DroidBridgeVsyncPacer: clock thread could not start; timer pacing stays in use\n");
            fflush(stdout);
        }
        pthread_attr_destroy(&attr);
        return;
    }
    /* Running. If readings stopped because nobody paced for a while, wake it. */
    const int64_t last = __atomic_load_n(&g_vsyncLastNs, __ATOMIC_ACQUIRE);
    const int64_t period = __atomic_load_n(&g_vsyncPeriodNs, __ATOMIC_ACQUIRE);
    if (g_vsyncWakeFd >= 0 && (last <= 0 || nowNs - last > (period > 0 ? period * 3 : 50000000LL))) {
        const uint64_t one = 1;
        (void) !write(g_vsyncWakeFd, &one, sizeof(one));
    }
}

/* Ceil to the grid anchor + phase + n * period. Pure. */
static int64_t droidbridgeVsyncSnapUp(int64_t t, int64_t gridOrigin, int64_t periodNs) {
    const int64_t delta = t - gridOrigin;
    const int64_t n = delta >= 0 ? (delta + periodNs - 1) / periodNs : -((-delta) / periodNs);
    return gridOrigin + n * periodNs;
}

static int64_t droidbridgeVsyncSnapDown(int64_t t, int64_t gridOrigin, int64_t periodNs) {
    const int64_t delta = t - gridOrigin;
    const int64_t n = delta >= 0 ? delta / periodNs : -((-delta + periodNs - 1) / periodNs);
    return gridOrigin + n * periodNs;
}

/*
 * Pure scheduling step, kept free of clocks and globals so it can be simulated.
 * Returns the time to release this frame (== nowNs when it is already late) and
 * updates *lastSlotNs. *advancedRefreshes gets how many refreshes this frame
 * moved the cadence (== step when on time), or 0 for the first frame.
 */
static int64_t droidbridgeVsyncPlanRelease(int64_t nowNs, int64_t anchorNs, int64_t periodNs,
                                           int step, int64_t phaseNs, int64_t* lastSlotNs,
                                           int* advancedRefreshes) {
    const int64_t gridOrigin = anchorNs + phaseNs;
    const int64_t previous = *lastSlotNs;
    *advancedRefreshes = 0;

    if (previous <= 0 || nowNs - previous > periodNs * (step + 4)) {
        /* First frame, or back from a long stall: join the grid fresh. */
        const int64_t slot = droidbridgeVsyncSnapUp(nowNs, gridOrigin, periodNs);
        *lastSlotNs = slot;
        return slot;
    }

    /* Re-snap so a refined period estimate never walks the cadence off-grid. */
    const int64_t target = droidbridgeVsyncSnapUp(previous + (int64_t) step * periodNs - periodNs / 4,
                                                  gridOrigin, periodNs);
    int64_t slot;
    int64_t release;
    if (nowNs <= target) {
        slot = target;
        release = target;
    } else {
        /* Late: go now (waiting would only add a refresh of delay), and keep
         * the next frame on the grid. */
        slot = droidbridgeVsyncSnapDown(nowNs, gridOrigin, periodNs);
        release = nowNs;
    }
    *advancedRefreshes = (int) ((slot - previous + periodNs / 2) / periodNs);
    *lastSlotNs = slot;
    return release;
}

/* Cadence stats (render thread). */
static int64_t g_vsyncStatsWindowStartNs = 0;
static uint32_t g_vsyncStatsOnCadence = 0;
static uint32_t g_vsyncStatsLate1 = 0;
static uint32_t g_vsyncStatsLate2 = 0;
static uint32_t g_vsyncStatsTimerFallback = 0;
static int g_vsyncLoggedActive = 0;

static void droidbridgeVsyncStatsTick(int64_t nowNs, int step, int64_t periodNs, int phasePercent) {
    if (g_vsyncStatsWindowStartNs == 0) {
        g_vsyncStatsWindowStartNs = nowNs;
        return;
    }
    if (nowNs - g_vsyncStatsWindowStartNs < 10000000000LL) return;
    if (env_enabled(getenv("DROIDBRIDGE_PERF_LOG"))) {
        const uint32_t total = g_vsyncStatsOnCadence + g_vsyncStatsLate1 + g_vsyncStatsLate2;
        printf("DroidBridgeVsyncPacer: secs=%.1f refreshHz=%.2f step=%d phase=%d%% frames=%u onCadence=%u"
               " extraRefresh1=%u extraRefresh2plus=%u timerFallback=%u\n",
               (double) (nowNs - g_vsyncStatsWindowStartNs) / 1000000000.0,
               periodNs > 0 ? 1000000000.0 / (double) periodNs : 0.0,
               step, phasePercent, total, g_vsyncStatsOnCadence,
               g_vsyncStatsLate1, g_vsyncStatsLate2, g_vsyncStatsTimerFallback);
        fflush(stdout);
    }
    g_vsyncStatsWindowStartNs = nowNs;
    g_vsyncStatsOnCadence = g_vsyncStatsLate1 = g_vsyncStatsLate2 = 0;
    g_vsyncStatsTimerFallback = 0;
}

/*
 * Called by a pacer right before it would sleep. Returns the absolute release
 * time (sleep until it; may equal nowNs), or -1 when the display clock cannot
 * be used for this frame - then the caller keeps its own timer.
 * *lastSlotNs is the caller's cadence state (0 = start fresh).
 */
EXTERNAL_API int64_t droidbridgeVsyncPaceRelease(int64_t nowNs, int targetFps, int64_t* lastSlotNs) {
    static int aligned = -1;
    static int phasePercent = 50;
    if (aligned < 0) {
        const char* value = getenv("DROIDBRIDGE_VSYNC_ALIGNED_PACING");
        aligned = (value != NULL && value[0] == '0') ? 0 : 1;
        const char* phase = getenv("DROIDBRIDGE_VSYNC_PACE_PHASE_PERCENT");
        if (phase != NULL && phase[0] != '\0') {
            char* end = NULL;
            long parsed = strtol(phase, &end, 10);
            if (end != phase && parsed >= 0 && parsed <= 90) phasePercent = (int) parsed;
        }
        printf("DroidBridgeVsyncPacer: display-synced pacing %s phase=%d%%\n",
               aligned ? "enabled" : "disabled by DROIDBRIDGE_VSYNC_ALIGNED_PACING=0", phasePercent);
        fflush(stdout);
    }
    if (!aligned || nowNs <= 0 || targetFps <= 0) return -1;

    droidbridgeVsyncEnsureRunning(nowNs);
    const int64_t anchor = __atomic_load_n(&g_vsyncLastNs, __ATOMIC_ACQUIRE);
    const int64_t period = __atomic_load_n(&g_vsyncPeriodNs, __ATOMIC_ACQUIRE);
    if (anchor <= 0 || period < DB_VSYNC_MIN_PERIOD_NS || period > DB_VSYNC_MAX_PERIOD_NS
            || nowNs - anchor > DB_VSYNC_STALE_NS) {
        g_vsyncStatsTimerFallback++;
        *lastSlotNs = 0;
        droidbridgeVsyncStatsTick(nowNs, 1, period, phasePercent);
        return -1;
    }

    /* Whole refreshes per frame: 60 fps on 60 Hz -> 1, on 120 Hz -> 2, a 30 cap -> 2. */
    const int64_t targetPeriod = 1000000000LL / (int64_t) targetFps;
    int step = (int) ((targetPeriod + period / 2) / period);
    if (step < 1) step = 1;

    int advanced = 0;
    const int64_t release = droidbridgeVsyncPlanRelease(nowNs, anchor, period, step,
                                                        period * phasePercent / 100,
                                                        lastSlotNs, &advanced);
    if (advanced > 0) {
        if (advanced <= step) g_vsyncStatsOnCadence++;
        else if (advanced == step + 1) g_vsyncStatsLate1++;
        else g_vsyncStatsLate2++;
    }
    if (!g_vsyncLoggedActive) {
        g_vsyncLoggedActive = 1;
        printf("DroidBridgeVsyncPacer: locked to display refreshHz=%.2f step=%d targetFps=%d\n",
               1000000000.0 / (double) period, step, targetFps);
        fflush(stdout);
    }
    droidbridgeVsyncStatsTick(nowNs, step, period, phasePercent);
    return release;
}

static void droidbridgeFramePaceIfNeeded(const char* reason, bool vulkanFrame) {
    /* Age the Java frame cap once per presented frame; Sync renews it every
     * frame while Max Framerate is below Unlimited. */
    {
        const int framesLeft = __atomic_load_n(&g_javaFrameCapFramesLeft, __ATOMIC_RELAXED);
        if (framesLeft > 0) {
            __atomic_store_n(&g_javaFrameCapFramesLeft, framesLeft - 1, __ATOMIC_RELAXED);
            if (framesLeft == 1 && g_javaFrameCapLoggedFps != 0) {
                g_javaFrameCapLoggedFps = 0;
                g_framePaceLastNs = 0;
                g_framePaceCounter = 0;
                printf("DroidBridgeFrameCap: Minecraft frame cap released; pacing at display rate targetFps=%d\n",
                       droidbridgeDisplayTargetFps());
                fflush(stdout);
            }
        }
    }
    bool pacingRequested = droidbridgeFramePacingEnvEnabled();

    /*
     * Vulkan present modes already own presentation timing. Sleeping here before
     * vkQueuePresentKHR adds a second limiter on top of FIFO, halves throughput on
     * high-refresh displays and prevents VSync OFF from exposing real performance.
     * Keep the software pacer exclusively for wrapped OpenGL implementations whose
     * eglSwapInterval(1) call is known to return without blocking.
     */
    if (vulkanFrame) {
        if (__atomic_exchange_n(&g_vulkanStartupVsyncChecked, 1, __ATOMIC_RELAXED) == 0) {
            printf("DroidBridgeVulkanVSync: native frame sleep bypassed fifo=%d requestedPacing=%d targetFps=%d reason=%s\n",
                   droidbridgeVulkanFifoEnabled() ? 1 : 0,
                   pacingRequested ? 1 : 0,
                   droidbridgeFramePacingTargetFps(),
                   reason != NULL ? reason : "unknown");
            fflush(stdout);
        }
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
        return;
    }

    bool enabled = pacingRequested
            && g_glSwapIntervalEnabled
            && __atomic_load_n(&g_glAdaptivePacingArmed, __ATOMIC_ACQUIRE) != 0;

    if (!enabled) {
        if (g_framePaceLastNs != 0) {
            g_framePaceLastNs = 0;
            g_framePaceCounter = 0;
        }
        return;
    }

    int targetFps = droidbridgeFramePacingTargetFps();
    const int64_t intervalNs = 1000000000LL / (int64_t) targetFps;
    int64_t now = droidbridgeMonotonicNs();

    if (g_framePaceLastNs == 0) {
        g_framePaceLastNs = now;
        g_framePaceCounter = 0;
        printf("DroidBridgeFramePacer: enabled targetFps=%d intervalNs=%lld reason=%s\n",
               targetFps,
               (long long) intervalNs,
               reason != NULL ? reason : "unknown");
        fflush(stdout);
        return;
    }

    /* Prefer releasing the frame on the display's own refresh grid; the timer
     * below is the fallback when no fresh Choreographer reading exists. */
    static int64_t framePaceVsyncSlotNs = 0;
    int64_t sleepNs;
    const int64_t vsyncRelease = droidbridgeVsyncPaceRelease(now, targetFps, &framePaceVsyncSlotNs);
    if (vsyncRelease >= 0) {
        sleepNs = vsyncRelease - now;
        droidbridgeSleepNs(sleepNs);
        g_framePaceLastNs = vsyncRelease > now ? vsyncRelease : now;
    } else {
        int64_t next = g_framePaceLastNs + intervalNs;
        sleepNs = next - now;
        if (sleepNs > 0) {
            droidbridgeSleepNs(sleepNs);
            g_framePaceLastNs = next;
        } else {
            // If rendering stalled, resync instead of trying to catch up and burst frames.
            g_framePaceLastNs = now;
        }
    }

    g_framePaceCounter++;
    // Avoid synchronous stdout/file flushes every second. Those diagnostics were
    // visible as periodic frame-time spikes on high-refresh-rate devices.
    if (g_framePaceCounter <= 2 || (g_framePaceCounter % 3600ULL) == 0ULL) {
        printf("DroidBridgeFramePacer: frame=%" PRIu64 " targetFps=%d sleptNs=%lld reason=%s\n",
               g_framePaceCounter,
               targetFps,
               (long long) (sleepNs > 0 ? sleepNs : 0),
               reason != NULL ? reason : "unknown");
        fflush(stdout);
    }
}

static void droidbridgeResetGlAdaptivePacing(void) {
    __atomic_store_n(&g_glAdaptivePacingArmed, 0, __ATOMIC_RELEASE);
    g_glFastSwapStreak = 0;
    g_glLastPresentEntryNs = 0;
    g_glBlockingSwapObserved = 0;
    g_glBlockingSwapStreak = 0;
    g_framePaceLastNs = 0;
    g_framePaceCounter = 0;
}

static void droidbridgeObserveGlSwap(
        int64_t presentEntryNs,
        int64_t swapStartNs,
        int64_t swapEndNs) {
    if (!droidbridgeFramePacingEnvEnabled()
            || !g_glSwapIntervalEnabled
            || presentEntryNs <= 0
            || swapStartNs <= 0
            || swapEndNs < swapStartNs) {
        droidbridgeResetGlAdaptivePacing();
        return;
    }

    const int targetFps = droidbridgeFramePacingTargetFps();
    const int64_t periodNs = 1000000000LL / (int64_t) targetFps;
    const int64_t swapDurationNs = swapEndNs - swapStartNs;
    const int64_t presentIntervalNs = g_glLastPresentEntryNs > 0
            ? presentEntryNs - g_glLastPresentEntryNs : 0;
    g_glLastPresentEntryNs = presentEntryNs;

    /* Ignore isolated SurfaceFlinger/world-load stalls. Four consecutive samples are
     * required before treating EGL as the pacing clock, and a sustained fast sequence
     * can recover software pacing if the provider becomes nonblocking again. */
    const bool blockingSample = swapDurationNs >= (periodNs * 3) / 5
            && presentIntervalNs > 0
            && presentIntervalNs >= (periodNs * 4) / 5;
    const bool fastSample = swapDurationNs < periodNs / 4;

    if (blockingSample) {
        if (g_glBlockingSwapStreak < 1000) g_glBlockingSwapStreak++;
        g_glFastSwapStreak = 0;
    } else {
        g_glBlockingSwapStreak = 0;
    }

    if (!g_glBlockingSwapObserved && g_glBlockingSwapStreak >= 4) {
        g_glBlockingSwapObserved = 1;
        if (__atomic_exchange_n(&g_glAdaptivePacingArmed, 0, __ATOMIC_ACQ_REL) != 0) {
            printf("DroidBridgeFramePacer: stable blocking EGL VSync observed; software pacing disarmed targetFps=%d swapDurationNs=%lld\n",
                   targetFps, (long long) swapDurationNs);
            fflush(stdout);
        }
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
        return;
    }

    if (g_glBlockingSwapObserved) {
        if (fastSample && presentIntervalNs > 0
                && presentIntervalNs < (periodNs * 9) / 10) {
            if (g_glFastSwapStreak < 1000) g_glFastSwapStreak++;
            if (g_glFastSwapStreak >= 8) {
                g_glBlockingSwapObserved = 0;
                g_glBlockingSwapStreak = 0;
            } else {
                return;
            }
        } else {
            g_glFastSwapStreak = 0;
            return;
        }
    }

    if (presentIntervalNs > 0
            && presentIntervalNs < (periodNs * 9) / 10
            && swapDurationNs < periodNs / 4) {
        if (g_glFastSwapStreak < 1000) g_glFastSwapStreak++;
    } else if (__atomic_load_n(&g_glAdaptivePacingArmed, __ATOMIC_ACQUIRE) == 0) {
        g_glFastSwapStreak = 0;
    }

    if (g_glFastSwapStreak >= 6
            && __atomic_exchange_n(&g_glAdaptivePacingArmed, 1, __ATOMIC_ACQ_REL) == 0) {
        g_framePaceLastNs = swapEndNs;
        g_framePaceCounter = 0;
        if (!g_glAdaptivePacingLogged) {
            g_glAdaptivePacingLogged = 1;
            printf("DroidBridgeFramePacer: eglSwapInterval is nonblocking; adaptive software pacing armed targetFps=%d presentIntervalNs=%lld swapDurationNs=%lld\n",
                   targetFps,
                   (long long) presentIntervalNs,
                   (long long) swapDurationNs);
            fflush(stdout);
        }
    }
}

/*
 * Called once per frame from org.lwjgl.opengl.Sync.sync(fps) through
 * libdroidbridge_openjdk_hooks. Returns 1 when VSync is on and DroidBridge will
 * enforce the cap itself, so Sync must skip LWJGL 2's sleep limiter; returns 0
 * to keep the Java limiter (VSync off, or a cap below the refresh rate that the
 * pacer cannot enforce because the driver's swap is the pacing clock).
 */
__attribute__((visibility("default"), used))
int droidbridge_offer_java_frame_cap(int requestedFps) {
    int handoff = 0;
    int cap = 0;
    if (requestedFps > 0
            && droidbridgeFramePacingEnvEnabled()
            && g_glSwapIntervalEnabled) {
        const int displayFps = droidbridgeDisplayTargetFps();
        if (requestedFps >= displayFps) {
            /* VSync already limits to the refresh rate; the Java limiter would
             * only fight it. */
            handoff = 1;
        } else if (__atomic_load_n(&g_glAdaptivePacingArmed, __ATOMIC_ACQUIRE) != 0) {
            handoff = 1;
            cap = requestedFps < 10 ? 10 : requestedFps;
        }
    }

    const int previousCap = __atomic_exchange_n(&g_javaFrameCapFps, cap, __ATOMIC_RELAXED);
    __atomic_store_n(&g_javaFrameCapFramesLeft, cap > 0 ? 3 : 0, __ATOMIC_RELAXED);
    if (previousCap != cap) {
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
    }
    if (cap != g_javaFrameCapLoggedFps || handoff != g_javaFrameCapLoggedHandoff) {
        g_javaFrameCapLoggedFps = cap;
        g_javaFrameCapLoggedHandoff = handoff;
        printf("DroidBridgeFrameCap: maxFps=%d vsync=%d pacerArmed=%d -> %s targetFps=%d\n",
               requestedFps,
               (droidbridgeFramePacingEnvEnabled() && g_glSwapIntervalEnabled) ? 1 : 0,
               __atomic_load_n(&g_glAdaptivePacingArmed, __ATOMIC_ACQUIRE) != 0 ? 1 : 0,
               handoff ? (cap > 0 ? "native pacer enforces cap" : "VSync limits, Java limiter skipped")
                       : "Java Sync limiter",
               droidbridgeFramePacingTargetFps());
        fflush(stdout);
    }
    return handoff;
}

void calculateFPS(void) {
    frameCount++;
    time_t currentTime = time(NULL);

    if (currentTime != lastTime) {
        lastTime = currentTime;
        fps = frameCount;
        frameCount = 0;
    }
}

/*
 * DroidBridgePerf: periodic frame-time summary written to latestlog (opt-in).
 *
 * One line every DROIDBRIDGE_PERF_LOG_SECONDS (default 10, clamp 2..120). Frame
 * times are the interval between consecutive presents measured on the render
 * thread, so they include game logic, rendering, the swap and any pacing sleep.
 * Enabled when DROIDBRIDGE_PERF_LOG is truthy (Launcher Settings toggle) and can be
 * switched live from the in-game controls menu; when off the per-frame cost is one
 * atomic load and one cached int compare. Only one short printf per window, so
 * it does not reintroduce the per-second flush spikes noted in the frame pacer.
 */
#define DROIDBRIDGE_PERF_MAX_SAMPLES 8192
#define DROIDBRIDGE_PERF_STALL_NS 2000000000LL
static int g_perfState = -1;                 /* -1 unknown, 0 off, 1 on */
static int64_t g_perfWindowNs = 10000000000LL;
static int64_t g_perfWindowStartNs = 0;
static int64_t g_perfLastPresentNs = 0;
static uint32_t g_perfFrameUs[DROIDBRIDGE_PERF_MAX_SAMPLES];
static int g_perfSampleCount = 0;
static uint64_t g_perfFrames = 0;
static int64_t g_perfFrameSumNs = 0;
static int64_t g_perfFrameMaxNs = 0;
static int64_t g_perfSwapSumNs = 0;
static int64_t g_perfSwapMaxNs = 0;
static uint64_t g_perfSwapSamples = 0;
static uint32_t g_perfOver17 = 0;
static uint32_t g_perfOver33 = 0;
static uint32_t g_perfOver50 = 0;
static uint32_t g_perfOver100 = 0;
static uint32_t g_perfStalls = 0;
static uint64_t g_perfWindowIndex = 0;

static int droidbridgePerfCompareU32(const void* a, const void* b) {
    const uint32_t x = *(const uint32_t*) a;
    const uint32_t y = *(const uint32_t*) b;
    return (x > y) - (x < y);
}

/*
 * Google Play's memory vital is anonymous RSS + swap of the game process. Read the
 * same two numbers from /proc/self/status so the Performance Logger shows what
 * Play measures, next to Play's app limit for this device's RAM tier.
 */
static long droidbridgeReadStatusKb(const char* text, const char* key) {
    const char* line = strstr(text, key);
    if (line == NULL) return -1;
    line += strlen(key);
    while (*line == ' ' || *line == '\t') line++;
    return strtol(line, NULL, 10);
}

static int droidbridgePlayAppLimitMb(long memTotalMb) {
    if (memTotalMb < 3200) return 0;
    if (memTotalMb < 4800) return 2048;
    if (memTotalMb < 9216) return 2304;
    if (memTotalMb < 14336) return 3328;
    if (memTotalMb < 18432) return 4352;
    return 0;
}

static void droidbridgePerfLogMemory(void) {
    static long peakMb = 0;
    static long memTotalMb = -1;
    char buffer[4096];

    if (memTotalMb < 0) {
        memTotalMb = 0;
        FILE* meminfo = fopen("/proc/meminfo", "r");
        if (meminfo != NULL) {
            size_t n = fread(buffer, 1, sizeof(buffer) - 1, meminfo);
            fclose(meminfo);
            buffer[n] = '\0';
            long kb = droidbridgeReadStatusKb(buffer, "MemTotal:");
            if (kb > 0) memTotalMb = kb / 1024;
        }
    }

    FILE* status = fopen("/proc/self/status", "r");
    if (status == NULL) return;
    size_t n = fread(buffer, 1, sizeof(buffer) - 1, status);
    fclose(status);
    buffer[n] = '\0';

    const long rssAnonKb = droidbridgeReadStatusKb(buffer, "RssAnon:");
    long swapKb = droidbridgeReadStatusKb(buffer, "VmSwap:");
    if (rssAnonKb < 0) return;
    if (swapKb < 0) swapKb = 0;

    const long totalMb = (rssAnonKb + swapKb) / 1024;
    if (totalMb > peakMb) peakMb = totalMb;
    const int limitMb = droidbridgePlayAppLimitMb(memTotalMb);
    printf("DroidBridgeMemory: anonRssPlusSwapMb=%ld (rssAnon=%ld swap=%ld) peakMb=%ld"
           " deviceRamMb=%ld playLimitMb=%d %s\n",
           totalMb, rssAnonKb / 1024, swapKb / 1024, peakMb, memTotalMb, limitMb,
           limitMb <= 0 ? "no-limit-for-this-tier" : (totalMb > limitMb ? "OVER" : "ok"));
}

static void droidbridgePerfResetWindow(int64_t nowNs) {
    g_perfWindowStartNs = nowNs;
    g_perfSampleCount = 0;
    g_perfFrames = 0;
    g_perfFrameSumNs = 0;
    g_perfFrameMaxNs = 0;
    g_perfSwapSumNs = 0;
    g_perfSwapMaxNs = 0;
    g_perfSwapSamples = 0;
    g_perfOver17 = g_perfOver33 = g_perfOver50 = g_perfOver100 = 0;
    g_perfStalls = 0;
}

/*
 * In-game toggle (GameActivity > In-game controls > Performance logger). The UI
 * thread only posts a request; the render thread applies it at its next present,
 * so every counter above stays owned by the render thread. -1 = no request.
 */
static int g_perfLiveRequest = -1;

/* Returns 1 when the state changed. */
static int droidbridgePerfApplyLiveRequest(int64_t presentEntryNs) {
    const int request = __atomic_exchange_n(&g_perfLiveRequest, -1, __ATOMIC_ACQ_REL);
    if (request < 0 || request == g_perfState) return 0;
    g_perfState = request;
    if (request) {
        /* Start a fresh window at this present: frames from before the toggle
         * are not mixed in, and the time logging was off is not one long frame. */
        droidbridgePerfResetWindow(presentEntryNs);
        g_perfLastPresentNs = presentEntryNs;
    } else {
        /* A partial window is dropped; the next "on" starts clean. */
        g_perfWindowStartNs = 0;
        g_perfLastPresentNs = 0;
    }
    printf("DroidBridgePerf: logging turned %s in game\n", request ? "on" : "off");
    fflush(stdout);
    return 1;
}

static void droidbridgePerfRecordFrame(int64_t presentEntryNs, int64_t swapDurationNs) {
    if (g_perfState < 0) {
        const char* value = getenv("DROIDBRIDGE_PERF_LOG");
        /* Opt-in: only "1"/"true"/... enables it (Launcher Settings > Performance Logger). */
        g_perfState = env_enabled(value) ? 1 : 0;
        const char* seconds = getenv("DROIDBRIDGE_PERF_LOG_SECONDS");
        if (seconds != NULL && seconds[0] != '\0') {
            char* end = NULL;
            long parsed = strtol(seconds, &end, 10);
            if (end != seconds && parsed >= 2 && parsed <= 120) {
                g_perfWindowNs = (int64_t) parsed * 1000000000LL;
            }
        }
    }
    if (__atomic_load_n(&g_perfLiveRequest, __ATOMIC_ACQUIRE) >= 0
            && droidbridgePerfApplyLiveRequest(presentEntryNs)
            && g_perfState == 1) {
        return; /* This present opened the new window; measure from the next one. */
    }
    if (g_perfState == 0 || presentEntryNs <= 0) return;

    if (g_perfWindowStartNs == 0) {
        droidbridgePerfResetWindow(presentEntryNs);
        g_perfLastPresentNs = presentEntryNs;
        return;
    }

    const int64_t frameNs = presentEntryNs - g_perfLastPresentNs;
    g_perfLastPresentNs = presentEntryNs;
    if (frameNs <= 0) return;

    if (frameNs >= DROIDBRIDGE_PERF_STALL_NS) {
        /* Pause menu, app switch, world load: count it, keep it out of the stats. */
        g_perfStalls++;
    } else {
        g_perfFrames++;
        g_perfFrameSumNs += frameNs;
        if (frameNs > g_perfFrameMaxNs) g_perfFrameMaxNs = frameNs;
        if (frameNs > 16700000LL) g_perfOver17++;
        if (frameNs > 33300000LL) g_perfOver33++;
        if (frameNs > 50000000LL) g_perfOver50++;
        if (frameNs > 100000000LL) g_perfOver100++;
        if (g_perfSampleCount < DROIDBRIDGE_PERF_MAX_SAMPLES) {
            g_perfFrameUs[g_perfSampleCount++] = (uint32_t) (frameNs / 1000LL);
        }
        if (swapDurationNs >= 0) {
            g_perfSwapSumNs += swapDurationNs;
            if (swapDurationNs > g_perfSwapMaxNs) g_perfSwapMaxNs = swapDurationNs;
            g_perfSwapSamples++;
        }
    }

    const int64_t elapsedNs = presentEntryNs - g_perfWindowStartNs;
    if (elapsedNs < g_perfWindowNs) return;

    if (g_perfFrames > 0 && g_perfSampleCount > 0) {
        qsort(g_perfFrameUs, (size_t) g_perfSampleCount, sizeof(uint32_t), droidbridgePerfCompareU32);
        const int p50Index = g_perfSampleCount / 2;
        int p99Index = (g_perfSampleCount * 99) / 100;
        if (p99Index >= g_perfSampleCount) p99Index = g_perfSampleCount - 1;
        const double p50Ms = g_perfFrameUs[p50Index] / 1000.0;
        const double p99Ms = g_perfFrameUs[p99Index] / 1000.0;
        const double avgMs = (double) g_perfFrameSumNs / (double) g_perfFrames / 1000000.0;
        const double fpsAvg = (double) g_perfFrames * 1000000000.0 / (double) g_perfFrameSumNs;
        const double low1Fps = p99Ms > 0.0 ? 1000.0 / p99Ms : 0.0;
        const double swapAvgMs = g_perfSwapSamples > 0
                ? (double) g_perfSwapSumNs / (double) g_perfSwapSamples / 1000000.0 : -1.0;
        g_perfWindowIndex++;
        printf("DroidBridgePerf: window=%" PRIu64 " secs=%.1f frames=%" PRIu64
               " fps=%.1f low1%%=%.1f frameMs avg=%.2f p50=%.2f p99=%.2f max=%.2f"
               " over16.7ms=%u over33ms=%u over50ms=%u over100ms=%u stalls=%u"
               " swapMs avg=%.2f max=%.2f vsync=%d pacer=%d targetFps=%d\n",
               g_perfWindowIndex,
               (double) elapsedNs / 1000000000.0,
               g_perfFrames,
               fpsAvg,
               low1Fps,
               avgMs,
               p50Ms,
               p99Ms,
               (double) g_perfFrameMaxNs / 1000000.0,
               g_perfOver17,
               g_perfOver33,
               g_perfOver50,
               g_perfOver100,
               g_perfStalls,
               swapAvgMs,
               (double) g_perfSwapMaxNs / 1000000.0,
               g_glSwapIntervalEnabled,
               __atomic_load_n(&g_glAdaptivePacingArmed, __ATOMIC_ACQUIRE),
               droidbridgeFramePacingTargetFps());
        droidbridgePerfLogMemory();
        fflush(stdout);
    }
    droidbridgePerfResetWindow(presentEntryNs);
}

/*
 * Presents that never reach droidbridgeSwapBuffers() - the SDL3 OpenJDK direct
 * swap used by Minecraft 26+ on wrapped renderers such as MobileGlues - report
 * here, so the Performance Logger covers them too. Same library, same thread
 * as the other callers (the game's render thread).
 */
EXTERNAL_API void droidbridgePerfRecordPresent(int64_t presentEntryNs, int64_t swapDurationNs) {
    droidbridgePerfRecordFrame(presentEntryNs, swapDurationNs);
}

/* In-game controls toggle. Safe from any thread: see droidbridgePerfApplyLiveRequest. */
EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetPerformanceLoggerEnabled(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    const int request = enabled ? 1 : 0;
    setenv("DROIDBRIDGE_PERF_LOG", request ? "1" : "0", 1);
    __atomic_store_n(&g_perfLiveRequest, request, __ATOMIC_RELEASE);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_GameActivity_nativeSetPerformanceLoggerEnabled(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetPerformanceLoggerEnabled(env, clazz, enabled);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_GameActivity_nativeSetPerformanceLoggerEnabled(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetPerformanceLoggerEnabled(env, clazz, enabled);
}

void setNativeWindowSwapInterval(struct ANativeWindow* nativeWindow, int swapInterval);
EXTERNAL_API void droidbridgeSwapInterval(int interval);
EXTERNAL_API int droidbridge_sdl3_set_openjdk_swap_interval(
        int requested,
        void *original_setter_ptr);

EXTERNAL_API JNIEXPORT jint JNICALL
Java_org_lwjgl_glfw_CallbackBridge_getCurrentFps(JNIEnv* env, jclass clazz) {
    return fps;
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVsyncTargetFps(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jint targetFps) {
    int normalized = (int) targetFps;
    if (normalized < 30 || normalized > 360) {
        normalized = 60;
    }

    int old = __atomic_exchange_n(&g_framePaceTargetFpsOverride, normalized, __ATOMIC_RELAXED);
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%d", normalized);
    setenv("DROIDBRIDGE_VSYNC_TARGET_FPS", buffer, 1);

    if (old != normalized) {
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
        printf("DroidBridgeFramePacer: live targetFps changed %d -> %d\n", old, normalized);
        fflush(stdout);
    }
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_GameActivity_nativeSetVsyncTargetFps(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jint targetFps) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVsyncTargetFps(env, clazz, targetFps);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_GameActivity_nativeSetVsyncTargetFps(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jint targetFps) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVsyncTargetFps(env, clazz, targetFps);
}

static void droidbridgeApplyMinecraftVsyncLive(int enabled) {
    const int normalized = enabled != 0 ? 1 : 0;

    if (droidbridgeVulkanModOwnsPresentation()) {
        /* GameActivity tracks options.txt globally, but VulkanMod has its own
         * swapchain/presentation policy. Clear any transient launcher values
         * written immediately before this JNI call and leave the mod's requested
         * present mode untouched. */
        __atomic_store_n(
                &g_liveMinecraftVsyncOverride,
                -1,
                __ATOMIC_RELEASE);
        setenv("FORCE_VSYNC", "false", 1);
        setenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC", "0", 1);
        setenv("DROIDBRIDGE_VSYNC_FRAME_PACING", "0", 1);
        /* Restore the immutable launch-time swapchain policy after GameActivity
         * updates the generic live VSync environment. VulkanMod 0.6.x can crash
         * when a live VSync change alters the swapchain image count and
         * destroySyncObjects() walks sync lists sized for the previous chain. */
        const char* stableFifo = getenv("DROIDBRIDGE_VULKANMOD_STABLE_FORCE_FIFO");
        const int stableFifoEnabled = env_enabled(stableFifo) ? 1 : 0;
        setenv("DROIDBRIDGE_VULKAN_FORCE_FIFO", stableFifoEnabled ? "1" : "0", 1);
        setenv("MESA_VK_WSI_PRESENT_MODE", stableFifoEnabled ? "fifo" : "", 1);
        droidbridgeRefreshForceVsyncFromEnvironment("vulkanModStablePresentation");
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
        printf("DroidBridgeVulkanVSync: VulkanMod stable presentation; ignored live VSync=%d and preserved launch-time swapchain mode (relaunch required)\n", normalized);
        fflush(stdout);
        return;
    }

    __atomic_store_n(
            &g_liveMinecraftVsyncOverride,
            normalized,
            __ATOMIC_RELEASE);
    const int actualVulkan = __atomic_load_n(
            &g_actualVulkanPresentationObserved,
            __ATOMIC_ACQUIRE) != 0;
    const int directFreedreno = droidbridgeDirectFreedrenoPresentation() ? 1 : 0;
    if (directFreedreno) {
        /* Minecraft's live GLFW interval is authoritative on direct Mesa. Do
         * not turn the live option back into a FORCE_VSYNC clamp: that can
         * double-throttle the Android BufferQueue and cause black/flickering
         * presents. The FRAME_PACING variable is ignored on this path; the
         * adaptive pacer engages only when the swap is proven non-blocking
         * (see droidbridgeFramePacingEnvEnabled). */
        setenv("FORCE_VSYNC", "false", 1);
        setenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC", "0", 1);
        setenv("DROIDBRIDGE_VSYNC_FRAME_PACING", "0", 1);
    } else {
        setenv("FORCE_VSYNC", normalized ? "true" : "false", 1);
        setenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC", normalized ? "1" : "0", 1);
        /* Wrapped OpenGL/Vulkan compatibility paths can still require the
         * logical fallback pacer. */
        setenv("DROIDBRIDGE_VSYNC_FRAME_PACING", normalized ? "1" : "0", 1);
    }
    droidbridgeRefreshForceVsyncFromEnvironment("liveMinecraftOption");

    if (!normalized) {
        g_framePaceLastNs = 0;
        g_framePaceCounter = 0;
    }

    if (droidbridge_environ == NULL) {
        printf("EGLBridge: live Minecraft VSync deferred enabled=%d; renderer environment unavailable\n", normalized);
        fflush(stdout);
        return;
    }

    if (droidbridge_environ->config_renderer == RENDERER_VULKAN || actualVulkan) {
        /* The patched LWJGL present-result hook observes this state and requests
         * one swapchain recreation when the live option changes. Do not mutate an
         * OpenGL swap interval merely because the launcher selected system Vulkan. */
        printf("EGLBridge: live Minecraft VSync enabled=%d applied to Vulkan swapchain state (FIFO authoritative)\n",
               normalized);
        fflush(stdout);
        return;
    }

    if (db_cleanroom_owns_sdl3()) {
        /*
         * Cleanroom's wrapped SDL EGL context cache is thread-local. This live
         * option callback can arrive from GameActivity instead of Minecraft's
         * client/render thread. Touching SDL_GL_SetSwapInterval or the wrapped
         * EGL helper here makes a valid gameplay context appear as
         * display/context/live = 0 on this foreign thread and can terminate the
         * process during world entry.
         *
         * Record the requested state only. droidbridgeSwapBuffers() drains it
         * on the render thread immediately before the next SDL-owned present.
         */
        __atomic_store_n(
                &g_cleanroomPendingSwapInterval,
                normalized,
                __ATOMIC_RELEASE);
        printf("DroidBridgeCleanroomSDL3: deferred live VSync to render thread interval=%d\n",
               normalized);
        fflush(stdout);
        return;
    }

    droidbridgeSwapInterval(normalized);

    /*
     * Snapshot 4's SDL3 wrapped-OpenGL path presents through the direct
     * OpenJDK shim and cached EGL surface, not the older bridge table above.
     * Apply the live option to that real presentation owner immediately so a
     * world reload is not required when changing VSync in Video Settings.
     */
    int sdl3_applied = 0;
    const char *sdl3_kind = getenv("DROIDBRIDGE_SDL3_OPENGL_KIND");
    const int direct_mesa_sdl3 = env_enabled(getenv("DROIDBRIDGE_NATIVE_GLFW_KGSL"))
            || (getenv("DROIDBRIDGE_MESA_MODE") != NULL
                && strcasecmp(getenv("DROIDBRIDGE_MESA_MODE"), "freedreno_kgsl") == 0);
    const int wrapped_sdl3 = env_enabled(getenv("DROIDBRIDGE_SDL3_WRAPPED_OPENGL"));
    if (direct_mesa_sdl3
            || wrapped_sdl3
            || (sdl3_kind != NULL
                && (strcasecmp(sdl3_kind, "mobileglues") == 0
                    || strcasecmp(sdl3_kind, "krypton") == 0))) {
        sdl3_applied = droidbridge_sdl3_set_openjdk_swap_interval(
                normalized,
                NULL);
    }

    printf("EGLBridge: live Minecraft VSync applied enabled=%d renderer=%d sdl3Presentation=%d directMesa=%d wrappedSdl3=%d kind=%s\n",
           normalized,
           droidbridge_environ->config_renderer,
           sdl3_applied,
           direct_mesa_sdl3,
           wrapped_sdl3,
           sdl3_kind != NULL ? sdl3_kind : "<none>");
    fflush(stdout);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeApplyMinecraftVsync(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    droidbridgeApplyMinecraftVsyncLive(enabled == JNI_TRUE ? 1 : 0);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_GameActivity_nativeApplyMinecraftVsync(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeApplyMinecraftVsync(env, clazz, enabled);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_GameActivity_nativeApplyMinecraftVsync(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz, jboolean enabled) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeApplyMinecraftVsync(env, clazz, enabled);
}

/*
 * OpenJDK-visible state API.
 *
 * libdroidbridge_runtime is loaded by Android/ART before the embedded HotSpot VM
 * starts, so JNI methods exported directly by this library are not associated
 * with the OpenJDK class loader. droidbridge_openjdk_hooks.so is loaded from
 * HotSpot and resolves these plain C symbols with dlsym().
 */
EXTERNAL_API __attribute__((visibility("default"))) void
droidbridge_openjdk_notify_vulkan_presentation(void) {
    const int previous = __atomic_exchange_n(
            &g_actualVulkanPresentationObserved,
            1,
            __ATOMIC_ACQ_REL);
    if (previous == 0) {
        printf("DroidBridgeVulkanVSync: actual Vulkan presentation observed; FIFO requested and Vulkan image-acquire cycles own supplemental pacing/FPS\n");
        fflush(stdout);
    }
}

EXTERNAL_API __attribute__((visibility("default"))) int
droidbridge_openjdk_is_logical_vsync_enabled(void) {
    return droidbridgeLogicalVsyncEnabled() ? 1 : 0;
}

EXTERNAL_API __attribute__((visibility("default"))) int
droidbridge_openjdk_is_presentation_paused(void) {
    return droidbridgeVulkanPresentationPaused() ? 1 : 0;
}

EXTERNAL_API __attribute__((visibility("default"))) int
droidbridge_openjdk_get_presentation_generation(void) {
    return (int) __atomic_load_n(
            &g_vulkanPresentationGeneration,
            __ATOMIC_ACQUIRE);
}

EXTERNAL_API __attribute__((visibility("default"))) int
droidbridge_openjdk_get_vsync_target_fps(void) {
    return droidbridgeFramePacingTargetFps();
}

/* ART-side compatibility JNI exports. OpenJDK resolves through the dedicated
 * droidbridge_openjdk_hooks library below, not through these symbols. */
EXTERNAL_API JNIEXPORT void JNICALL
Java_org_lwjgl_system_DroidBridgeFrameCounter_nativeNotifyVulkanPresentation(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz) {
    (void) env;
    (void) clazz;
    droidbridge_openjdk_notify_vulkan_presentation();
}

EXTERNAL_API JNIEXPORT jboolean JNICALL
Java_org_lwjgl_system_DroidBridgeFrameCounter_nativeIsLogicalVsyncEnabled(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz) {
    (void) env;
    (void) clazz;
    return droidbridge_openjdk_is_logical_vsync_enabled() ? JNI_TRUE : JNI_FALSE;
}

EXTERNAL_API JNIEXPORT jboolean JNICALL
Java_org_lwjgl_system_DroidBridgeFrameCounter_nativeIsPresentationPaused(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz) {
    (void) env;
    (void) clazz;
    return droidbridge_openjdk_is_presentation_paused() ? JNI_TRUE : JNI_FALSE;
}

EXTERNAL_API JNIEXPORT jint JNICALL
Java_org_lwjgl_system_DroidBridgeFrameCounter_nativeGetPresentationGeneration(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz) {
    (void) env;
    (void) clazz;
    return (jint) droidbridge_openjdk_get_presentation_generation();
}

EXTERNAL_API JNIEXPORT jint JNICALL
Java_org_lwjgl_system_DroidBridgeFrameCounter_nativeGetVsyncTargetFps(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz) {
    (void) env;
    (void) clazz;
    return (jint) droidbridge_openjdk_get_vsync_target_fps();
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVulkanPresentationPaused(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz,
        jboolean paused) {
    (void) env;
    (void) clazz;
    droidbridgeSetVulkanPresentationPaused(
            paused == JNI_TRUE ? 1 : 0,
            "Android GameActivity lifecycle");
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_javalauncher_GameActivity_nativeSetVulkanPresentationPaused(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz,
        jboolean paused) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVulkanPresentationPaused(
            env,
            clazz,
            paused);
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_ca_dnamobile_droidbridgelauncher_GameActivity_nativeSetVulkanPresentationPaused(
        ABI_COMPAT JNIEnv* env,
        ABI_COMPAT jclass clazz,
        jboolean paused) {
    Java_ca_dnamobile_dbridgelauncher_GameActivity_nativeSetVulkanPresentationPaused(
            env,
            clazz,
            paused);
}

EXTERNAL_API JNIEXPORT jlong JNICALL
Java_org_lwjgl_vulkan_VK_getVulkanDriverHandle(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass thiz) {
    printf("EGLBridge: LWJGL-side Vulkan loader requested the Vulkan handle\n");
    return (jlong) maybe_load_vulkan();
}

EXTERNAL_API JNIEXPORT void JNICALL
Java_org_lwjgl_vulkan_VK_onVKFrame(ABI_COMPAT JNIEnv* env, ABI_COMPAT jclass clazz) {
    __atomic_store_n(&g_actualVulkanPresentationObserved, 1, __ATOMIC_RELEASE);
    /* Compatibility-only backend detection for older native-declared VK classes.
     * Never sleep here: Vulkan present mode owns pacing. The patched LWJGL helper
     * coalesces duplicate queue-present wrapper hits for launcher FPS reporting. */
}

EXTERNAL_API void droidbridgeSwapInterval(int interval) {
    const int requested = interval;
    droidbridgeRefreshForceVsyncFromEnvironment("glfwSwapInterval");

    if (db_cleanroom_owns_sdl3()) {
        const int forced = (droidbridge_environ != NULL && droidbridge_environ->force_vsync)
                || env_enabled(getenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC"));
        const int normalized = forced ? 1 : (interval > 0 ? 1 : 0);
        g_glSwapIntervalEnabled = normalized;
        int result = droidbridge_sdl3_set_existing_gl_swap_interval(normalized);
        if (droidbridge_environ != NULL && droidbridge_environ->droidbridgeWindow != NULL) {
            setNativeWindowSwapInterval(droidbridge_environ->droidbridgeWindow, normalized);
        }
        printf("DroidBridgeCleanroomSDL3: legacy LWJGL swap interval reused SDL requested=%d effective=%d result=%d\n",
               requested, normalized, result);
        fflush(stdout);
        return;
    }

    /*
     * Legacy LWJGL2 on wrapped OpenGL backends such as Krypton/GL4ES provides a
     * trustworthy live glfwSwapInterval value. Do not let the launch-time
     * FORCE_VSYNC snapshot override an explicit in-game request of 0 for that
     * route. Keep the clamp for modern Minecraft, direct NativeGLFW/Freedreno,
     * and MobileGlues, where the compatibility safeguards still require it.
     */
    const int environment_forced =
            droidbridge_environ != NULL && droidbridge_environ->force_vsync ? 1 : 0;
    const int mobileglues_forced =
            env_enabled(getenv("DROIDBRIDGE_MOBILEGLUES_FORCE_VSYNC")) ? 1 : 0;
    const int mobileglues_renderer =
            env_enabled(getenv("DROIDBRIDGE_MOBILEGLUES_RENDERER")) ? 1 : 0;
    const int legacy_lwjgl2 =
            env_enabled(getenv("DROIDBRIDGE_LEGACY_LWJGL2")) ? 1 : 0;
    const int wrapped_opengl_controls_interval =
            legacy_lwjgl2
            && droidbridge_environ != NULL
            && droidbridge_environ->config_renderer == RENDERER_GL4ES
            && !db_native_glfw_enabled()
            && !mobileglues_renderer
            && !mobileglues_forced;
    const int direct_freedreno = droidbridgeDirectFreedrenoPresentation() ? 1 : 0;
    const int forced = environment_forced
            && !wrapped_opengl_controls_interval
            && !direct_freedreno;
    if (forced) interval = 1;
    int normalized = interval > 0 ? 1 : 0;
    const int previous_interval = g_glSwapIntervalEnabled;
    g_glSwapIntervalEnabled = normalized;
    if (previous_interval != normalized) {
        droidbridgeResetGlAdaptivePacing();
    }

    /*
     * Krypton/GL4ES can return success from eglSwapInterval(1) while Android's
     * presentation queue remains nonblocking. Legacy LWJGL2's live interval is
     * authoritative, so mirror it into the existing logical GLFW frame pacer.
     * This also makes an in-game OFF/ON toggle immediate without waiting for
     * options.txt to be flushed by old Minecraft versions.
     */
    if (wrapped_opengl_controls_interval) {
        setenv("DROIDBRIDGE_VSYNC_FRAME_PACING", normalized ? "1" : "0", 1);
        if (previous_interval != normalized) {
            g_framePaceLastNs = 0;
            g_framePaceCounter = 0;
        }
    }

    printf("EGLBridge: droidbridgeSwapInterval requested=%d normalized=%d forced=%d renderer=%d directMesa=%d legacyWrappedPacing=%d framePacing=%s targetFps=%s\n",
           requested,
           normalized,
           forced,
           droidbridge_environ->config_renderer,
           direct_freedreno,
           wrapped_opengl_controls_interval,
           getenv("DROIDBRIDGE_VSYNC_FRAME_PACING") != NULL ? getenv("DROIDBRIDGE_VSYNC_FRAME_PACING") : "<null>",
           getenv("DROIDBRIDGE_VSYNC_TARGET_FPS") != NULL ? getenv("DROIDBRIDGE_VSYNC_TARGET_FPS") : "<null>");
    fflush(stdout);

    if (db_native_glfw_enabled()) {
        /*
         * Apply to NativeGLFW's actual Mesa EGLDisplay/EGLContext. Merely
         * changing ANativeWindow's interval or sleeping in the frame pacer
         * does not synchronize Mesa presentation and can still tear.
         */
        db_native_glfw_apply_swap_interval(normalized, "glfwSwapInterval");
    } else if (droidbridge_environ->config_renderer == RENDERER_VK_ZINK ||
               droidbridge_environ->config_renderer == RENDERER_GL4ES) {
        br_swap_interval(normalized);
    }

    if (droidbridge_environ->config_renderer == RENDERER_VIRGL) {
        virglSwapInterval(normalized);
    }

    /*
     * Android Surface/ANativeWindow has its own swap interval gate. Apply it
     * for every renderer, not only the pure Vulkan path, because plugin EGL
     * providers such as MobileGlues can bypass the older bridge table path.
     */
    if (droidbridge_environ->droidbridgeWindow != NULL) {
        setNativeWindowSwapInterval(droidbridge_environ->droidbridgeWindow, normalized);
    }
}

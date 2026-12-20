// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifdef __ANDROID__
#include <EGL/egl.h>

namespace sf {
// SDL unbinds the window context on pause and rebinds it on resume. Borrow the
// same context on the same thread, only between event pumps. Never swap a
// destroyed Android window or create a second copy of the sculpt on the GPU.
class AndroidOffscreen {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface pixel = EGL_NO_SURFACE;
    bool attempted = false;
public:
    void remember() {
        if (eglGetCurrentContext() == EGL_NO_CONTEXT) return;
        const auto next = eglGetCurrentContext();
        if (context != next) {
            if (pixel != EGL_NO_SURFACE) eglDestroySurface(display, pixel);
            display = eglGetCurrentDisplay();
            context = next;
            pixel = EGL_NO_SURFACE;
            attempted = false;
        }
    }
    bool enter() {
        if (context == EGL_NO_CONTEXT || display == EGL_NO_DISPLAY) return false;
        if (!attempted) {
            attempted = true;
            EGLint id = 0, count = 0;
            if (!eglQueryContext(display, context, EGL_CONFIG_ID, &id)) return false;
            const EGLint select[] = {EGL_CONFIG_ID, id, EGL_NONE};
            const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
            EGLConfig config{};
            if (eglChooseConfig(display, select, &config, 1, &count) && count == 1)
                pixel = eglCreatePbufferSurface(display, config, size);
        }
        // On drivers without pbuffers this also tries a surfaceless EGL context.
        if (eglMakeCurrent(display, pixel, pixel, context) == EGL_TRUE) return true;
        // A display power transition can invalidate the old pbuffer while
        // leaving the context intact. Rebind before dispatching any command.
        if (pixel == EGL_NO_SURFACE) return false;
        eglDestroySurface(display, pixel);
        pixel = EGL_NO_SURFACE;
        if (eglMakeCurrent(display, pixel, pixel, context) == EGL_TRUE) return true;
        attempted = false;
        return false;
    }
    void leave() {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    ~AndroidOffscreen() {
        if (pixel != EGL_NO_SURFACE) eglDestroySurface(display, pixel);
    }
};
} // namespace sf
#endif

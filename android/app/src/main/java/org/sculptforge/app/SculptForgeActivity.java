// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.os.Build;
import android.os.Bundle;
import android.view.WindowInsets;
import android.content.Context;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.media.ImageReader;
import android.media.Image;
import android.graphics.PixelFormat;
import android.os.Handler;
import android.os.HandlerThread;
import org.libsdl.app.SDLSurface;
import android.app.KeyguardManager;

import org.libsdl.app.SDLActivity;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;

// SDL's activity runs the app (libmain.so's SDL_main, the same main() as on the desktop).
public class SculptForgeActivity extends SDLActivity {
    public String projectFilm(String id,int count,int seconds,int fps,boolean accepted,boolean archive) {
        return GalleryFilm.request(getApplicationContext(),id,count,seconds,fps,accepted,archive);
    }
    @Override
    protected String[] getLibraries() {
        return new String[] {"SDL3", "main"};
    }

    // The on-screen keyboard's height in the window's pixels, 0 while it is hidden (src/app/SoftKeyboard.cpp reads it so a
    // screen can keep its text field above it).
    private static volatile int keyboardHeight = 0;

    public static int keyboardHeight() {
        return keyboardHeight;
    }

    // A locked device may never attach the activity's SurfaceView. Use a
    // private producer/consumer for this app's initial EGL window only.
    // Nothing is read from the Android display. Drop all swap buffers.
    private static final class BridgeSurface extends SDLSurface {
        private HandlerThread drain;
        private ImageReader reader;
        private volatile Surface bootstrap;

        BridgeSurface(Context context) { super(context); }

        void startPrivateWindow() {
            if (mIsSurfaceReady || bootstrap != null || getHolder().getSurface().isValid()) return;
            try {
                reader = ImageReader.newInstance(640, 800, PixelFormat.RGBA_8888, 3);
                drain = new HandlerThread("sf-window-drain");
                drain.start();
                reader.setOnImageAvailableListener(source -> {
                    try (Image ignored = source.acquireLatestImage()) {
                        // Releasing each buffer prevents the EGL producer from blocking.
                    } catch (IllegalStateException closed) { /* retiring the window */ }
                }, new Handler(drain.getLooper()));
                bootstrap = reader.getSurface();
            } catch (RuntimeException unavailable) {
                releaseWindow();
                return;
            }
            super.surfaceCreated(getHolder());
            super.surfaceChanged(getHolder(), PixelFormat.RGBA_8888, 640, 800);
        }

        void releaseWindow() {
            bootstrap = null;
            if (reader != null) {
                reader.setOnImageAvailableListener(null, null);
                reader.close();
                reader = null;
            }
            if (drain != null) {
                drain.quitSafely();
                drain = null;
            }
        }

        @Override protected Surface getNativeSurface() {
            Surface initial = bootstrap;
            return initial != null ? initial : super.getNativeSurface();
        }

        // A transient lock-screen layout can create and immediately destroy a
        // real holder. Do not tear down a valid EGL producer for that layout.
        @Override public void surfaceCreated(SurfaceHolder holder) {
            if (bootstrap == null) super.surfaceCreated(holder);
        }

        @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            if (bootstrap == null) super.surfaceChanged(holder, format, width, height);
            else attachVisibleWindow();
        }

        @Override public void surfaceDestroyed(SurfaceHolder holder) {
            if (bootstrap == null) super.surfaceDestroyed(holder);
        }

        void attachVisibleWindow() {
            SurfaceHolder holder = getHolder();
            if (bootstrap == null || !hasWindowFocus() || !holder.getSurface().isValid()
                    || getContext().getSystemService(KeyguardManager.class).isKeyguardLocked()) return;
            int w = holder.getSurfaceFrame().width(), h = holder.getSurfaceFrame().height();
            if (w <= 0 || h <= 0) return;
            super.surfaceDestroyed(holder);
            releaseWindow();
            super.surfaceCreated(holder);
            super.surfaceChanged(holder, PixelFormat.RGBA_8888, w, h);
        }
    }

    private BridgeSurface privateWindow;

    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused && privateWindow != null) privateWindow.attachVisibleWindow();
    }

    @Override protected SDLSurface createSDLSurface(Context context) {
        if (Build.VERSION.SDK_INT >= 34 && getSystemService(KeyguardManager.class).isKeyguardLocked()
                && getPackageManager().resolveContentProvider(getPackageName() + ".adbbridge", 0) != null) {
            privateWindow = new BridgeSurface(context);
            return privateWindow;
        }
        return super.createSDLSurface(context);
    }

    @Override protected void onResume() {
        super.onResume();
        if (privateWindow != null && mSurface == privateWindow && mSDLThread == null
                && getSystemService(KeyguardManager.class).isKeyguardLocked())
            privateWindow.startPrivateWindow();
    }

    @Override protected void onDestroy() {
        try { super.onDestroy(); }
        finally { if (privateWindow != null) privateWindow.releaseWindow(); }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        keyboardHeight = 0;
        if (Build.VERSION.SDK_INT < 30) return; // (older: only Android's own panning keeps the field in view)
        // On the window's root view: SDL takes its surface's insets listener back at every resume.
        getWindow().getDecorView().setOnApplyWindowInsetsListener((v, insets) -> {
            keyboardHeight = insets.isVisible(WindowInsets.Type.ime()) ? insets.getInsets(WindowInsets.Type.ime()).bottom : 0;
            return v.onApplyWindowInsets(insets);
        });
    }

    // The update check's one request (src/app/AndroidHttp.cpp calls it): an https GET of the website's latest.json
    // or its GitHub copy, nothing else. No redirects, no cookies, no query, the same fixed user agent as the desktop
    // app (Android's own would name the phone). The system's TLS and certificate store check the server. Returns
    // "<status>\n<error>\n<body>": status 0 when the request never got an answer.
    public static String updateFeedGet(String url, int timeoutMs) {
        HttpURLConnection c = null;
        try {
            URL u = new URL(url);
            final String host = u.getHost();
            if (!"https".equals(u.getProtocol()) || u.getPort() != -1 || u.getQuery() != null || u.getUserInfo() != null
                    || !("sculptforge.app".equals(host) || "islandmed.github.io".equals(host)))
                return "0\nrefused: not the update feed\n";
            c = (HttpURLConnection) u.openConnection();
            c.setRequestMethod("GET");
            c.setInstanceFollowRedirects(false);
            c.setUseCaches(false);
            c.setConnectTimeout(timeoutMs);
            c.setReadTimeout(timeoutMs);
            c.setRequestProperty("User-Agent", "SculptForge/0.1");
            c.setRequestProperty("Accept", "application/json");
            final int status = c.getResponseCode();
            if (status != 200) return status + "\n\n";
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            try (InputStream in = c.getInputStream()) {
                byte[] buf = new byte[8192];
                int n;
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                    if (out.size() > 1024 * 1024) return "0\nthe answer is too long\n"; // (latest.json is a few KB)
                }
            }
            return status + "\n\n" + new String(out.toByteArray(), StandardCharsets.UTF_8);
        } catch (Exception e) {
            return "0\n" + String.valueOf(e.getMessage()).replace('\n', ' ') + "\n";
        } finally {
            if (c != null) c.disconnect();
        }
    }
}

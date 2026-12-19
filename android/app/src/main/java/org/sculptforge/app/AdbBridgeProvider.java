// SculptForge - open source digital sculpting
// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.os.SystemClock;
import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONObject;
import org.json.JSONException;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.OutputStream;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.atomic.AtomicBoolean;

// Optional sideload-only transport for an authorized ADB shell. This is NOT a new
// command executor: every byte goes through the existing AI Live listener,
// with its pairing, policy, confirmations, undo, audit and disconnect controls.
public final class AdbBridgeProvider extends ContentProvider {
    private static final int SHELL_UID = 2000;
    private static final int MAX_REQUEST = 64 * 1024;
    private static final int MAX_REPLY = 64 * 1024 * 1024;
    private static final int MAX_IMAGE_REPLY = 12 * 1024 * 1024;
    private static final int POLL_CHUNK = 6144;
    private static final int SOCKET_TICK_MS = 250;
    private static final long REPLY_TIMEOUT_MS = 65000;
    private Session session;

    private static void requireShell() {
        // Manifest DUMP is defense in depth. Other apps (even with DUMP) and
        // root/system callers are not accepted by this entry point.
        if (Binder.getCallingUid() != SHELL_UID) {
            throw new SecurityException("SculptForge ADB bridge: shell UID required");
        }
    }

    private static Bundle result(String status, String detail) {
        Bundle b = new Bundle();
        b.putString("status", status);
        if (detail != null) b.putString("detail", detail);
        return b;
    }

    private static final class Session {
        final LocalSocket socket;
        final BufferedInputStream input;
        final OutputStream output;
        final AtomicBoolean reading = new AtomicBoolean(false);
        final ArrayBlockingQueue<byte[]> pending = new ArrayBlockingQueue<>(1);
        final Thread writer;
        volatile boolean closed;

        Session(LocalSocket socket) throws IOException {
            this.socket = socket;
            input = new BufferedInputStream(socket.getInputStream(), 8192);
            output = socket.getOutputStream();
            writer = new Thread(() -> {
                try {
                    while (!closed) {
                        byte[] next = pending.take();
                        output.write(next);
                        output.flush();
                    }
                } catch (IOException | InterruptedException e) {
                    close();
                }
            }, "sf-adb-write");
            writer.setDaemon(true);
            writer.start();
        }

        void close() {
            closed = true;
            pending.clear();
            writer.interrupt();
            try { socket.close(); } catch (IOException ignored) {}
        }
    }

    @Override public boolean onCreate() { return true; }

    @Override public synchronized Bundle call(String method, String arg, Bundle extras) {
        requireShell();
        if ("status".equals(method)) {
            return result(session != null && !session.closed ? "open" : "closed", null);
        }
        if ("close".equals(method)) {
            if (session != null) session.close();
            session = null;
            return result("closed", null);
        }
        if ("open".equals(method)) {
            if (session != null && !session.closed) return result("error", "session already open");
            if (session != null) session.close();
            session = null;
            // Matches src/link/AiLink.cpp and Android's TMPDIR in main.cpp.
            File endpoint = new File(getContext().getCacheDir(),
                    "sculptforge-" + Process.myUid() + "/ai-live.sock");
            LocalSocket socket = new LocalSocket();
            try {
                socket.connect(new LocalSocketAddress(endpoint.getAbsolutePath(),
                        LocalSocketAddress.Namespace.FILESYSTEM));
                socket.setSoTimeout(SOCKET_TICK_MS);
                session = new Session(socket);
                return result("open", null);
            } catch (IOException e) {
                try { socket.close(); } catch (IOException ignored) {}
                return result("error", "Live control is not listening: " + e.getMessage());
            }
        }
        Session s = session;
        if (s == null || s.closed) return result("error", "open a session first");
        if ("send".equals(method)) {
            if (arg == null || arg.length() > ((MAX_REQUEST + 2) / 3) * 4)
                return result("error", "request missing or too large");
            final byte[] request;
            try { request = Base64.decode(arg, Base64.DEFAULT); }
            catch (IllegalArgumentException e) { return result("error", "invalid base64"); }
            if (request.length == 0 || request.length > MAX_REQUEST)
                return result("error", "invalid request size");
            // Only one newline-delimited protocol message per send.
            for (byte b : request) if (b == 10 || b == 13 || b == 0)
                return result("error", "expected one JSON line without CR/LF/NUL");
            byte[] framed = java.util.Arrays.copyOf(request, request.length + 1);
            framed[framed.length - 1] = 10;
            return s.pending.offer(framed) ? result("queued", null)
                    : result("busy", "write queue full; request not accepted");
        }
        if ("poll".equals(method)) {
            if (!s.reading.compareAndSet(false, true)) return result("busy", "reader active");
            try {
                byte[] data = new byte[POLL_CHUNK];
                int n = s.input.read(data);
                if (n < 0) { s.close(); return result("eof", null); }
                Bundle b = result("data", null);
                b.putString("data", Base64.encodeToString(data, 0, n, Base64.NO_WRAP));
                return b;
            } catch (SocketTimeoutException e) {
                return result("waiting", null);
            } catch (IOException e) {
                s.close();
                return result("error", e.getMessage());
            } finally {
                s.reading.set(false);
            }
        }
        return result("error", "unknown method");
    }

    // Streams exactly one reply line (including LF), without Binder's small
    // transaction limit. Useful for base64 viewport images and turntables.
    @Override public synchronized ParcelFileDescriptor openFile(Uri uri, String mode)
            throws FileNotFoundException {
        requireShell();
        final boolean imageOnly = "/image".equals(uri.getPath());
        if (!"r".equals(mode) || (!"/reply".equals(uri.getPath()) && !imageOnly))
            throw new FileNotFoundException("expected /reply or /image in read-only mode");
        Session s = session;
        if (s == null || s.closed || !s.reading.compareAndSet(false, true))
            throw new FileNotFoundException("no open session or reader already active");
        final ParcelFileDescriptor[] pipe;
        try { pipe = ParcelFileDescriptor.createReliablePipe(); }
        catch (IOException e) {
            s.reading.set(false);
            throw new FileNotFoundException(e.getMessage());
        }
        Thread reader = new Thread(() -> {
            ParcelFileDescriptor write = pipe[1];
            boolean completeLine = false;
            try {
                OutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(write);
                ByteArrayOutputStream json = imageOnly ? new ByteArrayOutputStream() : null;
                byte[] buffer = new byte[8192];
                int n = 0;
                long total = 0;
                long deadline = SystemClock.elapsedRealtime() + REPLY_TIMEOUT_MS;
                while (!s.closed) {
                    if (SystemClock.elapsedRealtime() >= deadline)
                        throw new IOException("reply timeout; check scene before retrying");
                    int b;
                    try { b = s.input.read(); }
                    catch (SocketTimeoutException e) { continue; }
                    if (b < 0) throw new IOException("connection closed before reply");
                    if (++total > (imageOnly ? MAX_IMAGE_REPLY : MAX_REPLY) + 1L) throw new IOException("reply too large");
                    buffer[n++] = (byte) b;
                    if (n == buffer.length || b == 10) {
                        if (imageOnly) json.write(buffer, 0, n);
                        else out.write(buffer, 0, n);
                        n = 0;
                    }
                    if (b == 10) {
                        completeLine = true;
                        if (imageOnly) out.write(pngFromReply(json.toByteArray()));
                        out.close();
                        return;
                    }
                }
                throw new IOException("session closed");
            } catch (IOException e) {
                // A partially consumed line cannot be retried safely. A complete
                // non-image error reply, however, need not tear down pairing.
                if (!completeLine) s.close();
                try { write.closeWithError(String.valueOf(e.getMessage())); }
                catch (IOException ignored) {}
            } finally {
                s.reading.set(false);
            }
        }, "sf-adb-reply");
        reader.setDaemon(true);
        reader.start();
        return pipe[0];
    }

    // The phone's MCP can retrieve a real PNG rather than a large JSON/base64
    // blob. Only an existing MCP image response is accepted, never a file path.
    private static byte[] pngFromReply(byte[] json) throws IOException {
        try {
            JSONObject reply = new JSONObject(new String(json, StandardCharsets.UTF_8));
            JSONObject result = reply.optJSONObject("result");
            if (result == null) throw new IOException("not a successful tool result");
            JSONArray content = result.optJSONArray("content");
            if (content == null || result.optBoolean("isError", false)) {
                throw new IOException("tool returned an error or no image");
            }
            for (int i = 0; i < content.length(); ++i) {
                JSONObject item = content.optJSONObject(i);
                if (item == null || !"image".equals(item.optString("type")) ||
                        !"image/png".equals(item.optString("mimeType"))) continue;
                byte[] png = Base64.decode(item.getString("data"), Base64.DEFAULT);
                if (png.length < 8 || (png[0] & 255) != 137 || png[1] != 80 ||
                        png[2] != 78 || png[3] != 71) throw new IOException("invalid PNG reply");
                return png;
            }
            throw new IOException("reply has no PNG image");
        } catch (JSONException | IllegalArgumentException e) {
            throw new IOException("invalid MCP image reply", e);
        }
    }

    @Override public String getType(Uri uri) { return null; }
    @Override public Cursor query(Uri u, String[] p, String s, String[] a, String sort) {
        throw new UnsupportedOperationException();
    }
    @Override public Uri insert(Uri u, ContentValues v) { throw new UnsupportedOperationException(); }
    @Override public int update(Uri u, ContentValues v, String s, String[] a) {
        throw new UnsupportedOperationException();
    }
    @Override public int delete(Uri u, String s, String[] a) { throw new UnsupportedOperationException(); }
}

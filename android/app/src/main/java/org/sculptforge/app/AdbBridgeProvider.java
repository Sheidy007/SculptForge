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
import android.util.Base64;

import org.json.JSONArray;
import org.json.JSONObject;
import org.json.JSONException;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.TimeUnit;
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
    private static final long REPLY_TIMEOUT_MS = 120000;
    private static final long MAX_UPLOAD = 32L * 1024 * 1024;
    private static final int MAX_UPLOADS = 8;
    private Session session;
    // The manifest provider and service live in the same application process.
    private static volatile AdbBridgeProvider instance;

    static Bundle projectCall(String method, String arg, String key) {
        if (!("status".equals(method) || "open".equals(method) || "exchange".equals(method)
                || "poll".equals(method) || "recover".equals(method)))
            throw new SecurityException("Unsupported project call");
        AdbBridgeProvider bridge = instance;
        if (bridge == null) return result("unavailable", null);
        Bundle options = new Bundle();
        options.putBoolean("bulk", true);
        if (key != null) options.putString("requestKey", key);
        return bridge.dispatch(method, arg, options);
    }
    private boolean uploading;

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
        final Thread writer, reader;
        final ArrayBlockingQueue<byte[]> replies = new ArrayBlockingQueue<>(2);
        byte[] currentReply;
        int offset;
        volatile boolean closed, outstanding;
        volatile String requestKey;
        volatile String imageInfo = "";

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
            reader = new Thread(() -> {
                try {
                    // A single blocking socket reader. Android may report EAGAIN
                    // as IOException, rather than SocketTimeoutException.
                    // Never use SO_RCVTIMEO as a protocol polling mechanism.
                    ByteArrayOutputStream line = new ByteArrayOutputStream();
                    byte[] buf = new byte[16384];
                    while (!closed) {
                        int n = input.read(buf);
                        if (n < 0) break;
                        int start = 0;
                        for (int i = 0; i < n; ++i) {
                            if (buf[i] != 10) continue;
                            if ((long) line.size() + i - start + 1 > MAX_REPLY + 1L)
                                throw new IOException("reply too large");
                            line.write(buf, start, i - start + 1);
                            replies.put(line.toByteArray());
                            line.reset();
                            start = i + 1;
                        }
                        if ((long) line.size() + n - start > MAX_REPLY)
                            throw new IOException("reply too large");
                        line.write(buf, start, n - start);
                    }
                } catch (IOException | InterruptedException ignored) {
                } finally { close(); }
            }, "sf-adb-read");
            writer.setDaemon(true);
            reader.setDaemon(true);
            writer.start();
            reader.start();
        }

        byte[] awaitReply(long timeout) throws InterruptedException {
            if (currentReply == null) {
                currentReply = replies.poll(timeout, TimeUnit.MILLISECONDS);
                offset = 0;
            }
            return currentReply;
        }

        void consumed() { currentReply = null; offset = 0; requestKey = null; outstanding = false; }

        void close() {
            closed = true;
            pending.clear();
            writer.interrupt();
            reader.interrupt();
            try { socket.close(); } catch (IOException ignored) {}
        }
    }

    private File liveEndpoint() {
        return new File(getContext().getFilesDir(), "sculptforge/ai-live.sock");
    }

    @Override public boolean onCreate() {
        // This provider runs in the SDL process and is created before the Activity.
        // After a system kill the old filesystem socket can survive its listener.
        // Never probe by connecting, which would generate a spurious AI session.
        String path = liveEndpoint().getAbsolutePath();
        try {
            if (android.system.OsConstants.S_ISSOCK(android.system.Os.lstat(path).st_mode))
                android.system.Os.remove(path);
        } catch (android.system.ErrnoException e) {
            if (e.errno != android.system.OsConstants.ENOENT)
                android.util.Log.w("SculptForge", "Cannot clear stale AI socket", e);
        }
        instance = this;
        return true;
    }

    @Override public Bundle call(String method, String arg, Bundle extras) {
        requireShell();
        return dispatch(method, arg, extras);
    }

    private synchronized Bundle dispatch(String method, String arg, Bundle extras) {
        if ("model_path".equals(method) || "remove_model".equals(method)) {
            if (!validModelName(arg)) return result("error", "invalid GLB name");
            if (uploading) return result("busy", "upload in progress");
            File f = new File(inbox(), arg);
            if (!f.isFile()) return result("error", "GLB not found");
            if ("remove_model".equals(method)) return f.delete() ? result("cleared", null) : result("error", "cannot remove GLB");
            return result("ready", f.getAbsolutePath());
        }
        if ("image_path".equals(method)) {
            if (!validImageName(arg)) return result("error", "invalid image name");
            File f = new File(inbox(), arg);
            if (uploading) return result("busy", "upload in progress");
            if (!f.isFile()) return result("error", "image not found");
            return result("ready", f.getAbsolutePath());
        }
        if ("clear_images".equals(method)) {
            if (uploading) return result("busy", "upload in progress");
            File[] files = inbox().listFiles();
            if (files != null) for (File f : files) {
                if (validImageName(f.getName()) && f.isFile() && !f.delete())
                    return result("error", "cannot remove " + f.getName());
            }
            return result("cleared", null);
        }
        if ("status".equals(method)) {
            Bundle status = result(session != null && !session.closed ? "open" : "closed", null);
            status.putInt("sculptProtocol", 1);
            status.putBoolean("listenerPresent", liveEndpoint().exists());
            status.putBoolean("sessionBound", SculptSessionService.attached);
            status.putBoolean("interactive", getContext().getSystemService(android.os.PowerManager.class).isInteractive());
            status.putBoolean("pending", session != null && !session.closed &&
                    (session.outstanding || session.reading.get() || !session.replies.isEmpty()));
            return status;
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
            File endpoint = liveEndpoint();
            LocalSocket socket = new LocalSocket();
            try {
                socket.connect(new LocalSocketAddress(endpoint.getAbsolutePath(),
                        LocalSocketAddress.Namespace.FILESYSTEM));
                socket.setSoTimeout(0);
                session = new Session(socket);
                return result("open", null);
            } catch (IOException e) {
                try { socket.close(); } catch (IOException ignored) {}
                return result("error", "Live control is not listening: " + e.getMessage());
            }
        }
        Session s = session;
        if (s == null || s.closed) return result("error", "open a session first");
        if ("last_image_info".equals(method)) return result("ok", s.imageInfo);
        // Direct Binder clients have no shell stdout limit. Keep legacy poll sizes unchanged.
        int chunk = extras != null && extras.getBoolean("bulk") ? 96 * 1024 : POLL_CHUNK;
        if ("send".equals(method) || "exchange".equals(method)) {
            if (s.outstanding || s.reading.get() || s.currentReply != null || !s.replies.isEmpty())
                return result("busy", "consume outstanding reply first; request not accepted");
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
            if (!s.pending.offer(framed)) return result("busy", "write queue full; request not accepted");
            s.requestKey = extras == null ? null : extras.getString("requestKey");
            s.outstanding = true;
            s.imageInfo = "";
            if ("exchange".equals(method)) return pollReply(s, 1500, chunk);
            return result("queued", null);
        }
        if ("poll".equals(method) || "recover".equals(method)) {
            // Recover only our own incomplete exchange. Rewind a partial line, never the edit.
            String key = extras == null ? null : extras.getString("requestKey");
            if (key != null && !key.equals(s.requestKey)) return result("mismatch", null);
            if ("recover".equals(method)) {
                if (key == null || s.reading.get()) return result("busy", null);
                s.offset = 0;
            }
            return pollReply(s, 250, chunk);
        }
        return result("error", "unknown method");
    }

    // A timeout is a normal pending result, never a reason to close the session.
    private static Bundle pollReply(Session s, long timeout, int chunk) {
        if (!s.reading.compareAndSet(false, true)) return result("busy", "reader active");
        try {
            byte[] line = s.awaitReply(timeout);
            if (line == null) return result(s.closed ? "eof" : "waiting", null);
            int n = Math.min(chunk, line.length - s.offset);
            Bundle b = result("data", null);
            b.putString("data", Base64.encodeToString(line, s.offset, n, Base64.NO_WRAP));
            s.offset += n;
            b.putBoolean("complete", s.offset == line.length);
            if (s.offset == line.length) s.consumed();
            return b;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return result("waiting", "interrupted; do not resend");
        } finally { s.reading.set(false); }
    }

    // Streams exactly one reply line (including LF), without Binder's small
    // transaction limit. Useful for base64 viewport images and turntables.
    @Override public synchronized ParcelFileDescriptor openFile(Uri uri, String mode)
            throws FileNotFoundException {
        requireShell();
        if ("w".equals(mode) && uri.getPathSegments().size() == 2 &&
                "input".equals(uri.getPathSegments().get(0))) {
            return openImageUpload(uri.getPathSegments().get(1));
        }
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
            try {
                byte[] line = s.awaitReply(REPLY_TIMEOUT_MS);
                if (line == null) throw new IOException("reply pending; poll again, do not resend");
                if (imageOnly && s.offset != 0) throw new IOException("image reply already partially read");
                if (imageOnly && line.length > MAX_IMAGE_REPLY) throw new IOException("image reply too large");
                // Preserve the complete reply if the consumer goes away. A
                // later read retrieves the result, not a repeated sculpt edit.
                byte[] png = imageOnly ? pngFromReply(line, s) : null;
                OutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(write);
                if (imageOnly) out.write(png);
                else out.write(line, s.offset, line.length - s.offset);
                out.close();
                s.consumed();
            } catch (IOException | InterruptedException e) {
                try { write.closeWithError(String.valueOf(e.getMessage())); }
                catch (IOException ignored) {}
            } finally { s.reading.set(false); }
        }, "sf-adb-reply");
        reader.setDaemon(true);
        reader.start();
        return pipe[0];
    }

    // The phone's MCP can retrieve a real PNG rather than a large JSON/base64
    // blob. Only an existing MCP image response is accepted, never a file path.
    private static byte[] pngFromReply(byte[] json, Session s) throws IOException {
        try {
            JSONObject reply = new JSONObject(new String(json, StandardCharsets.UTF_8));
            JSONObject result = reply.optJSONObject("result");
            if (result == null) throw new IOException("not a successful tool result");
            JSONArray content = result.optJSONArray("content");
            if (content == null || result.optBoolean("isError", false)) {
                throw new IOException("tool returned an error or no image");
            }
            StringBuilder info = new StringBuilder();
            for (int i = 0; i < content.length(); ++i) {
                JSONObject item = content.optJSONObject(i);
                if (item != null && "text".equals(item.optString("type"))) {
                    if (info.length() > 0) info.append('\n');
                    info.append(item.optString("text"));
                    if (info.length() > 8192) { info.setLength(8192); break; }
                }
            }
            for (int i = 0; i < content.length(); ++i) {
                JSONObject item = content.optJSONObject(i);
                if (item == null || !"image".equals(item.optString("type")) ||
                        !"image/png".equals(item.optString("mimeType"))) continue;
                byte[] png = Base64.decode(item.getString("data"), Base64.DEFAULT);
                if (png.length < 8 || (png[0] & 255) != 137 || png[1] != 80 ||
                        png[2] != 78 || png[3] != 71) throw new IOException("invalid PNG reply");
                s.imageInfo = info.toString();
                return png;
            }
            throw new IOException("reply has no PNG image");
        } catch (JSONException | IllegalArgumentException e) {
            throw new IOException("invalid MCP image reply", e);
        }
    }

    // Shell-only bounded staging for generated reference PNG/JPEG files.
    // This only copies bytes into the app's private cache; the existing
    // reference_add / texture_project policy still governs opening the image.
    private File inbox() { return new File(getContext().getCacheDir(), "adb-reference-inbox"); }

    private static boolean validModelName(String name) {
        return name != null && name.matches("[A-Za-z0-9][A-Za-z0-9_-]{0,63}[.]glb");
    }

    private static boolean validImageName(String name) {
        return name != null && name.matches("[A-Za-z0-9][A-Za-z0-9_-]{0,63}\\.(png|jpg|jpeg)");
    }

    private ParcelFileDescriptor openImageUpload(String name) throws FileNotFoundException {
        final boolean model = validModelName(name);
        if (!model && !validImageName(name)) throw new FileNotFoundException("invalid input name");
        if (uploading) throw new FileNotFoundException("another image upload is in progress");
        File dir = inbox();
        if (!dir.isDirectory() && !dir.mkdirs()) throw new FileNotFoundException("cannot create inbox");
        File[] files = dir.listFiles();
        if (files == null) throw new FileNotFoundException("cannot list inbox");
        int count = 0;
        for (File f : files) if (model ? validModelName(f.getName()) : validImageName(f.getName())) ++count;
        File dest = new File(dir, name);
        if (count >= (model ? 2 : MAX_UPLOADS) || dest.exists()) throw new FileNotFoundException("inbox full or name exists");
        final ParcelFileDescriptor[] pipe;
        try { pipe = ParcelFileDescriptor.createReliablePipe(); }
        catch (IOException e) { throw new FileNotFoundException(e.getMessage()); }
        uploading = true;
        Thread worker = new Thread(() -> {
            File temp = null;
            try {
                temp = File.createTempFile("incoming-", ".part", dir);
                try (InputStream in = new ParcelFileDescriptor.AutoCloseInputStream(pipe[0]);
                     FileOutputStream out = new FileOutputStream(temp)) {
                    byte[] buf = new byte[16384];
                    long total = 0;
                    int n;
                    while ((n = in.read(buf)) != -1) {
                        total += n;
                        if (total > (model ? MAX_UPLOAD * 4 : MAX_UPLOAD)) throw new IOException("upload too large");
                        out.write(buf, 0, n);
                    }
                    pipe[0].checkError();
                    if (total == 0) throw new IOException("empty image");
                }
                if (model) {
                    try (java.io.RandomAccessFile file = new java.io.RandomAccessFile(temp, "r")) {
                        if (file.readInt() != 0x676c5446 || Integer.reverseBytes(file.readInt()) != 2 ||
                            Integer.reverseBytes(file.readInt()) != file.length()) throw new IOException("invalid GLB header");
                    }
                }
                if (dest.exists() || !temp.renameTo(dest)) throw new IOException("cannot commit upload");
            } catch (IOException e) {
                try { pipe[0].closeWithError(String.valueOf(e.getMessage())); } catch (IOException ignored) {}
            } finally {
                if (temp != null) temp.delete();
                synchronized (AdbBridgeProvider.this) { uploading = false; }
            }
        }, "sf-adb-image-upload");
        worker.setDaemon(true);
        worker.start();
        return pipe[1];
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

// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

/**
 * Bound lifetime only. Android can account for the active MCP foreground
 * service's dependency on this process while the SDL Activity is paused.
 * This binder has no project API. The DUMP/shell-only provider still owns
 * every command, session check and reply.
 */
public final class SculptSessionService extends Service {
    private final Binder token = new Binder();
    static volatile boolean attached;

    @Override public IBinder onBind(Intent intent) {
        if (!"org.sculptforge.app.SCULPT_SESSION".equals(intent.getAction())) return null;
        attached = true;
        return token;
    }
    @Override public boolean onUnbind(Intent intent) {
        attached = false;
        return false;
    }
    @Override public int onStartCommand(Intent intent, int flags, int id) {
        stopSelfResult(id);
        return START_NOT_STICKY;
    }
    @Override public void onDestroy() {
        attached = false;
        super.onDestroy();
    }
}

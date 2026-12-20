// SPDX-License-Identifier: GPL-3.0-or-later
package org.sculptforge.app;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

import android.content.pm.PackageManager;
import android.os.Parcel;
import android.os.RemoteException;

/** Session lifetime plus a project-only channel for the signed companion. */
public final class SculptSessionService extends Service {
    private static final String CLIENT = "dev.local.mcpagent";
    private static final String API = "org.sculptforge.app.Project.v1";
    private static final byte[] SIGNER = android.util.Base64.decode("xupVAiFtLiOTRFV0alSDoJdmeb+8ghqRaTZb+54YX30=", 0);

    private void checkClient() {
        PackageManager pm = getPackageManager();
        int uid = Binder.getCallingUid();
        String[] names = pm.getPackagesForUid(uid);
        if (!android.os.Process.myUserHandle().equals(android.os.UserHandle.getUserHandleForUid(uid))
                || names == null || names.length != 1 || !CLIENT.equals(names[0])
                || !pm.hasSigningCertificate(CLIENT, SIGNER, PackageManager.CERT_INPUT_SHA256))
            throw new SecurityException("Untrusted project client");
    }

    private final Binder token = new Binder() {
        { attachInterface(null, API); }
        @Override protected boolean onTransact(int code, Parcel in, Parcel out, int flags)
                throws RemoteException {
            if (code != IBinder.FIRST_CALL_TRANSACTION) return super.onTransact(code, in, out, flags);
            if (!attached || out == null || (flags & IBinder.FLAG_ONEWAY) != 0)
                throw new SecurityException("Inactive project channel");
            in.enforceInterface(API);
            checkClient();
            String method = in.readString(), arg = in.readString(), key = in.readString();
            if (in.dataAvail() != 0 || (key != null && key.length() > 256))
                throw new IllegalArgumentException("Invalid project request");
            android.os.Bundle result = AdbBridgeProvider.projectCall(method, arg, key);
            out.writeNoException();
            out.writeBundle(result);
            return true;
        }
    };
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

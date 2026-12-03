package org.projecthailstone.hailstone;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.util.Log;

public class AndroidUpdateReceiver extends BroadcastReceiver {
    private static final String TAG = "HailstoneUpdater";
    static final String ACTION_INSTALL_RESULT = "org.projecthailstone.hailstone.ACTION_SELF_UPDATE_INSTALL_RESULT";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (context == null || intent == null) {
            return;
        }
        String action = intent.getAction();
        if (Intent.ACTION_MY_PACKAGE_REPLACED.equals(action)) {
            Log.i(TAG, "MY_PACKAGE_REPLACED received; cleaning update cache.");
            AndroidSelfUpdater.cleanupUpdateCache(context);
            if (AndroidSelfUpdater.consumePendingRelaunch(context)) {
                try {
                    Intent launch = new Intent(context, MainActivity.class);
                    launch.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
                    context.startActivity(launch);
                    Log.i(TAG, "Relaunched MainActivity after self-update.");
                } catch (RuntimeException e) {
                    // Android 17 Background Activity Launch (BAL) may block background starts;
                    // fail cleanly without crashing so the user can tap the app icon.
                    Log.w(TAG, "Auto-relaunch blocked by Android BAL policy: " + e.getMessage());
                }
            }
            return;
        }

        if (!ACTION_INSTALL_RESULT.equals(action)) {
            return;
        }

        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        String message = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
        Log.i(TAG, "PackageInstaller result status=" + status + " message=" + message);

        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            Intent confirmIntent = intent.getParcelableExtra(Intent.EXTRA_INTENT, Intent.class);
            if (confirmIntent != null) {
                confirmIntent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                try {
                    context.startActivity(confirmIntent);
                    AndroidSelfUpdater.notifyNativeInstallResult(status, "Confirm update prompt...");
                } catch (RuntimeException e) {
                    Log.w(TAG, "Failed to launch installer confirmation intent", e);
                    AndroidSelfUpdater.setPendingRelaunch(context, false);
                    AndroidSelfUpdater.notifyNativeInstallResult(PackageInstaller.STATUS_FAILURE,
                            "Unable to open Android installer prompt: " + e.getMessage());
                }
            } else {
                AndroidSelfUpdater.setPendingRelaunch(context, false);
                AndroidSelfUpdater.notifyNativeInstallResult(PackageInstaller.STATUS_FAILURE,
                        "Installer requested confirmation without an intent.");
            }
            return;
        }

        if (status == PackageInstaller.STATUS_SUCCESS) {
            AndroidSelfUpdater.cleanupUpdateCache(context);
            AndroidSelfUpdater.notifyNativeInstallResult(status, "Update installed.");
            return;
        }

        AndroidSelfUpdater.setPendingRelaunch(context, false);
        AndroidSelfUpdater.cleanupUpdateCache(context);
        AndroidSelfUpdater.notifyNativeInstallResult(status,
                (message != null && !message.isEmpty()) ? message : ("Install failed (status " + status + ")"));
    }
}

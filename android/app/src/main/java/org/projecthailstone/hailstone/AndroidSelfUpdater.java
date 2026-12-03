package org.projecthailstone.hailstone;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.os.Build;
import android.provider.Settings;
import android.util.Log;

import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class AndroidSelfUpdater {
    private static final String TAG = "HailstoneUpdater";
    private static final String PREFS_NAME = "hailstone_self_updater";
    static final String PREF_PENDING_RELAUNCH = "pending_self_update_relaunch";

    public static final int RESULT_STARTED = 0;
    public static final int RESULT_AWAITING_PERMISSION = 1;
    public static final int RESULT_ERROR = -1;

    public static final int NATIVE_STATUS_PERMISSION_DENIED = -100;

    private static final ExecutorService sExecutor = Executors.newSingleThreadExecutor();
    private static volatile String sPendingApkPath = null;

    private AndroidSelfUpdater() {}

    public static native void nativeOnSelfUpdateInstallResult(int status, String message);

    static void notifyNativeInstallResult(int status, String message) {
        try {
            nativeOnSelfUpdateInstallResult(status, message != null ? message : "");
        } catch (UnsatisfiedLinkError e) {
            Log.w(TAG, "nativeOnSelfUpdateInstallResult unavailable: " + e.getMessage());
        }
    }

    public static long getInstalledVersionCode(Context context) {
        if (context == null) return 0;
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            return info.getLongVersionCode();
        } catch (PackageManager.NameNotFoundException e) {
            return 0;
        }
    }

    public static String getInstalledVersionName(Context context) {
        if (context == null) return "";
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            return info.versionName != null ? info.versionName : "";
        } catch (PackageManager.NameNotFoundException e) {
            return "";
        }
    }

    public static String getDefaultUpdateRepo() {
        return BuildConfig.ANDROID_UPDATE_REPO;
    }

    public static String getUpdateCacheDir(Context context) {
        if (context == null) return "";
        File dir = new File(context.getCacheDir(), "apk-update");
        if (!dir.exists()) {
            //noinspection ResultOfMethodCallIgnored
            dir.mkdirs();
        }
        return dir.getAbsolutePath();
    }

    public static void cleanupUpdateCache(Context context) {
        if (context == null) return;
        File dir = new File(context.getCacheDir(), "apk-update");
        if (!dir.isDirectory()) return;
        File[] files = dir.listFiles();
        if (files == null) return;
        for (File f : files) {
            if (f.isFile()) {
                //noinspection ResultOfMethodCallIgnored
                f.delete();
            }
        }
    }

    public static boolean canRequestPackageInstalls(Context context) {
        if (context == null) return false;
        return context.getPackageManager().canRequestPackageInstalls();
    }

    static void setPendingRelaunch(Context context, boolean pending) {
        if (context == null) return;
        SharedPreferences prefs = context.getApplicationContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        prefs.edit().putBoolean(PREF_PENDING_RELAUNCH, pending).apply();
    }

    static boolean consumePendingRelaunch(Context context) {
        if (context == null) return false;
        SharedPreferences prefs = context.getApplicationContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        boolean pending = prefs.getBoolean(PREF_PENDING_RELAUNCH, false);
        if (pending) {
            prefs.edit().putBoolean(PREF_PENDING_RELAUNCH, false).apply();
        }
        return pending;
    }

    public static int installApk(final Context context, final String apkPath) {
        if (context == null || apkPath == null || apkPath.isEmpty()) {
            return RESULT_ERROR;
        }
        final File apkFile = new File(apkPath);
        if (!apkFile.isFile() || apkFile.length() <= 0) {
            notifyNativeInstallResult(PackageInstaller.STATUS_FAILURE_INVALID, "Downloaded APK file is missing or empty.");
            return RESULT_ERROR;
        }

        if (!canRequestPackageInstalls(context)) {
            if (context instanceof Activity) {
                final Activity activity = (Activity) context;
                sPendingApkPath = apkPath;
                activity.runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        try {
                            Intent intent = new Intent(Settings.ACTION_MANAGE_UNKNOWN_APP_SOURCES,
                                    Uri.parse("package:" + activity.getPackageName()));
                            activity.startActivityForResult(intent, MainActivity.REQUEST_CODE_INSTALL_PACKAGES);
                        } catch (RuntimeException e) {
                            sPendingApkPath = null;
                            notifyNativeInstallResult(NATIVE_STATUS_PERMISSION_DENIED,
                                    "Enable 'Install unknown apps' for Hailstone in Android Settings.");
                        }
                    }
                });
                return RESULT_AWAITING_PERMISSION;
            }
            notifyNativeInstallResult(NATIVE_STATUS_PERMISSION_DENIED,
                    "Install unknown apps permission is required.");
            return RESULT_ERROR;
        }

        sPendingApkPath = null;
        final Context appContext = context.getApplicationContext();
        setPendingRelaunch(appContext, true);

        sExecutor.execute(new Runnable() {
            @Override
            public void run() {
                commitPackageInstallerSession(appContext, apkFile);
            }
        });
        return RESULT_STARTED;
    }

    public static void onInstallPermissionResult(Activity activity) {
        String pendingPath = sPendingApkPath;
        sPendingApkPath = null;
        if (pendingPath == null || pendingPath.isEmpty()) {
            return;
        }
        if (canRequestPackageInstalls(activity)) {
            installApk(activity, pendingPath);
        } else {
            notifyNativeInstallResult(NATIVE_STATUS_PERMISSION_DENIED,
                    "Install permission was not granted. Enable 'Install unknown apps' to update.");
        }
    }

    private static void commitPackageInstallerSession(Context context, File apkFile) {
        PackageInstaller installer = context.getPackageManager().getPackageInstaller();
        PackageInstaller.Session session = null;
        int sessionId = -1;
        try {
            PackageInstaller.SessionParams params =
                    new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
            params.setAppPackageName(context.getPackageName());
            params.setSize(apkFile.length());
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                params.setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_NOT_REQUIRED);
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                params.setPackageSource(PackageInstaller.PACKAGE_SOURCE_OTHER);
            }

            sessionId = installer.createSession(params);
            session = installer.openSession(sessionId);

            try (FileInputStream in = new FileInputStream(apkFile);
                 OutputStream out = session.openWrite("hailstone-update.apk", 0, apkFile.length())) {
                byte[] buffer = new byte[65536];
                int n;
                while ((n = in.read(buffer)) != -1) {
                    out.write(buffer, 0, n);
                }
                session.fsync(out);
            }

            Intent callbackIntent = new Intent(context, AndroidUpdateReceiver.class);
            callbackIntent.setAction(AndroidUpdateReceiver.ACTION_INSTALL_RESULT);
            int flags = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE;
            PendingIntent pendingIntent = PendingIntent.getBroadcast(context, sessionId, callbackIntent, flags);
            session.commit(pendingIntent.getIntentSender());
            session.close();
            session = null;
            Log.i(TAG, "Committed PackageInstaller session " + sessionId + " for " + apkFile.getName());
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "PackageInstaller commit failed", e);
            setPendingRelaunch(context, false);
            if (session != null) {
                try {
                    session.abandon();
                } catch (RuntimeException ignored) {
                }
            } else if (sessionId != -1) {
                try {
                    installer.abandonSession(sessionId);
                } catch (RuntimeException ignored) {
                }
            }
            cleanupUpdateCache(context);
            notifyNativeInstallResult(PackageInstaller.STATUS_FAILURE,
                    "PackageInstaller failed: " + (e.getMessage() != null ? e.getMessage() : e.toString()));
        }
    }
}

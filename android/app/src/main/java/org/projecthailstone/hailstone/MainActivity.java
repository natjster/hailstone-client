package org.projecthailstone.hailstone;

import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.PowerManager;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.util.Log;
import android.view.Display;
import android.view.WindowManager;

import org.libsdl.app.SDLActivity;

import java.io.File;
import java.util.ArrayList;
import java.util.List;

public class MainActivity extends SDLActivity {
    private static final String TAG = "HailstoneActivity";
    private static final int REQUEST_CODE_OPEN_TREE = 0x4853;
    private static final int REQUEST_CODE_ALL_FILES_ACCESS = 0x4854;
    static final int REQUEST_CODE_INSTALL_PACKAGES = 0x4855;
    private static final String EXTERNAL_STORAGE_AUTHORITY = "com.android.externalstorage.documents";
    private static final String DOWNLOADS_AUTHORITY = "com.android.providers.downloads.documents";

    private static volatile MainActivity sInstance;
    private static final Object sWakeLockLock = new Object();
    private static PowerManager.WakeLock sPatchWakeLock;
    private static int sPatchWakeLockCount = 0;

    public static void acquirePatchWakeLock() {
        synchronized (sWakeLockLock) {
            final MainActivity activity = sInstance;
            if (activity == null) return;
            if (sPatchWakeLock == null) {
                PowerManager pm = (PowerManager) activity.getSystemService(POWER_SERVICE);
                if (pm != null) {
                    sPatchWakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "Hailstone:TriunePatcher");
                    sPatchWakeLock.setReferenceCounted(false);
                }
            }
            if (sPatchWakeLock != null) {
                if (sPatchWakeLockCount == 0 && !sPatchWakeLock.isHeld()) {
                    sPatchWakeLock.acquire(30 * 60 * 1000L);
                }
                sPatchWakeLockCount++;
            }
        }
    }

    public static void releasePatchWakeLock() {
        synchronized (sWakeLockLock) {
            if (sPatchWakeLockCount > 0) {
                sPatchWakeLockCount--;
            }
            if (sPatchWakeLockCount == 0 && sPatchWakeLock != null && sPatchWakeLock.isHeld()) {
                try {
                    sPatchWakeLock.release();
                } catch (RuntimeException ignored) {
                }
            }
        }
    }

    private long pendingFolderRequestId = 0;
    private String pendingResolvedPath = null;

    private static native void nativeOnFolderDialogResult(long requestId, String path, String error);

    private void requestHighRefreshMode() {
        Display display = getDisplay();
        if (display == null) {
            return;
        }
        Display.Mode current = display.getMode();
        if (current == null) {
            return;
        }
        Display.Mode best = current;
        for (Display.Mode mode : display.getSupportedModes()) {
            if (mode.getPhysicalWidth() == current.getPhysicalWidth()
                    && mode.getPhysicalHeight() == current.getPhysicalHeight()
                    && mode.getRefreshRate() > best.getRefreshRate()) {
                best = mode;
            }
        }
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        if (lp.preferredDisplayModeId != best.getModeId()) {
            lp.preferredDisplayModeId = best.getModeId();
            getWindow().setAttributes(lp);
        }
    }

    private static String[] parseArgs(String raw) {
        if (raw == null || raw.isEmpty()) {
            return new String[0];
        }
        List<String> out = new ArrayList<>();
        StringBuilder cur = new StringBuilder();
        boolean inQuote = false;
        char quoteChar = 0;
        for (int i = 0; i < raw.length(); ++i) {
            char c = raw.charAt(i);
            if (inQuote) {
                if (c == quoteChar) {
                    inQuote = false;
                } else {
                    cur.append(c);
                }
            } else if (c == '"' || c == '\'') {
                inQuote = true;
                quoteChar = c;
            } else if (Character.isWhitespace(c)) {
                if (cur.length() > 0) {
                    out.add(cur.toString());
                    cur.setLength(0);
                }
            } else {
                cur.append(c);
            }
        }
        if (cur.length() > 0) {
            out.add(cur.toString());
        }
        return out.toArray(new String[0]);
    }

    /**
     * Invoked from native C++ (src/platform/open_folder_dialog.cpp) to launch Android's SAF folder picker.
     * Returns true if the request was queued onto the UI thread (nativeOnFolderDialogResult will fire).
     */
    public static boolean openFolderPicker(final long requestId, final String startPath) {
        final MainActivity activity = sInstance;
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return false;
        }
        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                activity.launchFolderPickerOnUiThread(requestId, startPath);
            }
        });
        return true;
    }

    private void launchFolderPickerOnUiThread(long requestId, String startPath) {
        if (pendingFolderRequestId != 0) {
            deliverFolderResult(requestId, null, "A folder picker is already open.");
            return;
        }
        pendingFolderRequestId = requestId;
        pendingResolvedPath = null;

        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION
                | Intent.FLAG_GRANT_PREFIX_URI_PERMISSION);

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && startPath != null && !startPath.isEmpty()) {
            Uri initialUri = buildInitialTreeUri(startPath);
            if (initialUri != null) {
                intent.putExtra(DocumentsContract.EXTRA_INITIAL_URI, initialUri);
            }
        }

        try {
            startActivityForResult(intent, REQUEST_CODE_OPEN_TREE);
        } catch (ActivityNotFoundException | SecurityException e) {
            pendingFolderRequestId = 0;
            pendingResolvedPath = null;
            Log.w(TAG, "Failed to launch ACTION_OPEN_DOCUMENT_TREE: " + e);
            deliverFolderResult(requestId, null, "Could not open Android folder picker: " + e.getMessage());
        }
    }

    private Uri buildInitialTreeUri(String posixPath) {
        String primaryRoot = Environment.getExternalStorageDirectory().getAbsolutePath();
        String normalized = posixPath;
        if (normalized.equals("/sdcard") || normalized.startsWith("/sdcard/")) {
            normalized = primaryRoot + normalized.substring("/sdcard".length());
        }
        if (normalized.equals(primaryRoot)) {
            return DocumentsContract.buildDocumentUri(EXTERNAL_STORAGE_AUTHORITY, "primary:");
        }
        if (normalized.startsWith(primaryRoot + "/")) {
            String sub = normalized.substring(primaryRoot.length() + 1);
            return DocumentsContract.buildDocumentUri(EXTERNAL_STORAGE_AUTHORITY, "primary:" + sub);
        }
        return null;
    }

    private String resolveTreeUriToPosixPath(Uri treeUri) {
        if (treeUri == null) {
            return null;
        }
        String authority = treeUri.getAuthority();
        String docId;
        try {
            docId = DocumentsContract.getTreeDocumentId(treeUri);
        } catch (IllegalArgumentException e) {
            return null;
        }
        if (docId == null || docId.isEmpty()) {
            return null;
        }
        if (EXTERNAL_STORAGE_AUTHORITY.equals(authority)) {
            int colon = docId.indexOf(':');
            String volume = colon >= 0 ? docId.substring(0, colon) : docId;
            String subpath = colon >= 0 ? docId.substring(colon + 1) : "";
            while (subpath.startsWith("/")) {
                subpath = subpath.substring(1);
            }
            if ("primary".equalsIgnoreCase(volume)) {
                String base = Environment.getExternalStorageDirectory().getAbsolutePath();
                return subpath.isEmpty() ? base : (base + "/" + subpath);
            }
            if ("home".equalsIgnoreCase(volume)) {
                String base = Environment.getExternalStorageDirectory().getAbsolutePath() + "/Documents";
                return subpath.isEmpty() ? base : (base + "/" + subpath);
            }
            if (!volume.isEmpty()) {
                return subpath.isEmpty() ? ("/storage/" + volume) : ("/storage/" + volume + "/" + subpath);
            }
        } else if (DOWNLOADS_AUTHORITY.equals(authority)) {
            if (docId.startsWith("raw:")) {
                return docId.substring(4);
            }
        }
        return null;
    }

    private boolean isWithinDir(String candidatePath, File dir) {
        if (candidatePath == null || dir == null) {
            return false;
        }
        try {
            String cand = new File(candidatePath).getCanonicalPath();
            String root = dir.getCanonicalPath();
            return cand.equals(root) || cand.startsWith(root + File.separator);
        } catch (Exception e) {
            String root = dir.getAbsolutePath();
            return candidatePath.equals(root) || candidatePath.startsWith(root + "/");
        }
    }

    private boolean hasDirectPosixAccess(String path) {
        if (isWithinDir(path, getExternalFilesDir(null)) || isWithinDir(path, getFilesDir())) {
            return true;
        }
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
            return true;
        }
        return Environment.isExternalStorageManager();
    }

    private void deliverFolderResult(long requestId, String path, String error) {
        try {
            nativeOnFolderDialogResult(requestId, path, error);
        } catch (UnsatisfiedLinkError e) {
            Log.w(TAG, "nativeOnFolderDialogResult unavailable: " + e);
        }
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == REQUEST_CODE_OPEN_TREE) {
            long reqId = pendingFolderRequestId;
            if (reqId == 0) {
                return;
            }
            if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                pendingFolderRequestId = 0;
                pendingResolvedPath = null;
                deliverFolderResult(reqId, null, null);
                return;
            }
            Uri treeUri = data.getData();
            try {
                getContentResolver().takePersistableUriPermission(
                        treeUri, Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (SecurityException ignored) {
                // Some document providers do not grant persistable permissions; POSIX path check follows.
            }
            String resolved = resolveTreeUriToPosixPath(treeUri);
            if (resolved == null || resolved.isEmpty()) {
                pendingFolderRequestId = 0;
                pendingResolvedPath = null;
                String auth = treeUri.getAuthority();
                deliverFolderResult(reqId, null,
                        "Selected storage provider (" + (auth != null ? auth : "unknown")
                                + ") cannot be read as a local folder. Pick a folder on Internal Storage or copy "
                                + "EverQuest_RoF2 into Android/data/org.projecthailstone.hailstone/files/EverQuest_RoF2.");
                return;
            }
            if (hasDirectPosixAccess(resolved)) {
                pendingFolderRequestId = 0;
                pendingResolvedPath = null;
                deliverFolderResult(reqId, resolved, null);
                return;
            }
            // Path is in shared storage outside app-external storage and All Files Access is not granted yet.
            pendingResolvedPath = resolved;
            try {
                Intent perm = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + getPackageName()));
                startActivityForResult(perm, REQUEST_CODE_ALL_FILES_ACCESS);
            } catch (ActivityNotFoundException e) {
                try {
                    Intent fallback = new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION);
                    startActivityForResult(fallback, REQUEST_CODE_ALL_FILES_ACCESS);
                } catch (ActivityNotFoundException | SecurityException e2) {
                    pendingFolderRequestId = 0;
                    pendingResolvedPath = null;
                    deliverFolderResult(reqId, null,
                            "All Files Access is needed to read " + resolved
                                    + ". Copy EverQuest_RoF2 into Android/data/org.projecthailstone.hailstone/files/EverQuest_RoF2 "
                                    + "for zero-permission access.");
                }
            }
            return;
        }
        if (requestCode == REQUEST_CODE_ALL_FILES_ACCESS) {
            long reqId = pendingFolderRequestId;
            String resolved = pendingResolvedPath;
            pendingFolderRequestId = 0;
            pendingResolvedPath = null;
            if (reqId == 0) {
                return;
            }
            if (resolved != null && hasDirectPosixAccess(resolved)) {
                deliverFolderResult(reqId, resolved, null);
            } else {
                deliverFolderResult(reqId, null,
                        "All Files Access was not granted for " + (resolved != null ? resolved : "that folder")
                                + ". Grant it in Android Settings or place EverQuest_RoF2 in "
                                + "Android/data/org.projecthailstone.hailstone/files/EverQuest_RoF2.");
            }
            return;
        }
        if (requestCode == REQUEST_CODE_INSTALL_PACKAGES) {
            AndroidSelfUpdater.onInstallPermissionResult(this);
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
        sInstance = this;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }
        requestHighRefreshMode();
    }

    @Override
    protected void onDestroy() {
        long reqId = pendingFolderRequestId;
        pendingFolderRequestId = 0;
        pendingResolvedPath = null;
        if (reqId != 0) {
            deliverFolderResult(reqId, null, null);
        }
        if (sInstance == this) {
            sInstance = null;
        }
        super.onDestroy();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            requestHighRefreshMode();
        }
    }

    @Override
    public void setOrientationBis(int w, int h, boolean resizable, String hint) {
        Log.v(TAG, "setOrientationBis() clamped to SCREEN_ORIENTATION_SENSOR_LANDSCAPE (w="
                + w + " h=" + h + " resizable=" + resizable + " hint=" + hint + ")");
        setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    @Override
    public void setRequestedOrientation(int requestedOrientation) {
        super.setRequestedOrientation(ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE);
    }

    @Override
    protected String[] getArguments() {
        Intent intent = getIntent();
        if (intent != null) {
            String args = intent.getStringExtra("hailstone_args");
            if (args != null && !args.isEmpty()) {
                return parseArgs(args);
            }
        }
        return new String[0];
    }

    @Override
    protected String[] getLibraries() {
        return new String[] {
            "SDL3",
            "main"
        };
    }
}

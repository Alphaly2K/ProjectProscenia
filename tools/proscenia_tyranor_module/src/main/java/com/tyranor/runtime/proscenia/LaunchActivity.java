package com.tyranor.runtime.proscenia;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.text.Layout;
import android.text.SpannableString;
import android.text.Spanned;
import android.text.StaticLayout;
import android.text.TextPaint;
import android.text.style.ForegroundColorSpan;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Calendar;
import java.util.HashMap;

/**
 * Thin Tyranor-Next protocol v1 entry Activity hosting the mainline Proscenia
 * native game/render thread (LeanCLR no-JIT + EGL/GLES 3.0 + AAudio).
 */
public final class LaunchActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "ProsceniaTyranor";
    private static final int REQ_LEGACY_STORAGE = 1001;
    private static final String EXTRA_FOLDER_PATH = "com.tyranor.runtime.extra.FOLDER_PATH";
    private static final String EXTRA_GAME_TITLE = "com.tyranor.runtime.extra.GAME_TITLE";
    private static final String EXTRA_PROTOCOL_VERSION =
            "com.tyranor.runtime.extra.PROTOCOL_VERSION";
    private static final String EXTRA_SETTINGS = "com.tyranor.runtime.extra.SETTINGS";

    static {
        System.loadLibrary("proscenia_tyranor_jni");
    }

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private String launchFolder = null;
    private String launchTitle = null;
    private int launchProtocol = 1;
    private String launchSettings = null;
    private boolean promptedStorage = false;
    private Surface pendingSurface = null;
    private int pendingSurfaceW = 0;
    private int pendingSurfaceH = 0;

    private static final String BUNDLED_BCL_ASSET_DIR = "bcl/mono-4.5";
    private static final String BUNDLED_BCL_STAMP_FILE = "bcl_stamp.txt";
    private static final String EXTRACTED_BCL_STAMP_FILE = ".extracted_stamp";
    private static final String BUNDLED_VORBIS_ASSET_DIR = "vorbis_headers";
    private static final String BUNDLED_VORBIS_STAMP_FILE = "vorbis_stamp.txt";

    private static volatile boolean sNativeVmEverStarted = false;

    private long platformHandle = 0L;
    private long playtimeHandle = 0L;
    private boolean playtimeStarted = false;
    private long resumeElapsedMs = 0L;
    private boolean hudVisible = true;
    private volatile boolean bclReady = false;
    private volatile boolean bclExtracting = false;
    private volatile boolean destroyed = false;
    private volatile String bclStatus = null;
    private TextView statusView = null;
    private ScrollView hudScroll = null;
    private Button grantBtn = null;
    private int activePointerId = -1;

    private final Runnable statusPoller = new Runnable() {
        @Override
        public void run() {
            refreshHud();
            uiHandler.postDelayed(this, 300L);
        }
    };

    private static native long nativeCreatePlatformHost(
            String folderPath, String gameTitle, int protocolVersion,
            String settingsJson, String filesDir, String cacheDir, int width, int height);

    private static native String nativeGetPlatformStatus(long handle);

    private static native void nativeAttachSurface(
            long handle, Surface surface, int width, int height);

    private static native void nativeResizeSurface(long handle, int width, int height);

    private static native void nativeDetachSurface(long handle);

    private static native void nativeSetPaused(long handle, boolean paused);

    private static native void nativeTouchEvent(long handle, int action, float x, float y);

    private static native void nativeDestroyPlatformHost(long handle);

    private static native long nativeCreatePlaytimeTracker();

    private static native boolean nativeStartPlaytimeSession(
            long handle, String folderPath, String packageName, long wallStartedAtMillis);

    private static native boolean nativeFlushPlaytime(
            long handle, long deltaMillis, int localYear, int localMonth, int localDay,
            long wallEndedAtMillis);

    private static native void nativeDestroyPlaytimeTracker(long handle);

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            final WindowManager.LayoutParams lp = getWindow().getAttributes();
            lp.layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(lp);
        }

        final Intent intent = getIntent();
        launchFolder = intent != null ? intent.getStringExtra(EXTRA_FOLDER_PATH) : null;
        launchTitle = intent != null ? intent.getStringExtra(EXTRA_GAME_TITLE) : null;
        launchProtocol = intent != null
                ? intent.getIntExtra(EXTRA_PROTOCOL_VERSION, 1)
                : 1;
        launchSettings = intent != null ? intent.getStringExtra(EXTRA_SETTINGS) : null;

        Log.i(TAG, "folder=" + launchFolder + " title=" + launchTitle
                + " protocol=" + launchProtocol);

        if (launchFolder == null || launchFolder.trim().isEmpty()) {
            Log.w(TAG, "Missing FOLDER_PATH extra; closing activity.");
            finish();
            return;
        }

        final FrameLayout root = new FrameLayout(this);
        final SurfaceView surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnTouchListener((v, ev) -> {
            if (platformHandle == 0L) return false;
            final int act = ev.getActionMasked();
            if (act == MotionEvent.ACTION_DOWN) {
                activePointerId = ev.getPointerId(0);
                nativeTouchEvent(platformHandle, 0, ev.getX(0), ev.getY(0));
            } else if (act == MotionEvent.ACTION_POINTER_DOWN) {
                if (activePointerId == -1) {
                    final int idx = ev.getActionIndex();
                    activePointerId = ev.getPointerId(idx);
                    nativeTouchEvent(platformHandle, 0, ev.getX(idx), ev.getY(idx));
                }
            } else if (act == MotionEvent.ACTION_MOVE) {
                final int idx = activePointerId >= 0 ? ev.findPointerIndex(activePointerId) : 0;
                if (idx >= 0 && idx < ev.getPointerCount()) {
                    nativeTouchEvent(platformHandle, 2, ev.getX(idx), ev.getY(idx));
                }
            } else if (act == MotionEvent.ACTION_POINTER_UP) {
                final int idx = ev.getActionIndex();
                if (ev.getPointerId(idx) == activePointerId) {
                    nativeTouchEvent(platformHandle, 1, ev.getX(idx), ev.getY(idx));
                    activePointerId = -1;
                }
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                final int idx = activePointerId >= 0 ? ev.findPointerIndex(activePointerId) : 0;
                final float ux = (idx >= 0 && idx < ev.getPointerCount()) ? ev.getX(idx) : ev.getX();
                final float uy = (idx >= 0 && idx < ev.getPointerCount()) ? ev.getY(idx) : ev.getY();
                nativeTouchEvent(platformHandle, 1, ux, uy);
                activePointerId = -1;
            }
            return true;
        });
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        statusView = new TextView(this);
        statusView.setPadding(14, 10, 14, 10);
        statusView.setTextColor(Color.WHITE);
        statusView.setTextSize(10f);
        statusView.setBackgroundColor(0x88000000);
        statusView.setMaxWidth(Math.max(480, getResources().getDisplayMetrics().widthPixels * 7 / 10));

        hudScroll = new ScrollView(this) {
            @Override
            public boolean onInterceptTouchEvent(MotionEvent ev) {
                return false;
            }

            @Override
            public boolean onTouchEvent(MotionEvent ev) {
                return false;
            }
        };
        hudScroll.setClickable(false);
        hudScroll.setFocusable(false);
        statusView.setClickable(false);
        statusView.setFocusable(false);
        hudScroll.addView(statusView);
        root.addView(hudScroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.TOP | Gravity.START));

        grantBtn = new Button(this);
        grantBtn.setText("Grant Storage Access");
        grantBtn.setOnClickListener(v -> requestStorageAccess());
        final FrameLayout.LayoutParams grantParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER);
        root.addView(grantBtn, grantParams);

        final Button toggleBtn = new Button(this);
        toggleBtn.setText("HUD");
        toggleBtn.setAlpha(0.75f);
        toggleBtn.setOnClickListener(v -> {
            hudVisible = !hudVisible;
            hudScroll.setVisibility(hudVisible ? View.VISIBLE : View.GONE);
        });
        final FrameLayout.LayoutParams btnParams = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM | Gravity.END);
        btnParams.setMargins(24, 24, 24, 24);
        root.addView(toggleBtn, btnParams);

        setContentView(root);
        applyImmersiveFullscreen();

        if (hasStorageAccess()) {
            ensureRuntimeStarted();
        } else if (!promptedStorage) {
            promptedStorage = true;
            requestStorageAccess();
        }
        refreshHud();
    }

    private void ensureRuntimeStarted() {
        if (destroyed || platformHandle != 0L || launchFolder == null) {
            return;
        }
        if (!bclReady) {
            final String expectedStamp = readAssetText(
                    BUNDLED_BCL_ASSET_DIR + "/" + BUNDLED_BCL_STAMP_FILE);
            if (expectedStamp == null || expectedStamp.isEmpty()) {
                bclReady = true;
            } else {
                final File outDir = new File(getFilesDir(), BUNDLED_BCL_ASSET_DIR);
                final File stampFile = new File(outDir, EXTRACTED_BCL_STAMP_FILE);
                final File mscorlib = new File(outDir, "mscorlib.dll");
                if (mscorlib.isFile() && expectedStamp.equals(readFileText(stampFile))) {
                    bclReady = true;
                } else {
                    if (!bclExtracting) {
                        bclExtracting = true;
                        bclStatus = "Extracting bundled Mono BCL...";
                        final Thread t = new Thread(() -> extractBundledBcl(outDir, expectedStamp),
                                "ProsceniaBclExtract");
                        t.setDaemon(true);
                        t.start();
                    }
                    if (grantBtn != null) {
                        grantBtn.setVisibility(View.GONE);
                    }
                    return;
                }
            }
        }
        final int initW = Math.max(1, getResources().getDisplayMetrics().widthPixels);
        final int initH = Math.max(1, getResources().getDisplayMetrics().heightPixels);
        final String filesDir = getFilesDir() != null ? getFilesDir().getAbsolutePath() : "";
        final String cacheDir = getCacheDir() != null ? getCacheDir().getAbsolutePath() : "";
        extractBundledVorbisHeadersIfNeeded();
        sNativeVmEverStarted = true;
        platformHandle = nativeCreatePlatformHost(
                launchFolder, launchTitle, launchProtocol, launchSettings,
                filesDir, cacheDir, initW, initH);
        if (pendingSurface != null) {
            nativeAttachSurface(platformHandle, pendingSurface, pendingSurfaceW, pendingSurfaceH);
        }
        if (playtimeHandle == 0L) {
            playtimeHandle = nativeCreatePlaytimeTracker();
        }
        if (playtimeHandle != 0L && !playtimeStarted) {
            playtimeStarted = nativeStartPlaytimeSession(
                    playtimeHandle, launchFolder, getPackageName(), System.currentTimeMillis());
            if (playtimeStarted) {
                resumeElapsedMs = SystemClock.elapsedRealtime();
            }
        }
        if (grantBtn != null) {
            grantBtn.setVisibility(View.GONE);
        }
    }

    private void requestStorageAccess() {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                final Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + getPackageName()));
                startActivity(i);
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                requestPermissions(new String[]{
                        Manifest.permission.READ_EXTERNAL_STORAGE,
                        Manifest.permission.WRITE_EXTERNAL_STORAGE,
                }, REQ_LEGACY_STORAGE);
            }
        } catch (Exception e) {
            Log.w(TAG, "Unable to open app storage permission settings", e);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                try {
                    startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                } catch (Exception ignored) {
                }
            }
        }
    }

    private void refreshHud() {
        if (statusView == null) return;
        final boolean granted = hasStorageAccess();
        if (grantBtn != null) {
            grantBtn.setVisibility(granted ? View.GONE : View.VISIBLE);
        }
        if (!hudVisible) return;
        if (platformHandle != 0L) {
            statusView.setText(nativeGetPlatformStatus(platformHandle)
                    + "\nStorage: " + (granted ? "granted" : "missing"));
        } else if (granted && (bclExtracting || bclStatus != null)) {
            statusView.setText("Proscenia Runtime\n"
                    + (launchTitle != null ? "Title: " + launchTitle + "\n" : "")
                    + (bclStatus != null ? bclStatus + "\n" : "Preparing runtime...\n")
                    + "Storage: granted");
        } else {
            statusView.setText("Proscenia Runtime\n"
                    + (launchTitle != null ? "Title: " + launchTitle + "\n" : "")
                    + "Folder: " + launchFolder + "\n"
                    + "Storage: missing — grant All Files Access to boot the game.");
        }
    }

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        if (holder == null) return;
        pendingSurface = holder.getSurface();
        pendingSurfaceW = holder.getSurfaceFrame().width();
        pendingSurfaceH = holder.getSurfaceFrame().height();
        if (platformHandle != 0L) {
            nativeAttachSurface(platformHandle, pendingSurface, pendingSurfaceW, pendingSurfaceH);
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        pendingSurfaceW = width;
        pendingSurfaceH = height;
        if (platformHandle != 0L) {
            nativeResizeSurface(platformHandle, width, height);
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        pendingSurface = null;
        if (platformHandle != 0L) {
            nativeDetachSurface(platformHandle);
        }
    }

    @SuppressWarnings("deprecation")
    private void applyImmersiveFullscreen() {
        final Window win = getWindow();
        if (win == null) return;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            win.setDecorFitsSystemWindows(false);
            if (win.peekDecorView() != null) {
                final WindowInsetsController ctrl = win.getInsetsController();
                if (ctrl != null) {
                    ctrl.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                    ctrl.setSystemBarsBehavior(
                            WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            }
        } else {
            win.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveFullscreen();
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        applyImmersiveFullscreen();
        if (hasStorageAccess()) {
            ensureRuntimeStarted();
        }
        if (platformHandle != 0L) {
            nativeSetPaused(platformHandle, false);
        }
        if (playtimeStarted) {
            resumeElapsedMs = SystemClock.elapsedRealtime();
        }
        refreshHud();
        uiHandler.removeCallbacks(statusPoller);
        uiHandler.post(statusPoller);
    }

    @Override
    protected void onPause() {
        uiHandler.removeCallbacks(statusPoller);
        flushPlaytime();
        if (platformHandle != 0L) {
            nativeSetPaused(platformHandle, true);
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        destroyed = true;
        uiHandler.removeCallbacks(statusPoller);
        flushPlaytime();
        pendingSurface = null;
        if (platformHandle != 0L) {
            nativeDestroyPlatformHost(platformHandle);
            platformHandle = 0L;
        }
        if (playtimeHandle != 0L) {
            nativeDestroyPlaytimeTracker(playtimeHandle);
            playtimeHandle = 0L;
            playtimeStarted = false;
        }
        final boolean exitProcess = isFinishing() && sNativeVmEverStarted;
        super.onDestroy();
        if (exitProcess) {
            // LeanCLR runtime_state is process-lifetime and rejects re-initialization (RtErr 27).
            Log.i(TAG, "Activity finishing; terminating process to reset LeanCLR VM.");
            android.os.Process.killProcess(android.os.Process.myPid());
        }
    }

    private void flushPlaytime() {
        if (!playtimeStarted || playtimeHandle == 0L || resumeElapsedMs <= 0L) {
            return;
        }
        final long nowElapsed = SystemClock.elapsedRealtime();
        final long deltaMs = Math.max(0L, nowElapsed - resumeElapsedMs);
        resumeElapsedMs = 0L;
        if (deltaMs <= 0L) {
            return;
        }
        final Calendar cal = Calendar.getInstance();
        nativeFlushPlaytime(
                playtimeHandle,
                deltaMs,
                cal.get(Calendar.YEAR),
                cal.get(Calendar.MONTH) + 1,
                cal.get(Calendar.DAY_OF_MONTH),
                System.currentTimeMillis());
    }

    private void extractBundledBcl(File outDir, String expectedStamp) {
        try {
            final int count = copyAssetTree(BUNDLED_BCL_ASSET_DIR, outDir);
            final File stampFile = new File(outDir, EXTRACTED_BCL_STAMP_FILE);
            writeFileAtomic(stampFile, expectedStamp.getBytes(StandardCharsets.UTF_8));
            Log.i(TAG, "Extracted bundled Mono BCL (" + count + " files) to "
                    + outDir.getAbsolutePath());
            bclStatus = null;
        } catch (IOException e) {
            Log.e(TAG, "Failed to extract bundled Mono BCL", e);
            bclStatus = "Bundled BCL extract failed: " + e.getMessage();
        } finally {
            bclReady = true;
            bclExtracting = false;
            uiHandler.post(() -> {
                if (!destroyed && hasStorageAccess()) {
                    ensureRuntimeStarted();
                }
                refreshHud();
            });
        }
    }

    private void extractBundledVorbisHeadersIfNeeded() {
        final String expectedStamp = readAssetText(
                BUNDLED_VORBIS_ASSET_DIR + "/" + BUNDLED_VORBIS_STAMP_FILE);
        if (expectedStamp == null || expectedStamp.isEmpty()) {
            return;
        }
        final File outDir = new File(getFilesDir(), BUNDLED_VORBIS_ASSET_DIR);
        final File stampFile = new File(outDir, EXTRACTED_BCL_STAMP_FILE);
        if (outDir.isDirectory() && expectedStamp.equals(readFileText(stampFile))) {
            return;
        }
        try {
            final int count = copyAssetTree(BUNDLED_VORBIS_ASSET_DIR, outDir);
            writeFileAtomic(stampFile, expectedStamp.getBytes(StandardCharsets.UTF_8));
            Log.i(TAG, "Extracted bundled Vorbis setup headers (" + count + " files) to "
                    + outDir.getAbsolutePath());
        } catch (IOException e) {
            Log.w(TAG, "Failed to extract bundled Vorbis headers", e);
        }
    }

    private int copyAssetTree(String assetPath, File dstDir) throws IOException {
        if (!dstDir.isDirectory() && !dstDir.mkdirs()) {
            throw new IOException("mkdirs failed: " + dstDir.getAbsolutePath());
        }
        final String[] entries = getAssets().list(assetPath);
        if (entries == null || entries.length == 0) {
            return 0;
        }
        int copied = 0;
        final byte[] buf = new byte[65536];
        for (String name : entries) {
            if (BUNDLED_BCL_STAMP_FILE.equals(name) || BUNDLED_VORBIS_STAMP_FILE.equals(name)) {
                continue;
            }
            final String childAsset = assetPath + "/" + name;
            boolean isDir = false;
            if (!name.endsWith(".dll")) {
                final String[] subEntries = getAssets().list(childAsset);
                isDir = subEntries != null && subEntries.length > 0;
            }
            final File dst = new File(dstDir, name);
            if (isDir) {
                copied += copyAssetTree(childAsset, dst);
            } else {
                final File tmp = new File(dstDir, name + ".tmp");
                try (InputStream in = getAssets().open(childAsset);
                     FileOutputStream out = new FileOutputStream(tmp)) {
                    int n;
                    while ((n = in.read(buf)) >= 0) {
                        if (n > 0) out.write(buf, 0, n);
                    }
                }
                if (dst.exists() && !dst.delete()) {
                    throw new IOException("delete failed: " + dst.getAbsolutePath());
                }
                if (!tmp.renameTo(dst)) {
                    throw new IOException("rename failed: " + dst.getAbsolutePath());
                }
                ++copied;
            }
        }
        return copied;
    }

    private String readAssetText(String assetPath) {
        try (InputStream in = getAssets().open(assetPath);
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            final byte[] buf = new byte[1024];
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) out.write(buf, 0, n);
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            return null;
        }
    }

    private static String readFileText(File f) {
        if (f == null || !f.isFile()) return null;
        try (FileInputStream in = new FileInputStream(f);
             ByteArrayOutputStream out = new ByteArrayOutputStream()) {
            final byte[] buf = new byte[1024];
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) out.write(buf, 0, n);
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8).trim();
        } catch (IOException e) {
            return null;
        }
    }

    private static void writeFileAtomic(File dst, byte[] data) throws IOException {
        final File tmp = new File(dst.getParentFile(), dst.getName() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            out.write(data);
        }
        if (dst.exists() && !dst.delete()) {
            throw new IOException("delete failed: " + dst.getAbsolutePath());
        }
        if (!tmp.renameTo(dst)) {
            throw new IOException("rename failed: " + dst.getAbsolutePath());
        }
    }

    private boolean hasStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            return Environment.isExternalStorageManager();
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            return checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                    == PackageManager.PERMISSION_GRANTED
                    && checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                    == PackageManager.PERMISSION_GRANTED;
        }
        return true;
    }

    private static final HashMap<String, Typeface> EMBEDDED_FONTS = new HashMap<>();

    /** Called from native code to register an embedded TTF/OTF font extracted from game assets. */
    @SuppressWarnings("unused")
    public static boolean registerEmbeddedFont(String key, byte[] fontBytes, String cacheDir) {
        if (key == null || key.isEmpty() || fontBytes == null || fontBytes.length < 16
                || fontBytes.length > 32 * 1024 * 1024 || cacheDir == null || cacheDir.isEmpty()) {
            return false;
        }
        synchronized (EMBEDDED_FONTS) {
            if (EMBEDDED_FONTS.containsKey(key)) {
                return true;
            }
            if (EMBEDDED_FONTS.size() >= 16) {
                return false;
            }
        }
        try {
            final File dir = new File(cacheDir, "fonts");
            if (!dir.isDirectory() && !dir.mkdirs()) {
                return false;
            }
            final String safeName = Integer.toHexString(key.hashCode()) + "_" + fontBytes.length + ".ttf";
            final File out = new File(dir, safeName);
            if (!out.isFile() || out.length() != fontBytes.length) {
                writeFileAtomic(out, fontBytes);
            }
            final Typeface tf = Typeface.createFromFile(out);
            if (tf == null) {
                return false;
            }
            synchronized (EMBEDDED_FONTS) {
                EMBEDDED_FONTS.put(key, tf);
            }
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "registerEmbeddedFont failed for " + key, t);
            return false;
        }
    }

    /**
     * Called from native code to rasterize UTF-8 text into a white straight-alpha RGBA8 bitmap.
     * horizAlign: 0=left, 1=center, 2=right, 3=justified.
     */
    @SuppressWarnings("unused")
    public static byte[] rasterizeTextRgba(
            String text, float pxSize, int maxW, int maxH, int horizAlign,
            String fontKey, int[] outDims) {
        return rasterizeTextRgbaStyled(
                text, pxSize, maxW, maxH, horizAlign, fontKey, null, null, outDims);
    }

    /**
     * Styled text rasterizer supporting optional per-codepoint alpha (`charAlpha`, 1 byte/cp) or
     * per-codepoint RGBA (`charRgba`, 4 bytes/cp) for TMP/UGUI `<alpha>` and `<color>` tags.
     */
    @SuppressWarnings("unused")
    public static byte[] rasterizeTextRgbaStyled(
            String text, float pxSize, int maxW, int maxH, int horizAlign,
            String fontKey, byte[] charAlpha, byte[] charRgba, int[] outDims) {
        if (text == null || text.isEmpty() || maxW <= 0 || maxH <= 0) {
            return null;
        }
        final boolean useRgba = (charRgba != null && charRgba.length >= 4
                && (charRgba.length % 4) == 0);
        final boolean useAlpha = (!useRgba && charAlpha != null && charAlpha.length > 0);
        Bitmap bmp = null;
        try {
            Typeface tf = Typeface.DEFAULT;
            if (fontKey != null && !fontKey.isEmpty()) {
                synchronized (EMBEDDED_FONTS) {
                    final Typeface custom = EMBEDDED_FONTS.get(fontKey);
                    if (custom != null) tf = custom;
                }
            }
            final TextPaint paint = new TextPaint(Paint.ANTI_ALIAS_FLAG);
            paint.setColor(0xFFFFFFFF);
            paint.setTypeface(tf);

            CharSequence styledText = text;
            if (useRgba || useAlpha) {
                final SpannableString sp = new SpannableString(text);
                final int len = text.length();
                final int nCp = useRgba ? (charRgba.length / 4) : charAlpha.length;
                int pos = 0;
                int cpIdx = 0;
                int runStart = 0;
                int runArgb = 0xFFFFFFFF;
                boolean inRun = false;
                while (pos < len && cpIdx < nCp) {
                    final char ch = text.charAt(pos);
                    final int step = (Character.isHighSurrogate(ch) && pos + 1 < len) ? 2 : 1;
                    final int argbVal;
                    if (useRgba) {
                        final int r = charRgba[cpIdx * 4] & 0xFF;
                        final int g = charRgba[cpIdx * 4 + 1] & 0xFF;
                        final int b = charRgba[cpIdx * 4 + 2] & 0xFF;
                        final int a = charRgba[cpIdx * 4 + 3] & 0xFF;
                        argbVal = (a << 24) | (r << 16) | (g << 8) | b;
                    } else {
                        final int a = charAlpha[cpIdx] & 0xFF;
                        argbVal = (a << 24) | 0x00FFFFFF;
                    }
                    if (!inRun) {
                        runStart = pos;
                        runArgb = argbVal;
                        inRun = true;
                    } else if (argbVal != runArgb) {
                        if (runArgb != 0xFFFFFFFF && pos > runStart) {
                            sp.setSpan(new ForegroundColorSpan(runArgb), runStart, pos,
                                    Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                        }
                        runStart = pos;
                        runArgb = argbVal;
                    }
                    pos += step;
                    ++cpIdx;
                }
                if (inRun && runArgb != 0xFFFFFFFF && pos > runStart) {
                    sp.setSpan(new ForegroundColorSpan(runArgb), runStart, pos,
                            Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
                }
                styledText = sp;
            }

            final int layoutW = Math.max(8, Math.min(maxW, 2048));
            final Layout.Alignment al = (horizAlign == 0)
                    ? Layout.Alignment.ALIGN_NORMAL
                    : (horizAlign == 2)
                            ? Layout.Alignment.ALIGN_OPPOSITE
                            : Layout.Alignment.ALIGN_CENTER;

            float curPx = Math.max(10f, Math.min(pxSize, 160f));
            StaticLayout layout = null;
            for (int attempt = 0; attempt < 6; ++attempt) {
                paint.setTextSize(curPx);
                layout = StaticLayout.Builder.obtain(
                                styledText, 0, styledText.length(), paint, layoutW)
                        .setAlignment(al)
                        .setIncludePad(false)
                        .build();
                if (layout.getHeight() <= maxH || curPx <= 10.5f) {
                    break;
                }
                curPx = Math.max(10f, curPx * 0.85f);
            }
            if (layout == null) {
                return null;
            }
            float maxLineW = 0f;
            for (int i = 0; i < layout.getLineCount(); ++i) {
                maxLineW = Math.max(maxLineW, layout.getLineWidth(i));
            }
            final int tw = Math.max(1, Math.min(layoutW, (int) Math.ceil(maxLineW) + 4));
            final int th = Math.max(1, Math.min(2048, layout.getHeight() + 4));
            if (outDims != null && outDims.length >= 2) {
                outDims[0] = tw;
                outDims[1] = th;
            }
            bmp = Bitmap.createBitmap(tw, th, Bitmap.Config.ARGB_8888);
            final Canvas canvas = new Canvas(bmp);
            // If alignment is center/right, shift so the tight bitmap contains the drawn glyphs.
            float dx = 0f;
            if (al == Layout.Alignment.ALIGN_CENTER) {
                dx = -(layoutW - tw) * 0.5f;
            } else if (al == Layout.Alignment.ALIGN_OPPOSITE) {
                dx = -(layoutW - tw);
            }
            canvas.translate(dx, 2f);
            layout.draw(canvas);

            final int[] argb = new int[tw * th];
            bmp.getPixels(argb, 0, tw, 0, 0, tw, th);
            final byte[] rgba = new byte[tw * th * 4];
            if (useRgba) {
                for (int i = 0; i < argb.length; ++i) {
                    final int px = argb[i];
                    final int a = (px >>> 24) & 0xFF;
                    final int o = i * 4;
                    if (a == 0) {
                        rgba[o] = (byte) 0xFF;
                        rgba[o + 1] = (byte) 0xFF;
                        rgba[o + 2] = (byte) 0xFF;
                        rgba[o + 3] = 0;
                    } else {
                        rgba[o] = (byte) ((px >>> 16) & 0xFF);
                        rgba[o + 1] = (byte) ((px >>> 8) & 0xFF);
                        rgba[o + 2] = (byte) (px & 0xFF);
                        rgba[o + 3] = (byte) a;
                    }
                }
            } else {
                for (int i = 0; i < argb.length; ++i) {
                    final int a = (argb[i] >>> 24) & 0xFF;
                    final int o = i * 4;
                    rgba[o] = (byte) 0xFF;
                    rgba[o + 1] = (byte) 0xFF;
                    rgba[o + 2] = (byte) 0xFF;
                    rgba[o + 3] = (byte) a;
                }
            }
            return rgba;
        } catch (Throwable t) {
            Log.w(TAG, "rasterizeTextRgbaStyled failed", t);
            return null;
        } finally {
            if (bmp != null) {
                bmp.recycle();
            }
        }
    }

    /** Called from native code to decode PNG/JPEG/WebP bytes into straight-alpha RGBA8. */
    @SuppressWarnings("unused")
    public static byte[] decodeImageRgba(byte[] rawData, int[] outDims, boolean decodePixels) {
        if (rawData == null || rawData.length == 0) {
            return null;
        }
        Bitmap bmp = null;
        try {
            final BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inPreferredConfig = Bitmap.Config.ARGB_8888;
            opts.inPremultiplied = false;
            if (!decodePixels || (outDims != null && outDims.length >= 2)) {
                opts.inJustDecodeBounds = true;
                BitmapFactory.decodeByteArray(rawData, 0, rawData.length, opts);
                if (opts.outWidth <= 0 || opts.outHeight <= 0
                        || opts.outWidth > 8192 || opts.outHeight > 8192) {
                    return null;
                }
                if (outDims != null && outDims.length >= 2) {
                    outDims[0] = opts.outWidth;
                    outDims[1] = opts.outHeight;
                }
                if (!decodePixels) {
                    return new byte[0];
                }
            }
            opts.inJustDecodeBounds = false;
            bmp = BitmapFactory.decodeByteArray(rawData, 0, rawData.length, opts);
            if (bmp == null) {
                return null;
            }
            final int w = bmp.getWidth();
            final int h = bmp.getHeight();
            if (w <= 0 || h <= 0 || w > 8192 || h > 8192) {
                return null;
            }
            if (outDims != null && outDims.length >= 2) {
                outDims[0] = w;
                outDims[1] = h;
            }
            final int[] argb = new int[w * h];
            bmp.getPixels(argb, 0, w, 0, 0, w, h);
            final byte[] rgba = new byte[w * h * 4];
            for (int i = 0; i < argb.length; ++i) {
                final int p = argb[i];
                final int o = i * 4;
                rgba[o] = (byte) ((p >> 16) & 0xFF);
                rgba[o + 1] = (byte) ((p >> 8) & 0xFF);
                rgba[o + 2] = (byte) (p & 0xFF);
                rgba[o + 3] = (byte) ((p >> 24) & 0xFF);
            }
            return rgba;
        } catch (Throwable t) {
            Log.w(TAG, "decodeImageRgba failed", t);
            return null;
        } finally {
            if (bmp != null) {
                bmp.recycle();
            }
        }
    }
}

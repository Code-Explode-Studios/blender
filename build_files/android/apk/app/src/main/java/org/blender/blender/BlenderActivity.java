/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

package org.blender.blender;

import android.app.NativeActivity;
import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.ContentValues;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.res.AssetManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.system.Os;
import android.util.Log;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.text.InputType;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * NativeActivity subclass for Blender. Extracts the bundled runtime
 * (Python + scripts + datafiles) on first launch, then loads libblender.so
 * and bridges soft-keyboard IME text to native. Landscape only.
 */
public class BlenderActivity extends NativeActivity {

  /* Register libblender with the Java class loader in onCreate, only after
   * opening a diagnostic file. Static initialization would hide dlopen errors. */

  /* Must match GHOST_SystemPathsAndroid: <filesDir>/blender/<version>. */
  private static final String VERSION = "5.3";
  private static final String RUNTIME_ZIP = "blender_runtime.zip";
  private static final String PYTHON_VERSION = "3.13";
  private static final String PYTHON_FULL_VERSION = "3.13.13";
  private static final String PYTHON_BIN_LIB = "libpython3_13_bin.so";
  private static final String TAG = "Blender";

  private InputView inputView;

  private native void nativeOnCommitText(String text);
  private native void nativeOnKey(int keycode, int action, int metaState);
  private native void nativeSetLogPath(String path);
  private native void nativeOpenMainFile(String path);

  private String logPath = null;
  private ParcelFileDescriptor diagnosticFd;
  private static final String DIAGNOSTICS_PREFS = "blender_diagnostics";
  private static final String DIAGNOSTICS_FIRST = "first_launch_recorded";
  private static final String DIAGNOSTICS_ENABLED = "enabled";
  private boolean diagnosticsThisLaunch = false;

  private void prepareDiagnostics() {
    android.content.SharedPreferences prefs = getSharedPreferences(DIAGNOSTICS_PREFS, MODE_PRIVATE);
    boolean first = !prefs.getBoolean(DIAGNOSTICS_FIRST, false);
    diagnosticsThisLaunch = first || prefs.getBoolean(DIAGNOSTICS_ENABLED, false);
    try {
      Os.setenv("BLENDER_ANDROID_DIAGNOSTICS", diagnosticsThisLaunch ? "1" : "0", true);
      Os.unsetenv("BLENDER_ANDROID_DIAGNOSTIC_FD");
    }
    catch (Exception ex) {
      Log.w(TAG, "Could not configure native diagnostics", ex);
    }
    if (diagnosticsThisLaunch) {
      openStartupDiagnostic();
      if (first && diagnosticFd != null) prefs.edit().putBoolean(DIAGNOSTICS_FIRST, true).commit();
    }
  }

  public void showDiagnosticsSettings() {
    runOnUiThread(() -> {
      if (isFinishing() || isDestroyed()) return;
      android.content.SharedPreferences prefs = getSharedPreferences(DIAGNOSTICS_PREFS, MODE_PRIVATE);
      final boolean[] enabled = {prefs.getBoolean(DIAGNOSTICS_ENABLED, false)};
      new android.app.AlertDialog.Builder(this)
          .setTitle("Diagnostic logging")
          .setMultiChoiceItems(new String[]{"Save diagnostic logs on future launches"}, enabled,
              (dialog, which, checked) -> enabled[0] = checked)
          .setPositiveButton("Save", (dialog, which) -> {
            boolean saved = prefs.edit().putBoolean(DIAGNOSTICS_ENABLED, enabled[0]).commit();
            Toast.makeText(this, saved ? "Restart Blender to apply logging changes" :
                "Could not save logging preference", Toast.LENGTH_LONG).show();
          })
          .setNegativeButton("Cancel", null)
          .show();
    });
  }

  /* The MediaStore Downloads collection allows apps to create their own files
   * without broad storage permission. Keep the descriptor alive for native
   * logging and use a new file each launch to preserve crash evidence. */
  private void openStartupDiagnostic() {
    Uri uri = null;
    String name = "blender-s10-startup-" + System.currentTimeMillis() + ".txt";
    try {
      ContentValues values = new ContentValues();
      values.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
      values.put(MediaStore.MediaColumns.MIME_TYPE, "text/plain");
      values.put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/");
      uri = getContentResolver().insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
      if (uri == null) throw new java.io.IOException("MediaStore insert returned null");
      diagnosticFd = getContentResolver().openFileDescriptor(uri, "rw");
      if (diagnosticFd == null) throw new java.io.IOException("MediaStore open returned null");
      Os.setenv("BLENDER_ANDROID_DIAGNOSTIC_FD", Integer.toString(diagnosticFd.getFd()), true);
      logPath = "Download/" + name;
      return;
    }
    catch (Exception ex) {
      Log.w(TAG, "Public diagnostic unavailable", ex);
      closeDiagnostic();
      if (uri != null) {
        try { getContentResolver().delete(uri, null, null); } catch (Exception ignored) {}
      }
    }
    try {
      File parent = getExternalFilesDir(null);
      if (parent == null) parent = getFilesDir();
      File file = new File(parent, name);
      diagnosticFd = ParcelFileDescriptor.open(file,
          ParcelFileDescriptor.MODE_CREATE | ParcelFileDescriptor.MODE_READ_WRITE);
      Os.setenv("BLENDER_ANDROID_DIAGNOSTIC_FD", Integer.toString(diagnosticFd.getFd()), true);
      logPath = file.getAbsolutePath();
    }
    catch (Exception ex) {
      Log.w(TAG, "Fallback diagnostic unavailable", ex);
      closeDiagnostic();
    }
  }

  private void closeDiagnostic() {
    if (diagnosticFd != null) {
      try { diagnosticFd.close(); } catch (Exception ignored) {}
      diagnosticFd = null;
    }
  }

  private void startupDiagnostic(String message) {
    Log.i(TAG, message);
    if (diagnosticFd == null) return;
    byte[] bytes = ("[java] " + message + "\n").getBytes(java.nio.charset.StandardCharsets.UTF_8);
    try (OutputStream out = new ParcelFileDescriptor.AutoCloseOutputStream(
             ParcelFileDescriptor.dup(diagnosticFd.getFileDescriptor()))) {
      out.write(bytes);
      out.flush();
    }
    catch (Exception ex) {
      Log.w(TAG, "Cannot write diagnostic", ex);
    }
  }

  /* System-recorded exit metadata survives a native crash or low-memory kill.
   * Do not read unrelated packages, and do not upload anything automatically. */
  private void reportPreviousExit() {
    try {
      ActivityManager am = (ActivityManager)getSystemService(Context.ACTIVITY_SERVICE);
      if (am == null) return;
      for (ApplicationExitInfo info : am.getHistoricalProcessExitReasons(getPackageName(), 0, 1)) {
        startupDiagnostic("previous exit: timestamp=" + info.getTimestamp() +
            " reason=" + info.getReason() + " status=" + info.getStatus() +
            " description=" + info.getDescription());
        if (info.getReason() == ApplicationExitInfo.REASON_CRASH_NATIVE) {
          /* Android 12+ exposes the native tombstone for our own process.
           * Preserve its binary protobuf as base64 in the text log so the
           * full abort message, frames and build IDs can be decoded off-device. */
          try (InputStream trace = info.getTraceInputStream()) {
            if (trace == null) {
              startupDiagnostic("Native tombstone unavailable from Android");
            }
            else {
              java.io.ByteArrayOutputStream buffer = new java.io.ByteArrayOutputStream();
              byte[] chunk = new byte[8192];
              int count;
              while ((count = trace.read(chunk)) != -1 && buffer.size() < 4 * 1024 * 1024) {
                buffer.write(chunk, 0, count);
              }
              startupDiagnostic("native tombstone protobuf base64 (" + buffer.size() + " bytes):");
              startupDiagnostic(android.util.Base64.encodeToString(buffer.toByteArray(),
                  android.util.Base64.NO_WRAP));
            }
          }
          catch (Exception ex) {
            startupDiagnostic("Native tombstone read failed: " + ex);
          }
        }
      }
    }
    catch (Exception ex) {
      startupDiagnostic("previous exit unavailable: " + ex);
    }
  }

  @Override
  protected void onCreate(Bundle state) {
    prepareDiagnostics();
    startupDiagnostic("onCreate: " + Build.MANUFACTURER + " " + Build.MODEL +
        " Android=" + Build.VERSION.RELEASE + " API=" + Build.VERSION.SDK_INT +
        " SoC=" + Build.SOC_MODEL + " ABI=" + java.util.Arrays.toString(Build.SUPPORTED_ABIS));
    if (diagnosticsThisLaunch) reportPreviousExit();
    try {
      startupDiagnostic("diagnostic revision 2; loading libc++_shared.so");
      System.loadLibrary("c++_shared");
      startupDiagnostic("libc++_shared.so loaded");
      startupDiagnostic("loading libblender.so");
      System.loadLibrary("blender");
      startupDiagnostic("libblender.so loaded; extracting runtime");
      extractRuntimeIfNeeded();
      startupDiagnostic("runtime extraction returned; setting up Python");
      setUpPythonInterpreter();
      startupDiagnostic("Python setup returned");
    /* Before super.onCreate: that is what starts the native activity, and the
     * log is opened as the first thing it does. */
    if (diagnosticsThisLaunch && diagnosticFd == null) {
      chooseLogPath();
      if (logPath != null) getSharedPreferences(DIAGNOSTICS_PREFS, MODE_PRIVATE).edit()
          .putBoolean(DIAGNOSTICS_FIRST, true).commit();
    }
    File output = Environment.isExternalStorageManager() ?
        Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS) :
        getExternalFilesDir(null);
    if (output != null) publishOutputDir(output);
    publishHardwareNames();
    /* Also before super.onCreate: the native side reads it while building argv. */
    publishLaunchFile(getIntent());
    startupDiagnostic("calling NativeActivity.onCreate");
    super.onCreate(state);
    startupDiagnostic("NativeActivity.onCreate returned");
    if (diagnosticsThisLaunch) announceLogPath();
    /* Default to landscape; only a previously confirmed setting overrides it. */
    applyOrientation(readSavedOrientation());
    enterImmersive();
    requestAllFilesAccess();

    inputView = new InputView(this);
    addContentView(inputView, new ViewGroup.LayoutParams(1, 1));
    startupDiagnostic("Java onCreate complete");
    }
    catch (RuntimeException | Error ex) {
      startupDiagnostic("startup exception: " + Log.getStackTraceString(ex));
      throw ex;
    }
  }


  /* Orientation is an app preference, not the phone's global rotation setting.
   * Only the explicit Keep & Save action writes the startup preference. */
  private static final int ORIENTATION_LANDSCAPE = 0;
  private static final int ORIENTATION_PORTRAIT = 1;
  private static final int ORIENTATION_AUTO = 2;
  private static final String[] ORIENTATION_LABELS = {
      "Landscape (default)", "Portrait", "Auto rotate"
  };
  private static final String ORIENTATION_PREFS = "blender_display";
  private static final String ORIENTATION_KEY = "startup_orientation";
  private static final long ORIENTATION_TEST_MS = 20000;
  private final android.os.Handler orientationHandler =
      new android.os.Handler(android.os.Looper.getMainLooper());
  private int currentOrientationMode = ORIENTATION_LANDSCAPE;
  private int previousOrientationMode = ORIENTATION_LANDSCAPE;
  private int candidateOrientationMode = ORIENTATION_LANDSCAPE;
  private boolean orientationTesting = false;
  private long orientationDeadline;
  private android.app.AlertDialog orientationMenu;
  private android.app.AlertDialog orientationConfirmation;

  private int readSavedOrientation() {
    try {
      int mode = getSharedPreferences(ORIENTATION_PREFS, MODE_PRIVATE)
          .getInt(ORIENTATION_KEY, ORIENTATION_LANDSCAPE);
      return mode >= ORIENTATION_LANDSCAPE && mode <= ORIENTATION_AUTO ?
          mode : ORIENTATION_LANDSCAPE;
    }
    catch (RuntimeException ex) {
      Log.w(TAG, "Invalid orientation preference; using landscape", ex);
      return ORIENTATION_LANDSCAPE;
    }
  }

  private void applyOrientation(int mode) {
    int requested = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE;
    if (mode == ORIENTATION_PORTRAIT) {
      requested = ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT;
    }
    else if (mode == ORIENTATION_AUTO) {
      requested = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR;
    }
    setRequestedOrientation(requested);
    currentOrientationMode = mode;
    startupDiagnostic("orientation: " + ORIENTATION_LABELS[mode]);
  }

  /** Called by the Android-only Blender Preferences operator on its native thread. */
  public void showOrientationSettings() {
    runOnUiThread(() -> {
      if (isFinishing() || isDestroyed() || orientationTesting || orientationMenu != null) {
        return;
      }
      android.app.AlertDialog menu = new android.app.AlertDialog.Builder(this)
          .setTitle("Screen orientation")
          .setSingleChoiceItems(ORIENTATION_LABELS, currentOrientationMode, (dialog, which) -> {
            dialog.dismiss();
            beginOrientationTest(which);
          })
          .setNegativeButton("Cancel", null)
          .create();
      orientationMenu = menu;
      menu.setOnDismissListener(dialog -> {
        if (orientationMenu == menu) orientationMenu = null;
      });
      menu.show();
    });
  }

  private final Runnable orientationTick = new Runnable() {
    @Override public void run() {
      if (!orientationTesting || orientationConfirmation == null) return;
      long remaining = orientationDeadline - android.os.SystemClock.elapsedRealtime();
      if (remaining <= 0) {
        finishOrientationTest(false, false);
        return;
      }
      orientationConfirmation.setMessage("Is Blender displaying correctly?\n" +
          "Reverting in " + ((remaining + 999) / 1000) + " seconds unless confirmed.");
      orientationHandler.postDelayed(this, Math.min(250, remaining));
    }
  };

  private void beginOrientationTest(int mode) {
    if (orientationTesting || isFinishing() || isDestroyed()) return;
    previousOrientationMode = currentOrientationMode;
    candidateOrientationMode = mode;
    orientationTesting = true;
    orientationDeadline = android.os.SystemClock.elapsedRealtime() + ORIENTATION_TEST_MS;
    android.app.AlertDialog confirmation = new android.app.AlertDialog.Builder(this)
        .setTitle("Keep this orientation?")
        .setMessage("Testing " + ORIENTATION_LABELS[mode] + "…")
        .setPositiveButton("Keep & save", (dialog, which) -> finishOrientationTest(true, true))
        .setNeutralButton("Session only", (dialog, which) -> finishOrientationTest(true, false))
        .setNegativeButton("Revert", (dialog, which) -> finishOrientationTest(false, false))
        .create();
    orientationConfirmation = confirmation;
    confirmation.setOnCancelListener(dialog -> finishOrientationTest(false, false));
    confirmation.setOnDismissListener(dialog -> {
      if (orientationTesting && orientationConfirmation == confirmation) {
        finishOrientationTest(false, false);
      }
    });
    try {
      confirmation.show();
      if (confirmation.getWindow() != null) {
        confirmation.getWindow().clearFlags(android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND);
      }
      applyOrientation(mode);
      orientationHandler.post(orientationTick);
    }
    catch (RuntimeException ex) {
      Log.w(TAG, "Orientation test failed", ex);
      finishOrientationTest(false, false);
    }
  }

  private void finishOrientationTest(boolean keep, boolean save) {
    if (!orientationTesting) return;
    orientationTesting = false;
    orientationHandler.removeCallbacks(orientationTick);
    android.app.AlertDialog dialog = orientationConfirmation;
    orientationConfirmation = null;
    if (keep && android.os.SystemClock.elapsedRealtime() >= orientationDeadline) keep = false;
    if (!keep) {
      applyOrientation(previousOrientationMode);
    }
    else if (save) {
      boolean saved = false;
      try {
        saved = getSharedPreferences(ORIENTATION_PREFS, MODE_PRIVATE).edit()
            .putInt(ORIENTATION_KEY, candidateOrientationMode).commit();
      }
      catch (RuntimeException ex) {
        Log.w(TAG, "Could not save orientation preference", ex);
      }
      Toast.makeText(this, saved ? "Startup orientation saved" :
          "Could not save; orientation kept for this session", Toast.LENGTH_SHORT).show();
    }
    if (dialog != null) dialog.dismiss();
  }

  @Override
  protected void onStop() {
    /* Leaving the app during a preview must never commit it. */
    if (orientationTesting) finishOrientationTest(false, false);
    super.onStop();
  }

  @Override
  protected void onDestroy() {
    orientationHandler.removeCallbacks(orientationTick);
    orientationTesting = false;
    if (orientationMenu != null) orientationMenu.dismiss();
    if (orientationConfirmation != null) orientationConfirmation.dismiss();
    try {
      super.onDestroy();
    }
    finally {
      closeDiagnostic();
    }
  }

  /* Scoped storage confines the app to its sandbox, but Blender opens and saves
   * .blend files and their assets anywhere by path. Send the user to the "All
   * files access" screen once; it is a no-op after they grant it. */
  private void requestAllFilesAccess() {
    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R || Environment.isExternalStorageManager()) {
      return;
    }
    try {
      Intent intent = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                 Uri.parse("package:" + getPackageName()));
      startActivity(intent);
    }
    catch (Exception ex) {
      /* Some devices lack the per-app screen; fall back to the global list. */
      try {
        startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
      }
      catch (Exception ignored) {
      }
    }
  }

  /* Device and chip names for the Preferences panel. The Linux side cannot read them:
   * arm64 /proc/cpuinfo has no model name and the sysfs paths are closed to apps.
   * Anything missing stays unset, so the panel leaves the line out. */
  private void publishHardwareNames() {
    try {
      /* Build.MANUFACTURER is lower case ("samsung"). */
      String device = joinNonEmpty(capitalize(Build.MANUFACTURER), Build.MODEL);
      if (!device.isEmpty()) {
        Os.setenv("BLENDER_ANDROID_DEVICE", device, true);
      }
      /* Qualcomm parts report "QTI", which nobody recognises. */
      String vendor = Build.SOC_MANUFACTURER;
      if ("QTI".equalsIgnoreCase(vendor)) {
        vendor = "Qualcomm";
      }
      String soc = joinNonEmpty(vendor, Build.SOC_MODEL);
      if (!soc.isEmpty()) {
        Os.setenv("BLENDER_ANDROID_SOC", soc, true);
      }
    }
    catch (Exception ex) {
      Log.w(TAG, "hardware names unavailable", ex);
    }
  }

  private static String capitalize(String text) {
    if (text == null || text.isEmpty()) {
      return text;
    }
    return Character.toUpperCase(text.charAt(0)) + text.substring(1);
  }

  /* Unset Build fields read "unknown", which would be printed. */
  private static String joinNonEmpty(String a, String b) {
    StringBuilder out = new StringBuilder();
    for (String part : new String[] {a, b}) {
      if (part == null) {
        continue;
      }
      part = part.trim();
      if (part.isEmpty() || part.equalsIgnoreCase(Build.UNKNOWN)) {
        continue;
      }
      if (out.length() != 0) {
        out.append(' ');
      }
      out.append(part);
    }
    return out.toString();
  }

  /* A .blend tapped in a file manager while Blender is running. Queued in GHOST as
   * GHOST_kEventOpenMainFile, which wm_window.cc answers with WM_OT_open_mainfile, so
   * the unsaved-changes prompt and recent files behave as they do from the File menu. */
  @Override
  protected void onNewIntent(Intent intent) {
    super.onNewIntent(intent);
    setIntent(intent);
    String path = resolveBlendPath(intent);
    if (path != null) {
      nativeOpenMainFile(path);
    }
  }

  /* Cold start: the file goes in as a launch argument, the way a double-clicked file
   * reaches argv on macOS, so it loads instead of the startup file rather than
   * replacing it afterwards. The native thread has not started yet, hence the
   * environment. */
  private void publishLaunchFile(Intent intent) {
    String path = resolveBlendPath(intent);
    if (path == null) {
      return;
    }
    try {
      Os.setenv("BLENDER_ANDROID_OPEN_FILE", path, true);
    }
    catch (Exception ex) {
      Log.w(TAG, "cannot publish launch file", ex);
    }
  }

  private String resolveBlendPath(Intent intent) {
    if (intent == null) {
      return null;
    }
    String action = intent.getAction();
    if (!Intent.ACTION_VIEW.equals(action) && !Intent.ACTION_EDIT.equals(action)) {
      return null;
    }
    Uri uri = intent.getData();
    if (uri == null) {
      return null;
    }
    try {
      String path = resolveUriToPath(uri);
      Log.i(TAG, "open request " + uri + " -> " + path);
      return path;
    }
    catch (Exception ex) {
      Log.w(TAG, "cannot resolve " + uri, ex);
      return null;
    }
  }

  /* Blender opens files by path, and a .blend opened from a copy loses the relative
   * paths to its textures and libraries and saves back where nobody will find it.
   * So each step tries to name the real file; the copy is the last resort. */
  private String resolveUriToPath(Uri uri) throws Exception {
    if ("file".equals(uri.getScheme())) {
      String path = usable(uri.getPath());
      if (path != null) {
        return path;
      }
    }

    /* The storage document provider spells volume and relative path into the id:
     * "primary:Download/scene.blend". */
    if (DocumentsContract.isDocumentUri(this, uri) &&
        "com.android.externalstorage.documents".equals(uri.getAuthority()))
    {
      String[] id = DocumentsContract.getDocumentId(uri).split(":", 2);
      if (id.length == 2) {
        File root = "primary".equalsIgnoreCase(id[0]) ? Environment.getExternalStorageDirectory() :
                                                        volumeRoot(id[0]);
        if (root != null) {
          String path = usable(new File(root, id[1]).getAbsolutePath());
          if (path != null) {
            return path;
          }
        }
      }
    }

    /* MediaStore's DATA column is deprecated but still carries the real path. */
    if ("content".equals(uri.getScheme())) {
      try (Cursor c = getContentResolver().query(
               uri, new String[] {MediaStore.MediaColumns.DATA}, null, null, null))
      {
        if (c != null && c.moveToFirst() && !c.isNull(0)) {
          String path = usable(c.getString(0));
          if (path != null) {
            return path;
          }
        }
      }
      catch (Exception ignored) {
        /* A provider is free to reject the column. */
      }
    }

    /* For any other provider the descriptor is usually a real file, which
     * /proc/self/fd names. */
    try (ParcelFileDescriptor pfd = getContentResolver().openFileDescriptor(uri, "r")) {
      if (pfd != null) {
        String path = usable(Os.readlink("/proc/self/fd/" + pfd.getFd()));
        if (path != null) {
          return path;
        }
      }
    }
    catch (Exception ignored) {
    }

    /* Nothing real behind it, or all-files access is not granted yet (it is only
     * requested after onCreate). A copy still opens; relative links will not resolve. */
    return copyToCache(uri);
  }

  /* Only accept a path this process can actually open, so a missing permission falls
   * through to the copy instead of ending in an error. */
  private static String usable(String path) {
    if (path == null) {
      return null;
    }
    File file = new File(path);
    return (file.isFile() && file.canRead()) ? file.getAbsolutePath() : null;
  }

  private File volumeRoot(String uuid) {
    try {
      StorageManager sm = (StorageManager)getSystemService(Context.STORAGE_SERVICE);
      for (StorageVolume volume : sm.getStorageVolumes()) {
        if (uuid.equalsIgnoreCase(volume.getUuid())) {
          return volume.getDirectory();
        }
      }
    }
    catch (Exception ignored) {
    }
    return null;
  }

  private String copyToCache(Uri uri) throws Exception {
    File dir = new File(getCacheDir(), "opened");
    dir.mkdirs();
    File out = new File(dir, displayName(uri));
    try (InputStream is = getContentResolver().openInputStream(uri);
         OutputStream os = new FileOutputStream(out))
    {
      if (is == null) {
        return null;
      }
      byte[] buf = new byte[65536];
      int n;
      while ((n = is.read(buf)) > 0) {
        os.write(buf, 0, n);
      }
    }
    Log.w(TAG, "no path behind " + uri + "; opening a copy, relative links will not resolve");
    return out.getAbsolutePath();
  }

  /* A provider-supplied name is untrusted and may carry separators or "..". */
  private String displayName(Uri uri) {
    String name = null;
    try (Cursor c = getContentResolver().query(
             uri, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null))
    {
      if (c != null && c.moveToFirst() && !c.isNull(0)) {
        name = c.getString(0);
      }
    }
    catch (Exception ignored) {
    }
    if (name == null || name.isEmpty()) {
      name = "opened.blend";
    }
    name = new File(name).getName().replace("..", "_");
    return name.toLowerCase().endsWith(".blend") ? name : name + ".blend";
  }

  /* Called from native (GHOST_android_open_url). Every link in Blender ends at
   * Python's webbrowser, which finds no browser on Android and fails silently.
   * NEW_TASK because the browser belongs in its own task and the call does not come
   * through an Activity context. */
  public boolean openUrl(String url) {
    try {
      Intent intent = new Intent(Intent.ACTION_VIEW, Uri.parse(url));
      intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
      startActivity(intent);
      return true;
    }
    catch (Exception ex) {
      /* No browser installed, or one refused the intent. */
      Log.w(TAG, "cannot open " + url, ex);
      return false;
    }
  }

  /* Hide the status/navigation bars so they don't overlap Blender's own menus
   * (the top File/Edit/… bar and the bottom timeline). Sticky immersive lets the
   * user swipe from an edge to reveal the bars temporarily. */
  private void enterImmersive() {
    View d = getWindow().getDecorView();
    d.setSystemUiVisibility(
        View.SYSTEM_UI_FLAG_LAYOUT_STABLE
        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
        | View.SYSTEM_UI_FLAG_FULLSCREEN
        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
  }

  @Override
  public void onWindowFocusChanged(boolean hasFocus) {
    super.onWindowFocusChanged(hasFocus);
    /* Immersive mode is cleared when focus returns (e.g. after the soft keyboard
     * or a system dialog); re-apply it. */
    if (hasFocus) {
      enterImmersive();
    }
  }

  /* Blender runs the extension command line tool as a subprocess, so
   * sys.executable has to be real. The interpreter ships in the native library
   * directory because the runtime payload lands in the app's data directory,
   * which is mounted noexec from API 29 on, and Blender looks for it under
   * <python>/bin, so the two are linked here.
   *
   * Redone on every launch: nativeLibraryDir carries a hash that changes when
   * the app is updated, which would leave the link dangling. */
  private void setUpPythonInterpreter() {
    File pythonHome = new File(getFilesDir(), "blender/" + VERSION + "/python");
    if (!pythonHome.isDirectory()) {
      return;
    }
    try {
      File interpreter = new File(getApplicationInfo().nativeLibraryDir, PYTHON_BIN_LIB);
      if (!interpreter.isFile()) {
        return;
      }
      File binDir = new File(pythonHome, "bin");
      binDir.mkdirs();
      File link = new File(binDir, "python" + PYTHON_VERSION);
      /* delete() rather than exists(): a dangling symlink reads as absent but
       * still makes symlink() fail with EEXIST. */
      link.delete();
      Os.symlink(interpreter.getAbsolutePath(), link.getAbsolutePath());

      /* A child process gets none of Blender's Python configuration, so it
       * would compute its prefix from the interpreter's own location, the
       * library directory, which holds no standard library. Blender's embedded
       * interpreter is unaffected: it runs an isolated config that ignores
       * PYTHONHOME and sets its home explicitly. */
      Os.setenv("PYTHONHOME", pythonHome.getAbsolutePath(), true);

      /* PYTHONHOME alone is not enough. The extension system passes
       * bpy.app.python_args, which is ("-I",), so the child starts isolated:
       * that implies -E and therefore ignores PYTHONHOME. It then resolves the
       * symlink back to the library directory and dies with "Failed to import
       * encodings module" before running a line.
       *
       * pyvenv.cfg is the way out. CPython reads it beside the executable or
       * one level up and -E does not suppress it, which is exactly how a
       * virtualenv's symlinked interpreter finds its base. The path is only
       * known at runtime, so it is written here rather than shipped. */
      writeText(new File(pythonHome, "pyvenv.cfg"),
          "home = " + binDir.getAbsolutePath() + "\n"
              + "include-system-site-packages = true\n"
              + "version = " + PYTHON_FULL_VERSION + "\n");

      /* A child is a plain exec outside the app's linker namespace, so it
       * resolves "libcrypto.so" against the system paths and finds Android's
       * BoringSSL, which does not export what the bundled _ssl module needs.
       * Naming the library directory first puts the real OpenSSL ahead of it.
       * The app's own libraries are already loaded by this point, so this only
       * affects the extension system's subprocesses. */
      Os.setenv("LD_LIBRARY_PATH", getApplicationInfo().nativeLibraryDir, true);

      /* Blender sets this itself only for a portable install, which an APK is
       * not, so OpenSSL would look for certificates in the path it was
       * configured with on the build machine. */
      File certs = new File(pythonHome,
          "lib/python" + PYTHON_VERSION + "/site-packages/certifi/cacert.pem");
      if (certs.isFile()) {
        Os.setenv("SSL_CERT_FILE", certs.getAbsolutePath(), true);
      }
    }
    catch (Exception ex) {
      /* Not fatal: everything except online extensions works without it. */
      Log.w(TAG, "python interpreter setup failed", ex);
    }
  }

  private static String readText(File f) {
    InputStream in = null;
    try {
      in = new java.io.FileInputStream(f);
      byte[] buffer = new byte[64];
      int n = in.read(buffer);
      return n > 0 ? new String(buffer, 0, n, "UTF-8").trim() : "";
    }
    catch (Exception ex) {
      return "";
    }
    finally {
      if (in != null) {
        try {
          in.close();
        }
        catch (Exception ignored) {
        }
      }
    }
  }

  private static void deleteTree(File f) {
    File[] children = f.listFiles();
    if (children != null) {
      for (File child : children) {
        deleteTree(child);
      }
    }
    f.delete();
  }

  private static void writeText(File f, String text) {
    OutputStream out = null;
    try {
      out = new FileOutputStream(f);
      out.write(text.getBytes("UTF-8"));
    }
    catch (Exception ex) {
      Log.w(TAG, "could not write " + f, ex);
    }
    finally {
      if (out != null) {
        try {
          out.close();
        }
        catch (Exception ignored) {
        }
      }
    }
  }

  /* Everything Blender prints is copied to this file, because logcat needs adb
   * and someone reporting a failure usually cannot run it. Picked here rather
   * than in native code so the directory is created and tested for real, and so
   * the user can be told where to find it. */
  private void chooseLogPath() {
    File[] candidates = {
        Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS),
        Environment.getExternalStorageDirectory(),
        getExternalFilesDir(null),
    };
    for (File dir : candidates) {
      if (dir == null) {
        continue;
      }
      /* Existence is not enough: shared storage is unwritable until the
       * all-files permission is granted, and that fails at open, not here. */
      dir.mkdirs();
      File candidate = new File(dir, "blender-startup.log");
      try (FileOutputStream probe = new FileOutputStream(candidate)) {
        logPath = candidate.getAbsolutePath();
        break;
      }
      catch (Exception ignored) {
        /* Try the next one. */
      }
    }
    if (logPath != null) {
      nativeSetLogPath(logPath);
      publishOutputDir(new File(logPath).getParentFile());
    }
  }

  /* Renders aimed at the factory "/tmp/" output land here, next to the log, because the
   * probe above has just proven the folder writable and a file manager can reach it. */
  private void publishOutputDir(File parent) {
    File output = new File(parent, "Blender");
    output.mkdirs();
    try {
      Os.setenv("BLENDER_ANDROID_OUTPUT_DIR", output.getAbsolutePath(), true);
    }
    catch (Exception ex) {
      Log.w(TAG, "render output folder unavailable", ex);
    }
  }

  private void announceLogPath() {
    final String message = (logPath != null) ? "Log: " + logPath :
                                               "No writable location for the log";
    runOnUiThread(() -> Toast.makeText(this, message, Toast.LENGTH_LONG).show());
  }

  private void extractRuntimeIfNeeded() {
    File root = new File(getFilesDir(), "blender/" + VERSION);
    File marker = new File(root, ".installed-" + VERSION);

    /* Keyed on the install time rather than the version: the payload changes
     * with every build during development, and a marker that only records the
     * version leaves the previous runtime in place, so a reinstalled APK runs
     * yesterday's scripts against today's binary. */
    long stamp;
    try {
      stamp = getPackageManager().getPackageInfo(getPackageName(), 0).lastUpdateTime;
    }
    catch (Exception ex) {
      stamp = 0;
    }
    String want = Long.toString(stamp);

    if (marker.isFile() && want.equals(readText(marker))) {
      return;
    }
    deleteTree(root);
    root.mkdirs();
    try (InputStream is = getAssets().open(RUNTIME_ZIP, AssetManager.ACCESS_STREAMING);
         ZipInputStream zis = new ZipInputStream(is)) {
      ZipEntry e;
      byte[] buf = new byte[65536];
      while ((e = zis.getNextEntry()) != null) {
        File out = new File(root, e.getName());
        if (e.isDirectory()) {
          out.mkdirs();
          continue;
        }
        File parent = out.getParentFile();
        if (parent != null) {
          parent.mkdirs();
        }
        try (OutputStream os = new FileOutputStream(out)) {
          int n;
          while ((n = zis.read(buf)) > 0) {
            os.write(buf, 0, n);
          }
        }
      }
      writeText(marker, want);
    }
    catch (Exception ex) {
      throw new RuntimeException("Failed to extract Blender runtime", ex);
    }
  }

  /* Called from native (popupOnScreenKeyboard). */
  public void showKeyboard() {
    runOnUiThread(() -> {
      inputView.setFocusableInTouchMode(true);
      inputView.requestFocus();
      InputMethodManager imm = (InputMethodManager)getSystemService(Context.INPUT_METHOD_SERVICE);
      imm.showSoftInput(inputView, InputMethodManager.SHOW_IMPLICIT);
    });
  }

  /* Called from native (hideOnScreenKeyboard). */
  public void hideKeyboard() {
    runOnUiThread(() -> {
      InputMethodManager imm = (InputMethodManager)getSystemService(Context.INPUT_METHOD_SERVICE);
      imm.hideSoftInputFromWindow(inputView.getWindowToken(), 0);
    });
  }

  /** Invisible view whose InputConnection captures IME text. */
  private class InputView extends View {
    InputView(Context context) {
      super(context);
      setFocusable(true);
      setFocusableInTouchMode(true);
    }

    @Override
    public boolean onCheckIsTextEditor() {
      return true;
    }

    @Override
    public InputConnection onCreateInputConnection(EditorInfo outAttrs) {
      outAttrs.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
      outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;

      return new BaseInputConnection(this, false) {
        /* The word the IME is still composing. Soft keyboards send no key events for
         * ordinary characters: they call setComposingText() per keystroke with the
         * whole word so far and commitText() only when it is finished. Blender has no
         * composing text, so the word is mirrored into the field as it changes;
         * without this, letters only arrive when a suggestion is picked. */
        private String composing = "";

        /** Makes the field show `text` where it currently shows `composing`. */
        private void replaceComposing(String text) {
          int common = 0;
          final int max = Math.min(composing.length(), text.length());
          while (common < max && composing.charAt(common) == text.charAt(common)) {
            common++;
          }
          /* Never split a surrogate pair: half of one is not valid UTF-8 in GHOST. */
          if (common > 0 && common < text.length() &&
              Character.isLowSurrogate(text.charAt(common)))
          {
            common--;
          }
          /* One delete on Blender's side removes one code point. */
          final int stale = composing.codePointCount(common, composing.length());
          for (int i = 0; i < stale; i++) {
            nativeOnKey(KeyEvent.KEYCODE_DEL, KeyEvent.ACTION_DOWN, 0);
            nativeOnKey(KeyEvent.KEYCODE_DEL, KeyEvent.ACTION_UP, 0);
          }
          if (common < text.length()) {
            nativeOnCommitText(text.substring(common));
          }
          composing = text;
        }

        @Override
        public boolean setComposingText(CharSequence text, int newCursorPosition) {
          replaceComposing(text.toString());
          return true;
        }

        @Override
        public boolean finishComposingText() {
          /* Already in the field as typed. */
          composing = "";
          return true;
        }

        @Override
        public boolean commitText(CharSequence text, int newCursorPosition) {
          /* Usually the composition unchanged, but autocorrect and suggestions commit
           * something different; diffing covers both. */
          replaceComposing(text.toString());
          composing = "";
          return true;
        }

        @Override
        public boolean sendKeyEvent(KeyEvent event) {
          composing = "";
          nativeOnKey(event.getKeyCode(), event.getAction(), event.getMetaState());
          return true;
        }

        @Override
        public boolean deleteSurroundingText(int beforeLength, int afterLength) {
          composing = "";
          for (int i = 0; i < beforeLength; i++) {
            nativeOnKey(KeyEvent.KEYCODE_DEL, KeyEvent.ACTION_DOWN, 0);
            nativeOnKey(KeyEvent.KEYCODE_DEL, KeyEvent.ACTION_UP, 0);
          }
          return true;
        }
      };
    }
  }
}

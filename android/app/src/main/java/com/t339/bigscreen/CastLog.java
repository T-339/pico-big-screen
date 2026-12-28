package com.t339.bigscreen;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.io.FileWriter;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * Small persistent log of phone casting, so problems can be diagnosed later without a laptop:
 * /sdcard/Android/data/com.t339.bigscreen/files/cast_log.txt (readable through Pico Bridge).
 * Keeps the file under ~200 KB by starting a fresh one (the previous is kept as cast_log_old.txt).
 */
final class CastLog {
    private static final String TAG = "BigScreenCast";
    private static final long MAX_BYTES = 200_000;
    private static File file;

    static synchronized void init(Context c) {
        File dir = c.getExternalFilesDir(null);
        if (dir == null) return;
        file = new File(dir, "cast_log.txt");
        add("---- Big Screen started (" + versionOf(c) + ") ----");
    }

    private static String versionOf(Context c) {
        try { return c.getPackageManager().getPackageInfo(c.getPackageName(), 0).versionName; }
        catch (Exception e) { return "?"; }
    }

    static synchronized void add(String line) {
        Log.i(TAG, line);
        if (file == null) return;
        try {
            if (file.length() > MAX_BYTES) {
                File old = new File(file.getParentFile(), "cast_log_old.txt");
                old.delete();
                file.renameTo(old);
            }
            String ts = new SimpleDateFormat("dd MMM HH:mm:ss.SSS", Locale.UK).format(new Date());
            try (FileWriter w = new FileWriter(file, true)) { w.write(ts + "  " + line + "\n"); }
        } catch (Exception e) {
            Log.w(TAG, "cast log write failed", e);
        }
    }

    static void add(String what, Throwable t) {
        add(what + ": " + t.getClass().getSimpleName() + (t.getMessage() != null ? " - " + t.getMessage() : ""));
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.util.Log;

import java.io.BufferedReader;
import java.io.BufferedOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.PrintWriter;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/**
 * The debug build's logs (DebugFlags.DEBUG): where they go is a folder the user chooses on the
 * first open (a document tree, kept across launches), and into it go this app's logcat as it
 * runs, an archive of everything LogShare collects every so often and when something crashes
 * uncaught (with the crash itself), so the logs can be sent for debugging. A release build has
 * none of this: DebugFlags.DEBUG is false and every entry here is out of the way.
 */
final class DebugLogs {
    private static final String TAG = "iDroidDebug";
    private static final int PICK = 0x4445;  // the folder pick's request code
    private static final String PREFS = "debuglogs";
    private static final String KEY_TREE = "tree";
    private static final String KEY_FILES = "files";  // what was made, oldest first: name, tab, uri
    private static final int MAX_FILES = 30;  // the folder is kept to this many files
    private static final long LOGCAT_MAX = 16L << 20;  // one logcat file's size, then the next
    private static final long BUNDLE_EVERY_MS = 10L * 60 * 1000;  // an archive every ten minutes

    private static volatile boolean running;
    private static volatile Uri tree;
    private static Thread.UncaughtExceptionHandler prevHandler;

    private DebugLogs() {}

    private static SharedPreferences prefs(Context c) {
        return c.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** Whether a folder was chosen (and so logs are, or will be, written to it). */
    static boolean hasTree(Context c) {
        String s = prefs(c).getString(KEY_TREE, null);
        return s != null && !s.isEmpty();
    }

    /** The first open of a debug build: ask where the logs go. */
    static void pick(Activity a) {
        try {
            Intent pick = new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE)
                    .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                            | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            a.startActivityForResult(pick, PICK);
        } catch (Throwable e) {
            Log.w(TAG, "cannot open the folder picker", e);
        }
    }

    /** The folder's pick came back: keep its permission, and begin capturing. */
    static void onPicked(Activity a, int requestCode, Intent data) {
        if (requestCode != PICK || data == null || data.getData() == null) return;
        try {
            Uri uri = data.getData();
            try {
                a.getContentResolver().takePersistableUriPermission(uri,
                        Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                                | Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION);
            } catch (Throwable e) {
                Log.w(TAG, "cannot keep the folder's permission (logs last for this run only)", e);
            }
            prefs(a).edit().putString(KEY_TREE, uri.toString()).apply();
            tree = uri;
            Log.i(TAG, "logs will go to " + uri);
            start(a.getApplicationContext());
        } catch (Throwable e) {
            Log.w(TAG, "could not begin capturing logs", e);
        }
    }

    /** Set the crash handler, and where a folder is already chosen, begin capturing. */
    static void init(Context c) {
        if (!DebugFlags.DEBUG) return;
        try {
            if (prevHandler == null) prevHandler = Thread.getDefaultUncaughtExceptionHandler();
            Thread.setDefaultUncaughtExceptionHandler((t, e) -> crash(c.getApplicationContext(), t, e));
            String s = prefs(c).getString(KEY_TREE, null);
            if (s != null && !s.isEmpty()) {
                tree = Uri.parse(s);
                Log.i(TAG, "debug build: capturing logs to " + tree);
                start(c.getApplicationContext());
            }
        } catch (Throwable e) {
            Log.w(TAG, "DebugLogs.init", e);
        }
    }

    /** Begin the logcat stream and the archives, where a folder is chosen. */
    static synchronized void start(Context c) {
        if (!DebugFlags.DEBUG || tree == null || running) return;
        running = true;
        Thread logcat = new Thread(() -> streamLogcat(c), "debuglogcat");
        logcat.setDaemon(true);
        logcat.start();
        Thread bundles = new Thread(() -> bundleLoop(c), "debugbundles");
        bundles.setDaemon(true);
        bundles.start();
    }

    /** This app's logcat, as it runs, into the folder, a file each LOGCAT_MAX bytes. */
    private static void streamLogcat(Context c) {
        Process p = null;
        try {
            p = new ProcessBuilder("logcat", "-v", "threadtime").redirectErrorStream(true).start();
            BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()), 16384);
            OutputStream out = null;
            long written = 0;
            String line;
            while (running && (line = r.readLine()) != null) {
                if (out == null || written >= LOGCAT_MAX) {
                    if (out != null) try { out.close(); } catch (Exception ignore) { }
                    Uri doc = createDoc(c, "logcat-" + stamp() + ".log", "text/plain");
                    out = doc == null ? null
                            : new BufferedOutputStream(c.getContentResolver().openOutputStream(doc), 64 << 10);
                    written = 0;
                    if (out == null) {  // the folder is gone, or will not take a file
                        Log.w(TAG, "logcat stream stopped: cannot write to the folder");
                        break;
                    }
                }
                try {
                    byte[] b = (line + "\n").getBytes(StandardCharsets.UTF_8);
                    out.write(b);
                    written += b.length;
                } catch (Exception e) {
                    Log.w(TAG, "cannot write the logcat stream; stopped", e);
                    break;
                }
            }
            if (out != null) try { out.close(); } catch (Exception ignore) { }
        } catch (Throwable e) {
            Log.w(TAG, "the logcat stream ended", e);
        } finally {
            if (p != null) p.destroy();
        }
    }

    /** An archive of everything (LogShare) at once, and every BUNDLE_EVERY_MS. */
    private static void bundleLoop(Context c) {
        while (running) {
            try {
                Thread.sleep(BUNDLE_EVERY_MS);
            } catch (InterruptedException e) {
                return;
            }
            if (!running) return;
            bundle(c, "bundle");
        }
    }

    /** An uncaught exception: written fast (just the stack, no heavy archive) so the old handler still runs. */
    private static void crash(Context c, Thread t, Throwable e) {
        try {
            if (tree != null) {
                java.io.StringWriter s = new java.io.StringWriter();
                s.append("Uncaught exception on ").append(t.getName()).append('\n');
                s.append(new Date().toString()).append('\n');
                try {
                    s.append(SettingsActivity.device(c)).append('\n');
                } catch (Throwable ignore) { }
                e.printStackTrace(new PrintWriter(s));
                write(c, "crash-" + stamp() + ".log", "text/plain", s.toString().getBytes(StandardCharsets.UTF_8));
            }
        } catch (Throwable ignore) {  // the crash must still reach the old handler
        }
        if (prevHandler != null) {
            try { prevHandler.uncaughtException(t, e); } catch (Throwable ignore) { }
        }
    }

    // --- into the folder (a document tree; no AndroidX: DocumentsContract and ContentResolver) ---

    /** LogShare's archive, copied into the folder under name-prefix. */
    private static void bundle(Context c, String prefix) {
        try {
            File zip = LogShare.collect(c);
            Uri doc = createDoc(c, prefix + "-" + stamp() + ".zip", "application/zip");
            if (doc == null) return;
            try (InputStream in = new FileInputStream(zip);
                 OutputStream out = c.getContentResolver().openOutputStream(doc)) {
                byte[] buf = new byte[64 << 10];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            }
        } catch (Throwable e) {
            Log.w(TAG, "cannot write a " + prefix + " archive", e);
        }
    }

    private static void write(Context c, String name, String mime, byte[] b) {
        try {
            Uri doc = createDoc(c, name, mime);
            if (doc == null) return;
            try (OutputStream out = c.getContentResolver().openOutputStream(doc)) {
                out.write(b);
            }
        } catch (Throwable e) {
            Log.w(TAG, "cannot write " + name, e);
        }
    }

    /** A file made in the folder, kept in what was made so the oldest can be deleted. */
    private static Uri createDoc(Context c, String name, String mime) {
        if (tree == null) return null;
        try {
            Uri doc = DocumentsContract.createDocument(c.getContentResolver(), tree, mime, name);
            if (doc != null) track(c, name, doc);
            return doc;
        } catch (Throwable e) {
            Log.w(TAG, "cannot create " + name + " in " + tree, e);
            return null;
        }
    }

    /** Remember a file made; delete the oldest once more than MAX_FILES are there. */
    private static synchronized void track(Context c, String name, Uri doc) {
        SharedPreferences p = prefs(c);
        List<String> lines = new ArrayList<>();
        String all = p.getString(KEY_FILES, "");
        for (String s : all.split("\n")) if (!s.isEmpty()) lines.add(s);
        lines.add(name + "\t" + doc);
        while (lines.size() > MAX_FILES) {
            String old = lines.remove(0);
            String[] parts = old.split("\t", 2);
            if (parts.length == 2)
                try {
                    DocumentsContract.deleteDocument(c.getContentResolver(), Uri.parse(parts[1]));
                } catch (Throwable ignore) { }  // already gone, say
        }
        StringBuilder s = new StringBuilder();
        for (String line : lines) s.append(line).append('\n');
        p.edit().putString(KEY_FILES, s.toString()).apply();
    }

    private static String stamp() {
        return new SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.ROOT).format(new Date());
    }
}
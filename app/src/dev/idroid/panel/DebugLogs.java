// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.ActivityManager;
import android.app.ApplicationExitInfo;
import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.SystemClock;
import android.util.Log;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.BufferedWriter;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.OutputStreamWriter;
import java.io.PrintWriter;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

/**
 * The debug build's logs (DebugFlags.DEBUG): everything goes to the app's own folder
 * (Android/data/&lt;pkg&gt;/files/), no folder pick, no MediaStore, no SAF. On Android 17 the
 * alternatives are all dead ends, proven by runs: MediaStore inserts into the public volumes
 * are blocked for this app, a document tree's permission does not persist across launches, and
 * createDocument at a tree's root URI fails with "Invalid URI". The app's own folder needs no
 * permission at all, so it is the one place a write always works, and it is where the user can
 * reach the files (a file manager shows Android/data, and Settings → Share logs zips everything).
 *
 * Into it go: the live log (idroid-live.log, appended per run, flushed line by line, so it is
 * seen as it runs and outlives a crash), this app's logcat in full (capped) with only interesting
 * lines also forwarded to the live log, a tail watch of ikernel.log that forwards the guest
 * kernel's crash and restart words, a canary heartbeat per run, Java crash reports, a report of
 * how the last run ended (ApplicationExitInfo), and a LogShare archive every so often. The
 * artifacts are pruned to MAX_FILES; the live log rotates itself past LIVE_MAX. A release build
 * has none of this: DebugFlags.DEBUG is false and every entry here is out of the way.
 */
final class DebugLogs {
    private static final String TAG = "iDroidDebug";
    private static final String PREFS = "debuglogs";
    private static final String KEY_LAST_EXIT = "lastexit";  // the last exit reported, so each is said once
    private static final int MAX_FILES = 30;  // the folder's artifacts are kept to this many, oldest first
    private static final long LOGCAT_MAX = 16L << 20;  // one logcat file's size, then it stops growing
    private static final int LOGCAT_FORWARD_MAX = 300;  // logcat lines a run forwards to the live log, at most
    private static final int KERNEL_FORWARD_MAX = 25;  // ikernel.log lines a poll forwards to the live log, at most
    private static final long BUNDLE_EVERY_MS = 10L * 60 * 1000;  // an archive every ten minutes
    private static final String[] KEEP_PREFIXES = {"alive-", "exit-", "crash-", "logcat-", "bundle-", "idroid-logs-"};

    private static volatile boolean running;
    private static Thread.UncaughtExceptionHandler prevHandler;
    private static volatile boolean started;  // earlyStart has run, so the activity's init is then a no-op
    private static volatile long bootT0;  // the boot timeline's t0 (uptime millis), for bootMark()
    // The live log: one file in the app's own folder, appended per run, written and flushed line
    // by line, so it is seen as it runs and outlives a crash (a native crash leaves no Java trace,
    // but this file already holds every line up to it).
    private static final String LIVE_NAME = "idroid-live.log";
    private static final long LIVE_MAX = 4L << 20;  // past this the live log is rotated to .old once
    private static OutputStream liveOut;
    private static boolean liveTried;
    private static final Object liveLock = new Object();

    private DebugLogs() {}

    private static SharedPreferences prefs(Context c) {
        return c.getApplicationContext().getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** The app's own external folder: no permission, no provider, and on Android 17 the only place
     *  this app's writes are known to work. Falls back to the internal files dir if there is none. */
    private static File dir(Context c) {
        File d = c.getApplicationContext().getExternalFilesDir(null);
        if (d == null) d = c.getApplicationContext().getFilesDir();
        if (!d.exists()) d.mkdirs();
        return d;
    }

    /** The activity's hook: earlyStart has likely run already, so this mostly says where onCreate got to. */
    static void init(Context c) {
        if (!DebugFlags.DEBUG) return;
        earlyStart(c);
        live("MainActivity.onCreate");
    }

    /**
     * As early as the process runs (Application.onCreate, before any activity): the live log, the
     * canary, the crash handler, the log streams, and how the last run ended. Idempotent, so the
     * activity calls it too. Even a crash before the first screen is seen leaves its trace here.
     */
    static void earlyStart(Context c) {
        if (!DebugFlags.DEBUG || started) return;
        started = true;
        Context app = c.getApplicationContext();
        try {
            liveStart(app);
            heartbeat(app);  // a canary: if it is in the folder, the folder takes files and this far was reached
            if (prevHandler == null) prevHandler = Thread.getDefaultUncaughtExceptionHandler();
            Thread.setDefaultUncaughtExceptionHandler((t, e) -> crash(app, t, e));
            start(app);
            exitInfo(app);  // how the last run ended: a native crash or an ANR leaves no Java trace, but the system remembers
        } catch (Throwable e) {
            Log.w(TAG, "DebugLogs.earlyStart", e);
            live("earlyStart failed: " + e);
        }
    }

    /** Start the log streams. No folder pick gates anything: it is all the app's own folder now. */
    static void start(Context c) {
        if (!DebugFlags.DEBUG || running) return;
        running = true;
        Log.i(TAG, "debug build: capturing logs to " + dir(c));
        Thread cat = new Thread(() -> streamLogcat(c), "debug-logcat");
        cat.setDaemon(true);
        cat.start();
        Thread kw = new Thread(() -> watchKernel(c), "debug-kernel");
        kw.setDaemon(true);
        kw.start();
        Thread bl = new Thread(() -> bundleLoop(c), "debug-bundle");
        bl.setDaemon(true);
        bl.start();
    }

    // --- the boot timeline: bootStart() at the boot's beginning, bootMark() at each of its steps,
    // so a slow boot says which step was slow instead of only that it was ---

    /** Mark the boot's t0; every bootMark() then says how long the boot has taken to get there. */
    static void bootStart() {
        bootT0 = SystemClock.uptimeMillis();
        live("boot timeline: t0");
    }

    /** One point of the boot timeline, in millis since bootStart(). Cheap and never throws, so it
     *  sits inside Kernel.boot, GuestFiles and Gpu without any risk to the boot itself. A no-op
     *  when no boot was started through the activity (a probe, say) or in a release build. */
    static void bootMark(String what) {
        try {
            long t0 = bootT0;
            if (t0 == 0) return;
            live("boot+" + (SystemClock.uptimeMillis() - t0) + "ms: " + what);
        } catch (Throwable ignore) { }
    }

    // --- the live log ---

    /** One line to the live log: appended and flushed, so it is seen as it runs. Never throws. */
    static void live(String line) {
        synchronized (liveLock) {
            if (liveOut == null) return;
            try {
                liveOut.write((line + "\n").getBytes(StandardCharsets.UTF_8));
                liveOut.flush();
            } catch (Throwable e) {
                Log.w(TAG, "live log write failed", e);
            }
        }
    }

    /** A short on-screen note: the run can be seen even where no file can be written. Posted to the
     *  main thread, so it is safe from the log streams' own threads, which have no looper. */
    private static void note(Context c, String msg) {
        try {
            new android.os.Handler(android.os.Looper.getMainLooper()).post(
                    () -> Toast.makeText(c.getApplicationContext(), msg, Toast.LENGTH_LONG).show());
        } catch (Throwable ignore) { }
    }

    /** Open the live log in the app's own folder and write the first lines. Once per process. */
    private static void liveStart(Context c) {
        synchronized (liveLock) {
            if (liveOut != null || liveTried) return;
            liveTried = true;
            try {
                File f = new File(dir(c), LIVE_NAME);
                if (f.length() > LIVE_MAX) {  // rotate: one old generation is kept, then dropped
                    File old = new File(dir(c), LIVE_NAME + ".old");
                    old.delete();
                    f.renameTo(old);
                }
                liveOut = new FileOutputStream(f, true);  // append: runs pile up in one file
                live("=== iDroid debug run " + new Date() + " ===");
                live("build " + buildName(c) + ", Android " + Build.VERSION.RELEASE + " (SDK " + Build.VERSION.SDK_INT + ")");
                live("live log: " + f + "   (all debug files live in Android/data/" + c.getPackageName() + "/files/; Settings → Share logs zips them)");
                Log.i(TAG, "live log at " + f);
            } catch (Throwable e) {
                Log.w(TAG, "live log start", e);
                liveOut = null;
                note(c, "实时日志打开失败: " + e);
            }
        }
    }

    // --- logcat: the whole ring buffer to a file, only interesting lines to the live log ---

    /** This app's logcat from the whole ring buffer (history included) into a file of the app's own
     *  folder, capped at LOGCAT_MAX; lines worth seeing also go to the live log, so that one stays
     *  readable. When a run ends badly, the file holds everything up to it. */
    private static void streamLogcat(Context c) {
        Process p = null;
        try {
            p = new ProcessBuilder("logcat", "-v", "threadtime").redirectErrorStream(true).start();
            File out = new File(dir(c), "logcat-" + stamp() + ".log");
            BufferedWriter w = new BufferedWriter(new OutputStreamWriter(new FileOutputStream(out), StandardCharsets.UTF_8));
            BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8));
            String line;
            long written = 0;
            int forwarded = 0;
            while (running && (line = r.readLine()) != null) {
                if (written < LOGCAT_MAX) {
                    w.write(line);
                    w.write('\n');
                    written += line.length() + 1L;
                }
                if (forwarded < LOGCAT_FORWARD_MAX && interesting(line)) {
                    live("[logcat] " + line);
                    forwarded++;
                }
            }
            w.flush();
            w.close();
        } catch (Throwable e) {
            if (running) Log.w(TAG, "logcat stream ended", e);
        } finally {
            if (p != null) p.destroy();
        }
    }

    /** The lines worth the live log's room: crashes, ANRs, deaths, signals, tombstones, the panel's
     *  surface trouble, and anything naming this app or its process. */
    private static boolean interesting(String line) {
        return line.contains("F DEBUG") || line.contains("AndroidRuntime") || line.contains("ANR ")
                || line.contains("has died") || line.contains("SIGSEGV") || line.contains("SIGABRT")
                || line.contains("signal ") || line.contains("tombstone") || line.contains("Force finishing")
                || line.contains("am_crash") || line.contains("am_anr") || line.contains("am_proc_died")
                || line.contains("SurfaceView") || line.contains("BufferQueue") || line.contains("libc")
                || line.contains("idroid.mtk");
    }

    // --- the guest kernel's own word: ikernel.log, tailed ---

    /** Tail ikernel.log (the guest kernel's output, truncated by each boot) into the live log: the
     *  guest side's crashes, aborts and restart loops, which no Java trace shows. The first open
     *  skips the previous boot's history — unless the file was not there when the watcher began,
     *  which means all of it is this boot's. A shrink under the read position is a new boot
     *  (the file was truncated), and then it is read from its start. Never throws: the watcher's
     *  own trouble must not take the run with it. */
    private static void watchKernel(Context c) {
        final String[] words = {"guest breakpoint", "exits, status", "panic", "abort", "crash", "exc_",
                "trace/bpt", "assert", "fatal", "segmentation", "signal ", "launchd", "springboard", "backboardd"};
        boolean fresh = !new File(Kernel.home(c), "ikernel.log").exists();
        long pos = -1;  // -1 until the first open
        while (running) {
            try {
                File log = new File(Kernel.home(c), "ikernel.log");
                if (log.exists()) {
                    long len = log.length();
                    if (pos < 0) {
                        pos = fresh ? 0 : len;
                        live("[kernel] watching ikernel.log from byte " + pos
                                + (fresh ? " (new file: this boot from its start)" : " (previous boot's history skipped)"));
                    } else if (len < pos) {
                        pos = 0;  // truncated: a new boot began, and the file is that boot's from byte 0
                        live("[kernel] ikernel.log restarted — a new boot");
                    }
                    if (len > pos) {
                        long from = pos;
                        StringBuilder sb = new StringBuilder();
                        try (RandomAccessFile r = new RandomAccessFile(log, "r")) {
                            r.seek(pos);
                            byte[] buf = new byte[8192];
                            int n;
                            while ((n = r.read(buf)) > 0) sb.append(new String(buf, 0, n, StandardCharsets.ISO_8859_1));
                        }
                        String text = sb.toString();
                        int cut = text.lastIndexOf('\n');  // an unfinished last line waits for its rest
                        String[] lines = cut < 0 ? new String[0] : text.substring(0, cut).split("\n");
                        if (cut >= 0) pos = from + cut + 1;
                        int forwarded = 0;
                        for (String line : lines) {
                            if (forwarded >= KERNEL_FORWARD_MAX) {
                                live("[kernel] ... more matching lines held back this poll");
                                break;
                            }
                            String lower = line.toLowerCase(Locale.ROOT);
                            for (String w : words) {
                                if (lower.contains(w)) {
                                    live("[kernel] " + (line.length() > 300 ? line.substring(0, 300) : line));
                                    forwarded++;
                                    break;
                                }
                            }
                        }
                    }
                }
                Thread.sleep(3000);
            } catch (InterruptedException e) {
                return;
            } catch (Throwable e) {
                Log.w(TAG, "kernel watcher", e);
                try {
                    Thread.sleep(3000);
                } catch (InterruptedException ie) {
                    return;
                }
            }
        }
    }

    // --- the archive: LogShare's ZIP, kept in the app's own folder ---

    /** An archive every BUNDLE_EVERY_MS, so a run that dies suddenly still leaves a recent ZIP. */
    private static void bundleLoop(Context c) {
        while (running) {
            try {
                Thread.sleep(BUNDLE_EVERY_MS);
            } catch (InterruptedException e) {
                return;
            }
            if (running) bundle(c, "bundle");
        }
    }

    /** LogShare's archive, copied into the app's own folder under name-prefix. */
    private static void bundle(Context c, String prefix) {
        try {
            File zip = LogShare.collect(c);
            if (zip == null || !zip.exists()) {
                live(prefix + ": LogShare collected nothing");
                return;
            }
            File dst = new File(dir(c), prefix + "-" + stamp() + ".zip");
            try (InputStream in = new FileInputStream(zip);
                 FileOutputStream out = new FileOutputStream(dst)) {
                byte[] buf = new byte[64 << 10];
                for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
            }
            zip.delete();  // the collection dir keeps one archive at a time; this copy is the keeper
            live(prefix + " archive: " + dst.getName() + " (" + dst.length() + " bytes)");
        } catch (Throwable e) {
            Log.w(TAG, "cannot write a " + prefix + " archive", e);
            live(prefix + " failed: " + e);
        }
    }

    // --- what a run leaves behind when it ends badly ---

    /** An uncaught exception: written fast (just the stack, no heavy archive) so the old handler still runs. */
    private static void crash(Context c, Thread t, Throwable e) {
        try {
            java.io.StringWriter s = new java.io.StringWriter();
            s.append("Uncaught exception on ").append(t.getName()).append('\n');
            s.append(new Date().toString()).append('\n');
            try {
                s.append(SettingsActivity.device(c)).append('\n');
            } catch (Throwable ignore) { }
            e.printStackTrace(new PrintWriter(s));
            live("=== JAVA CRASH on " + t.getName() + " ===\n" + s);  // the live log keeps it even if nothing else can be written
            write(c, "crash-" + stamp() + ".log", s.toString().getBytes(StandardCharsets.UTF_8));
        } catch (Throwable ignore) {  // the crash must still reach the old handler
        }
        if (prevHandler != null) {
            try { prevHandler.uncaughtException(t, e); } catch (Throwable ignore) { }
        }
    }

    /** A canary at the start of every run: if it is in the folder, the folder takes files and this far was reached. */
    private static void heartbeat(Context c) {
        try {
            StringBuilder s = new StringBuilder();
            s.append("iDroid debug build started\n");
            s.append(new Date().toString()).append('\n');
            s.append("Android ").append(Build.VERSION.RELEASE).append(" (SDK ").append(Build.VERSION.SDK_INT).append(")\n");
            s.append("build: ").append(buildName(c)).append('\n');
            s.append("log dir: ").append(dir(c)).append('\n');
            write(c, "alive-" + stamp() + ".txt", s.toString().getBytes(StandardCharsets.UTF_8));
        } catch (Throwable ignore) { }
    }

    /** Which build this is, for the canary and the exit report. */
    private static String buildName(Context c) {
        try {
            android.content.pm.PackageInfo p = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return p.versionName + " (code " + p.versionCode + ")";
        } catch (Throwable e) {
            return "?";
        }
    }

    /**
     * How the last run ended, per the system's own record (ApplicationExitInfo, Android 11+): a
     * native crash, an ANR, a signal or a low-memory kill leaves no Java trace and so no crash
     * log, but the system remembers each past exit. Reported once each, so it can be sent for
     * debugging. On the run after a crash, this is what says why.
     */
    private static void exitInfo(Context c) {
        if (Build.VERSION.SDK_INT < 30) return;
        Thread t = new Thread(() -> {
            try {
                ActivityManager am = (ActivityManager) c.getSystemService(Context.ACTIVITY_SERVICE);
                if (am == null) return;
                List<ApplicationExitInfo> infos =
                        am.getHistoricalProcessExitReasons(c.getPackageName(), android.os.Process.myUid() / 100000, 8);
                if (infos == null) return;
                long last = 0;
                try { last = Long.parseLong(prefs(c).getString(KEY_LAST_EXIT, "0")); } catch (Throwable ignore) { }
                for (ApplicationExitInfo info : infos) {
                    long when = info.getTimestamp();
                    if (when <= last) continue;  // said before, or older than the last said
                    int reason = info.getReason();
                    if (reason == ApplicationExitInfo.REASON_EXIT_SELF
                            || reason == ApplicationExitInfo.REASON_USER_REQUESTED
                            || reason == ApplicationExitInfo.REASON_USER_STOPPED) continue;  // a plain close
                    reportExit(c, info);
                    last = when;
                    prefs(c).edit().putString(KEY_LAST_EXIT, Long.toString(last)).apply();
                }
            } catch (Throwable e) {
                Log.w(TAG, "cannot read how the last run ended", e);
            }
        }, "debugexit");
        t.setDaemon(true);
        t.start();
    }

    /** One past exit, as the system recorded it: the reason, and the trace it kept of it. */
    private static void reportExit(Context c, ApplicationExitInfo info) {
        try {
            StringBuilder s = new StringBuilder();
            s.append("How the last run ended\n");
            s.append("reason: ").append(reasonName(info.getReason())).append(" (code ").append(info.getReason()).append(")\n");
            s.append("description: ").append(String.valueOf(info.getDescription())).append('\n');
            s.append("when: ").append(new Date(info.getTimestamp())).append('\n');
            s.append("importance: ").append(info.getImportance()).append(", state: ").append(info.getStatus()).append('\n');
            s.append("pss: ").append(info.getPss()).append(" KB, rss: ").append(info.getRss()).append(" KB\n");
            s.append("\n--- trace ---\n");
            try (InputStream trace = info.getTraceInputStream()) {
                if (trace != null) {
                    byte[] buf = new byte[8192];
                    int total = 0, n;
                    while (total < (2 << 20) && (n = trace.read(buf)) > 0) {  // a tombstone can be large; cap it
                        s.append(new String(buf, 0, n, StandardCharsets.UTF_8));
                        total += n;
                    }
                }
            } catch (Throwable ignore) { }
            write(c, "exit-" + new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date(info.getTimestamp())) + ".log",
                    s.toString().getBytes(StandardCharsets.UTF_8));
            String all = s.toString();
            int head = Math.min(all.length(), 8192);  // the live log gets the summary and the trace's start; the file gets all
            live("=== how the last run ended: " + reasonName(info.getReason()) + " ===\n" + all.substring(0, head)
                    + (all.length() > head ? "\n... (full trace in the exit-*.log file)" : ""));
            Log.i(TAG, "reported how the last run ended: " + reasonName(info.getReason()));
        } catch (Throwable e) {
            Log.w(TAG, "cannot write how the last run ended", e);
        }
    }

    private static String reasonName(int reason) {
        switch (reason) {
            case ApplicationExitInfo.REASON_UNKNOWN: return "UNKNOWN";
            case ApplicationExitInfo.REASON_EXIT_SELF: return "EXIT_SELF";
            case ApplicationExitInfo.REASON_SIGNALED: return "SIGNALED";
            case ApplicationExitInfo.REASON_LOW_MEMORY: return "LOW_MEMORY";
            case ApplicationExitInfo.REASON_CRASH: return "CRASH (Java)";
            case ApplicationExitInfo.REASON_CRASH_NATIVE: return "CRASH_NATIVE";
            case ApplicationExitInfo.REASON_ANR: return "ANR";
            case ApplicationExitInfo.REASON_USER_REQUESTED: return "USER_REQUESTED";
            case ApplicationExitInfo.REASON_USER_STOPPED: return "USER_STOPPED";
            case ApplicationExitInfo.REASON_DEPENDENCY_DIED: return "DEPENDENCY_DIED";
            case ApplicationExitInfo.REASON_OTHER: return "OTHER";
            default: return "code " + reason;
        }
    }

    // --- into the app's own folder: plain files, no provider, no pick ---

    /** One file in the app's own folder, then the folder pruned. */
    private static void write(Context c, String name, byte[] b) {
        try {
            File f = new File(dir(c), name);
            try (FileOutputStream out = new FileOutputStream(f)) {
                out.write(b);
            }
            prune(c);
        } catch (Throwable e) {
            Log.w(TAG, "cannot write " + name, e);
            live("cannot write " + name + ": " + e);
        }
    }

    /** Keep the folder's artifacts to MAX_FILES: oldest first by time, by name prefix. The live log
     *  and its .old are not among the prefixes — they rotate themselves; the run's own logcat file
     *  is the newest and so is never the one pruned. */
    private static synchronized void prune(Context c) {
        try {
            File[] all = dir(c).listFiles();
            if (all == null) return;
            List<File> made = new ArrayList<>();
            for (File f : all) {
                String n = f.getName();
                for (String p : KEEP_PREFIXES) {
                    if (n.startsWith(p)) {
                        made.add(f);
                        break;
                    }
                }
            }
            if (made.size() <= MAX_FILES) return;
            made.sort((a, b) -> Long.compare(a.lastModified(), b.lastModified()));
            for (int i = 0; i < made.size() - MAX_FILES; i++) made.get(i).delete();
        } catch (Throwable e) {
            Log.w(TAG, "prune failed", e);
        }
    }

    private static String stamp() {
        return new SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.ROOT).format(new Date());
    }
}
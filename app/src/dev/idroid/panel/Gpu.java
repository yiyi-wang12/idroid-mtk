// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.hardware.display.DisplayManager;
import android.util.Log;
import android.view.Display;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Enumeration;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

/**
 * Hardware rendering (gpu/README.md): the GPU's host, a process of this app beside iOS's.
 * The package carries it as three native libraries, the one place an app may execute a
 * file from: libgpuhost.so (gpu-host), libreims_vgpu.so (the library it holds the device
 * of) and libreims_vgpu_compile.so (the library's shader compile helper). iOS's side, the
 * Metal bundle, is among the package's assets and goes into the root at every boot, so
 * the two ends are always of one build.
 */
final class Gpu {
    private static final String TAG = "iDroid";
    /** The host's socket, in the abstract namespace: this app's processes alone may connect. */
    private static final String SOCKET = "@dev.idroid.panel.gpu";
    /** The Metal bundle: the phone's, and the same marked as watchOS's for the watch. */
    private static final String BUNDLE = "assets/gpu/reims-graphics.bundle/";
    private static final String WATCH_BUNDLE = "assets/gpu-watch/reims-graphics.bundle/";
    /** The GPU's host, as the package carries it. */
    static final String HOST = "libgpuhost.so";
    static final String[] PROGRAMS = {HOST, "libreims_vgpu_compile.so", "libidroidrelay.so"};

    private Gpu() { }

    /**
     * Mesa's Turnip and what loads it (scripts/build-gpu.sh driver; gpu/README.md), where the
     * package carries them: the driver the host takes, through libidroid_vulkan.so and
     * libadrenotools (gpu-host --driver), where the device's own is below metal2vulkan's floor,
     * as Qualcomm's for the Adreno 740 is (no shaderInt64).
     */
    static final String TURNIP = "libvulkan_freedreno.so";
    private static final String SHIM = "libidroid_vulkan.so";
    /** The Mali compat layer (gpu/mtk/mali_compat.c): stands in for what an MTK device's
     * Vulkan driver lacks, VK_EXT_robustness2's nullDescriptor before r44, under gpu-host
     * --mali (docs/gpu/mali-dimensity.md). Not executed: gpu-host dlopens it, as its loader. */
    private static final String MALI = "libidroid_mali.so";
    /** Whether the SoC is an MTK one, and whether the host takes --mali: cached for the
     * process's life (mtk, maliCompat). */
    private static Boolean mtk = null;
    private static Boolean mali = null;
    /** Beside the root: the driver the last host that took a device had, "system", "turnip"
     * or "mali", with this package's and this system's stamp. */
    private static final String DRIVER = "gpu-driver";

    /**
     * Starts the host and returns ikernel's options for a boot that draws with it; none
     * where there is no host to start (a package built without it, a file `no-gpu` beside
     * the root, a GPU the library does not take): iOS then draws on the CPU. The driver the
     * last boot's host had is tried first, then the others: Turnip where the package carries
     * it, the Mali compat layer on an MTK device where it carries one (drivers, below).
     * A watch's system asks less of a GPU than a phone's: where no driver's device is over
     * metal2vulkan's floor, its host is tried once more under the small floor (floor.rs,
     * `small`: ARM's Mali-G78 is over that one), and then draws for the apps alone, the window
     * server compositing on the CPU (`--gpu-not backboardd`; the translator refuses the
     * two-plane blends it composites with). A phone's Mali compat layer takes that small floor
     * at once: on the G925 it stands in for, the full floor's host refuses the window server's
     * pipelines and stalls their builds, which ends in backboardd's abort (see `start`).
     */
    static List<String> start(Context c, File home) {
        String libs = c.getApplicationInfo().nativeLibraryDir;
        File host = new File(libs, HOST);
        if (!host.exists() || new File(home, "no-gpu").exists()) {
            DebugLogs.bootMark("gpu: skipped (no gpu-host binary, or a no-gpu file)");
            return Collections.emptyList();
        }
        File dir = new File(home, "gpu"), log = new File(home, "gpu-host.log");
        new File(dir, "tmp").mkdirs();
        try {
            if (!installBundle(c, Device.current(c) == Device.WATCH ? WATCH_BUNDLE : BUNDLE,
                    new File(home, "root/System/Library/Extensions/reims-graphics.bundle"))) {
                DebugLogs.bootMark("gpu: no bundle for this device - CPU drawing");
                return Collections.emptyList();  // a package without this device's bundle
            }
            DebugLogs.bootMark("gpu: bundle installed");
            log.delete();
            boolean watch = Device.current(c) == Device.WATCH;
            boolean stuck = false;
            for (int pass = 0; pass < (watch ? 2 : 1) && !stuck; pass++)
            for (String id : drivers(c, home)) {
                // The Mali compat layer stands in for a descriptor extension the GPU lacks. On
                // the G925 the full floor's window server stalls its pipeline builds for ~60 s at
                // a time (backboardd on command 0x107, one frame per minute), which freezes the UI
                // and takes the editor down while typing; the small floor keeps the window server
                // on the CPU's drawing (no liquid glass, but stable) while apps draw with the GPU.
                // Full-floor and the glass wait on the translator's pre-warmed pipeline cache or
                // true dual-source blending.
                boolean small = pass == 1 || (id.equals("mali") && !watch);
                // The frames go to this app's window through the relay the package carries for a
                // host of another user (the development boot's): for this one it only connects.
                // For debugging, a file gpu-host.args beside the root, one argument a line: the
                // host's options in place of -v (--trace: a line for each command buffer), after
                // the driver's, so that they can change them.
                List<String> cmd = new ArrayList<>();
                cmd.add(host.getPath());
                cmd.addAll(driver(c, id));
                List<String> flags = Kernel.lines(new File(home, "gpu-host.args"));
                if (flags.isEmpty()) cmd.add("-v"); else cmd.addAll(flags);
                // The pictures are the guest's panel (--mode): the app lays the panel out by
                // them, and the identity says what the guest was told to draw. A watch's stay the
                // iPhone's, as its case is sized from the watch's own (PanelView, WatchCase).
                if (Device.current(c) != Device.WATCH) {
                    int[] panel = panel(home);
                    if (panel != null)
                        Collections.addAll(cmd, "--mode", panel[0] + "x" + panel[1]);
                }
                Collections.addAll(cmd, "--display", libs + "/libidroidrelay.so", SOCKET);
                long from = log.length();
                Process p = launch(cmd, dir, log, small);
                DebugLogs.bootMark("gpu: host launched with " + driverName(id) + (small ? " (small floor)" : ""));
                // It listens once it has its device: a moment where there is one.
                if (listens(p, log, from, SOCKET)) {
                    DebugLogs.bootMark("gpu: host listening with " + driverName(id));
                    Log.i(TAG, "the GPU's host is up (" + driverName(id)
                            + (small ? ", for the apps alone" : "") + ")");
                    remember(c, home, id);
                    List<String> o = options(c, home);
                    if (small) Collections.addAll(o, "--gpu-not", "backboardd");
                    return o;
                }
                boolean ended = end(p);
                DebugLogs.bootMark("gpu: host with " + driverName(id) + " did not start ("
                        + (ended ? "it ended" : "it is stuck; no other driver is tried") + ")");
                Log.w(TAG, "the GPU's host did not start with " + driverName(id));
                // One that has not ended may still hold the socket: no other is tried.
                if (!ended) { stuck = true; break; }
            }
            Log.w(TAG, "no GPU's host (files/gpu-host.log): drawing on the CPU");
            DebugLogs.bootMark("gpu: no host of any driver - CPU drawing");
        } catch (IOException | InterruptedException e) {
            Log.w(TAG, "no GPU's host: drawing on the CPU", e);
            DebugLogs.bootMark("gpu: failed - CPU drawing (" + e + ")");
        }
        return Collections.emptyList();
    }

    /** APPS: for the apps alone, the window server compositing on the CPU (the second pass of `start`). */
    enum Probe { YES, APPS, NO_HOST, REFUSED }

    /**
     * Can this device's GPU draw for iOS? The host is started as a boot starts it (without
     * the display, on a socket of its own) and asked nothing: it listens once the library
     * has taken the device. With the device's driver, then with Turnip where the package
     * carries it. A few seconds; not on the main thread.
     */
    static Probe probe(Context c) {
        File host = new File(c.getApplicationInfo().nativeLibraryDir, HOST);
        if (!host.exists()) return Probe.NO_HOST;
        File home = Kernel.home(c);
        File dir = new File(home, "gpu"), log = new File(home, "gpu-probe.log");
        new File(dir, "tmp").mkdirs();
        log.delete();
        try {
            boolean watch = Device.current(c) == Device.WATCH;
            boolean stuck = false;
            for (int pass = 0; pass < (watch ? 2 : 1) && !stuck; pass++)
            for (String id : drivers(c, null)) {
                boolean small = pass == 1 || (id.equals("mali") && !watch);  // start()'s rule
                List<String> cmd = new ArrayList<>();
                cmd.add(host.getPath());
                cmd.addAll(driver(c, id));
                Collections.addAll(cmd, "-v", SOCKET + "-probe");
                long from = log.length();
                Process p = launch(cmd, dir, log, small);
                boolean up = listens(p, log, from, SOCKET + "-probe");
                boolean ended = end(p);
                if (up) {
                    remember(c, home, id);
                    return small ? Probe.APPS : Probe.YES;
                }
                if (!ended) { stuck = true; break; }
            }
            Log.w(TAG, "the GPU's host did not start (files/gpu-probe.log)");
        } catch (IOException | InterruptedException e) {
            Log.w(TAG, "the GPU's host did not start", e);
        }
        return Probe.REFUSED;
    }

    /**
     * The drivers to try, in order, by the name `home`'s record keeps: the device's own
     * ("system"), Turnip ("turnip"), or the Mali compat layer ("mali", gpu-host --mali). First
     * where the last host that took a device had one, with this package and this system
     * (`home`'s record, stamped: an update of either can change which driver takes the device,
     * the device's own first again then; none given: the compat layer where an MTK device
     * carries one, then the device's own, then Turnip where the package carries it).
     */
    private static List<String> drivers(Context c, File home) {
        File libs = new File(c.getApplicationInfo().nativeLibraryDir);
        boolean turnip = new File(libs, TURNIP).exists() && new File(libs, SHIM).exists();
        boolean mali = maliCompat(libs);
        String last = null;
        if (home != null) {
            List<String> record = Kernel.lines(new File(home, DRIVER));
            if (record.size() == 2 && record.get(1).equals(stamp(c))) last = record.get(0);
        }
        List<String> order = new ArrayList<>();
        if (last != null && (last.equals("system") || (last.equals("turnip") && turnip)
                || (last.equals("mali") && mali)))
            order.add(last);
        if (mali && !order.contains("mali")) order.add("mali");
        if (!order.contains("system")) order.add("system");
        if (turnip && !order.contains("turnip")) order.add("turnip");
        return order;
    }

    /**
     * The host's options for a driver: none for the device's own; --mali for the compat layer
     * (gpu/mtk/mali_compat.c, which stands in for what the driver lacks and, loaded, preloads
     * itself for the library's compile helpers); for Turnip, --driver, and Turnip's buffers
     * uncompressed (TU_DEBUG=noubwc). What Turnip writes UBWC-compressed the system's driver
     * reads right only where both set TP_UBWC_FLAG_HINT alike, which the app cannot read: where
     * they differ (Mesa leaves it off for the Adreno 740, the system drivers of recent firmware
     * set it) SurfaceFlinger shows diamond-shaped black dots, worst while it composites another
     * app's window over this one on the GPU. Uncompressed, nothing depends on the hint.
     * gpu-host.args, after these, can turn compression back on where the firmware's hint is
     * known (docs/gpu/adreno-740-turnip.md).
     */
    private static List<String> driver(Context c, String id) {
        List<String> o = new ArrayList<>();
        if (id.equals("mali")) o.add("--mali");
        else if (id.equals("turnip"))
            Collections.addAll(o, "--env", "TU_DEBUG=noubwc", "--driver",
                    c.getApplicationInfo().nativeLibraryDir);
        return o;
    }

    /** The driver's name for a log line: "Turnip", "the Mali compat layer", "the device's driver". */
    private static String driverName(String id) {
        if (id.equals("turnip")) return "Turnip";
        if (id.equals("mali")) return "the Mali compat layer";
        return "the device's driver";
    }

    /**
     * Whether the host takes --mali: an MTK device where the package carries the compat layer
     * (gpu/mtk/mali_compat.c). IDROID_MALI_COMPAT overrides, "0" never and anything else
     * always, and the shim reads the same variable, staying passive under "0" even when handed
     * it. Cached for the process's life.
     */
    private static boolean maliCompat(File libs) {
        if (mali == null) {
            String force = System.getenv("IDROID_MALI_COMPAT");
            mali = force != null ? !"0".equals(force) : mtk() && new File(libs, MALI).exists();
        }
        return mali;
    }

    /**
     * Whether the SoC is a MediaTek one: getprop's ro.soc.manufacturer, or the platform and
     * hardware names that carry it (mt6897, dimensity_9200 and the like). Its Mali drivers
     * before r44 lack VK_EXT_robustness2's nullDescriptor, which metal2vulkan's floor requires,
     * what the compat layer stands in for. Cached for the process's life.
     */
    private static boolean mtk() {
        if (mtk == null) {
            String soc = prop("ro.soc.manufacturer").toLowerCase();
            String platform = prop("ro.board.platform");
            String hardware = prop("ro.hardware");
            mtk = soc.contains("mediatek") || platform.matches("mt[0-9].*")
                    || platform.contains("dimensity") || hardware.matches("mt[0-9].*")
                    || hardware.contains("dimensity");
        }
        return mtk;
    }

    /** One system property, through getprop; "" where it cannot be read. */
    private static String prop(String name) {
        try {
            Process p = new ProcessBuilder("/system/bin/getprop", name).start();
            String value = new String(readAll(p.getInputStream()),
                    java.nio.charset.StandardCharsets.UTF_8).trim();
            p.waitFor();
            return value;
        } catch (IOException | InterruptedException e) {
            return "";
        }
    }

    /** Records the driver that took the device, with this package's and this system's stamp. */
    private static void remember(Context c, File home, String id) {
        if (home == null) return;
        String record = id + "\n" + stamp(c) + "\n";
        try (OutputStream out = new FileOutputStream(new File(home, DRIVER))) {
            out.write(record.getBytes(java.nio.charset.StandardCharsets.UTF_8));
        } catch (IOException e) {
            Log.w(TAG, "cannot record the GPU's driver", e);
        }
    }

    /** This package's install (its last update) and this system's build, the drivers' both. */
    private static String stamp(Context c) {
        long installed = 0;
        try {
            installed = c.getPackageManager().getPackageInfo(c.getPackageName(), 0).lastUpdateTime;
        } catch (android.content.pm.PackageManager.NameNotFoundException e) {
            Log.w(TAG, "no package info", e);
        }
        return installed + " " + android.os.Build.FINGERPRINT;
    }

    /**
     * Ends a host that did not take the device, and waits for it, so that its socket is free for
     * the next: SIGTERM first, which ends a host that has not started at once (gpu-host.cpp,
     * exit_on_sigterm), then SIGKILL after 3 s, waited for 3 s more. False where it has not ended
     * then (inside a call to the GPU's driver, which a SIGKILL waits for): its socket may still be
     * taken, and the caller tries no other host, so that iOS boots on the CPU without waiting.
     */
    private static boolean end(Process p) throws InterruptedException {
        p.destroy();
        if (p.waitFor(3, java.util.concurrent.TimeUnit.SECONDS)) return true;
        p.destroyForcibly();
        return p.waitFor(3, java.util.concurrent.TimeUnit.SECONDS);
    }

    /** The host started in `dir`, its output added to `log`, its caches (compiled pipelines) under HOME. */
    private static Process launch(List<String> cmd, File dir, File log, boolean small) throws IOException {
        ProcessBuilder b = new ProcessBuilder(cmd)
                .directory(dir)
                .redirectErrorStream(true)
                .redirectOutput(ProcessBuilder.Redirect.appendTo(log));
        b.environment().put("HOME", dir.getPath());
        if (small) b.environment().put("M2V_SMALL_FLOOR", "1");
        b.environment().put("TMPDIR", new File(dir, "tmp").getPath());
        return b.start();
    }

    /**
     * Whether the host listens on `socket` within 15 s, once it has its device, and is still
     * running then. A host that ends, even after saying it listens, or a driver the library
     * refuses (which it says, and then ends), is no. `from`: the log's length before the host
     * started, so that only its own output counts, however fast it comes.
     */
    private static boolean listens(Process p, File log, long from, String socket)
            throws InterruptedException {
        String ready = "gpu-host: listening on " + socket + "\n";
        for (int i = 0; i < 150; i++) {
            // Its line first, then whether it runs: a host that ends after the line is no.
            boolean said = says(log, from, ready);
            if (!p.isAlive()) return false;
            if (said) return true;
            Thread.sleep(100);
        }
        return false;
    }

    /**
     * The panel the guest draws, from the identity the firmware's preparation wrote
     * (kernel/identity.cpp), or null where there is none or it is the default's.
     */
    private static int[] panel(File home) {
        int w = 0, h = 0;
        for (String line : Kernel.lines(new File(home, "root/System/Library/Caches/idroid/identity"))) {
            try {
                if (line.startsWith("panel_width=")) w = Integer.parseInt(line.substring(12).trim());
                else if (line.startsWith("panel_height=")) h = Integer.parseInt(line.substring(13).trim());
            } catch (NumberFormatException ignored) {
                return null;
            }
        }
        return w > 0 && h > 0 ? new int[]{w, h} : null;
    }

    /** The probe's own log, kept short enough to read and paste from the setup screen. */
    static String probeDetail(Context c, Probe outcome) {
        StringBuilder detail = new StringBuilder();
        // NO_HOST did not run the host or replace a log left by an earlier probe.
        if (outcome != Probe.NO_HOST) {
            File log = new File(Kernel.home(c), "gpu-probe.log");
            try (RandomAccessFile r = new RandomAccessFile(log, "r")) {
                byte[] b = new byte[(int) Math.min(r.length(), 65536)];
                r.readFully(b);
                for (String line : new String(b, java.nio.charset.StandardCharsets.UTF_8).split("\n")) {
                    line = line.trim();
                    if (!line.contains("the device is below the runtime floor: it lacks")
                            && !line.contains("the device is below the runtime's floor: it lacks")
                            && !line.startsWith("gpu-host:")) continue;
                    int limit = Math.min(1024, 4096 - detail.length() - (detail.length() > 0 ? 1 : 0));
                    if (limit < 2) break;
                    if (detail.length() > 0) detail.append('\n');
                    detail.append(line.length() > limit ? line.substring(0, limit - 1) + "…" : line);
                    if (detail.length() >= 4096) break;
                }
            } catch (IOException e) {
                // A missing or unreadable log is a finding too, not another probe.
            }
        }
        return outcome.name() + "\n" + (detail.length() == 0
                ? c.getString(R.string.gpu_detail_missing) : detail.toString());
    }

    /** What scripts/boot-gpu.sh gives ikernel, and why, is said there. */
    private static List<String> options(Context c, File home) {
        List<String> o = new ArrayList<>();
        Collections.addAll(o, "--gpu", SOCKET);
        File cameraProvider = new File(home, "root/System/Library/MediaCapture/ISP.mediacapture");
        if (!cameraProvider.isFile())
            Collections.addAll(o, "--gpu-not", "cameracaptured");
        Collections.addAll(o, "--guest-env", "CA_DISABLE_PRECOMPILED_PIPELINES=1",
                "--guest-env", "CA_DISABLE_COMPRESSED_CG_IMAGES=1",
                "--guest-env", "RB_DISABLE_GPU=1",
                "--guest-env", "CA_DISABLE_COMPUTE_BLUR=1",
                "--guest-env", "CA_DISABLE_BACKDROP_COMPUTE=1");
        // iOS draws as often as this screen refreshes at its fastest.
        float fastest = 0;
        Display d = c.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY);
        if (d != null) for (Display.Mode m : d.getSupportedModes()) fastest = Math.max(fastest, m.getRefreshRate());
        if (Math.round(fastest) > 60) Collections.addAll(o, "--refresh", String.valueOf(Math.round(fastest)));
        return o;
    }

    /** The bundle's files (those under `from` in the package) into `to`, where they differ; false where the package has none. */
    private static boolean installBundle(Context c, String from, File to) throws IOException {
        boolean any = false;
        try (ZipFile apk = new ZipFile(c.getApplicationInfo().sourceDir)) {
            for (Enumeration<? extends ZipEntry> all = apk.entries(); all.hasMoreElements(); ) {
                ZipEntry e = all.nextElement();
                if (e.isDirectory() || !e.getName().startsWith(from)) continue;
                any = true;
                File f = new File(to, e.getName().substring(from.length()));
                if (!f.getCanonicalPath().startsWith(to.getCanonicalPath() + File.separator)) continue;
                f.getParentFile().mkdirs();
                try (InputStream in = apk.getInputStream(e)) {
                    byte[] bytes = readAll(in);
                    if (f.exists() && f.length() == bytes.length && java.util.Arrays.equals(bytes, readAll(f))) continue;
                    // A new file, not the old one written over: a process that has it mapped keeps its own.
                    File fresh = new File(f.getPath() + ".new");
                    try (OutputStream out = new FileOutputStream(fresh)) {
                        out.write(bytes);
                    }
                    if (!fresh.renameTo(f)) throw new IOException("cannot put " + f + " in place");
                }
            }
        }
        return any;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        java.io.ByteArrayOutputStream all = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[65536];
        for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
        return all.toByteArray();
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new java.io.FileInputStream(f)) {
            return readAll(in);
        }
    }

    /** Whether `log`, from byte `from` on (its first 64 KiB of that), says `what`. */
    private static boolean says(File log, long from, String what) {
        try (RandomAccessFile r = new RandomAccessFile(log, "r")) {
            r.seek(Math.min(from, r.length()));
            byte[] b = new byte[(int) Math.min(r.length() - r.getFilePointer(), 65536)];
            r.readFully(b);
            return new String(b, java.nio.charset.StandardCharsets.ISO_8859_1).contains(what);
        } catch (IOException e) {
            return false;
        }
    }
}

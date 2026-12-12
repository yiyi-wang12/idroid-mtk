// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Application;

/**
 * The process starts here, before any activity: the debug build's live log and crash handler go
 * up at once, so even a crash that happens before the first screen is seen leaves its trace. A
 * release build (DebugFlags.DEBUG false) does nothing here, and the live log never lets an
 * exception of its own escape.
 */
public final class IdroidApp extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        if (!DebugFlags.DEBUG) return;  // release build: no debug toast, no live log
        try {  // so the run can be seen on screen even where no file can be written
            android.widget.Toast.makeText(this, "iDroid 启动", android.widget.Toast.LENGTH_LONG).show();
        } catch (Throwable ignore) { }
        try {
            DebugLogs.earlyStart(this);
        } catch (Throwable ignore) {  // the live log must never be what crashes the app
        }
    }
}
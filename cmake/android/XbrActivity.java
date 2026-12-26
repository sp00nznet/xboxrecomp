/*
 * XbrActivity - the APK's activity: SDL's SDLActivity, plus the xbr.env
 * intent extra (cmake/android_app.cmake compiles it with SDL's own Java).
 *
 * An agent's or a developer's run passes environment keys over adb, as
 * devicectl --environment-variables does on iOS:
 *
 *   adb shell am start -S -n <package>/org.xboxrecomp.host.XbrActivity \
 *       --es xbr.env 'RECOMP_INPUT_SCRIPT=@attract
 *   RECOMP_TRACE=pacing'
 *
 * Each KEY=value line is set before SDL loads libmain.so, and only when the
 * key is unset, so the precedence stays iOS's: the intent, then the
 * player's launch.env, then the app's defaults (android_host.c). Native
 * code still reads every key through recomp_env. Nothing else changes:
 * SDL's getLibraries() default (SDL3, main) is what the APK ships.
 *
 * The activity is exported (it is the launcher), so on a debuggable build
 * any app on the device, not only adb, can start it with this extra and set
 * any RECOMP_*, XBOXRECOMP_* or SDL_* key (and LOG_KEEP): paths, traces,
 * input scripts, the renderer. Keys outside those prefixes (LD_* and the
 * like) are dropped. Builds are release ones by default
 * (XBOXRECOMP_ANDROID_DEBUGGABLE OFF in cmake/android_app.cmake): the
 * manifest says so and the extra is ignored. Configured ON (the CLI's
 * build android --debuggable), the extra is honoured.
 */
package org.xboxrecomp.host;

import android.content.pm.ApplicationInfo;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;

import org.libsdl.app.SDLActivity;

public class XbrActivity extends SDLActivity {
    private static final String TAG = "xbr";

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        String env = getIntent() != null ? getIntent().getStringExtra("xbr.env") : null;
        boolean debuggable = (getApplicationInfo().flags & ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        if (env != null && !debuggable) {
            Log.w(TAG, "xbr.env: ignored (not a debuggable build)");
        } else if (env != null) {
            int n = 0;
            for (String line : env.split("\n")) {
                line = line.trim();
                int eq = line.indexOf('=');
                if (line.isEmpty() || line.startsWith("#") || eq <= 0)
                    continue;
                String key = line.substring(0, eq);
                if (!key.matches("[A-Za-z_][A-Za-z0-9_]*")) {
                    Log.w(TAG, "xbr.env: not a KEY=value line: " + line);
                    continue;
                }
                if (!allowed(key)) {
                    Log.w(TAG, "xbr.env: " + key + ": not a toolkit or SDL key; dropped");
                    continue;
                }
                try {
                    Os.setenv(key, line.substring(eq + 1), false);
                    n++;
                } catch (Exception e) {
                    Log.w(TAG, "xbr.env: " + key + ": " + e);
                }
            }
            Log.i(TAG, "xbr.env: " + n + " key(s) from the intent");
        }
        super.onCreate(savedInstanceState);
    }

    private static boolean allowed(String key) {
        return key.startsWith("RECOMP_") || key.startsWith("XBOXRECOMP_")
            || key.startsWith("SDL_") || key.equals("LOG_KEEP");
    }
}

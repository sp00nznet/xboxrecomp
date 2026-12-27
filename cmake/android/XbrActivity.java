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
 * like) are dropped. An extra with at least one accepted key also turns
 * the screen on and shows the game over the keyguard; the device stays
 * locked. Builds are release ones by default
 * (XBOXRECOMP_ANDROID_DEBUGGABLE OFF in cmake/android_app.cmake): the
 * manifest says so and the extra is ignored. Configured ON (the CLI's
 * build android --debuggable), the extra is honoured.
 */
package org.xboxrecomp.host;

import android.content.pm.ApplicationInfo;
import android.os.Bundle;
import android.system.Os;
import android.util.Log;
import android.view.Display;
import android.view.WindowManager;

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
            /* A scripted run (an agent's, over adb) on a phone left locked:
             * behind the keyguard the activity never gets focus, so SDL
             * keeps the guest paused at the host gate and the run measures
             * nothing. Shown over the keyguard it is the top app;
             * the device stays locked. Debuggable builds, and only an extra
             * that set something. */
            if (n > 0) {
                setShowWhenLocked(true);
                setTurnScreenOn(true);
            }
        }
        super.onCreate(savedInstanceState);
    }

    /*
     * The display mode for a frame rate, from native code
     * (fb_present_sdl.c android_display_rate; hz 0 drops the preference).
     * A window's preferred mode is an app request, which the system takes
     * below the user's minimum rate: the Moto, set to 90 Hz, kept 90 for a
     * surface's setFrameRate vote and showed 60 Hz frames for one refresh,
     * then two. Among the modes of the current size, the lowest
     * whose rate is a whole multiple of hz (60 on a 60/90/120 panel, 120 on
     * a 90/120 one), else the nearest.
     */
    public void xbrDisplayRate(final float hz) {
        /* A lambda, not an anonymous class: the build dexes XbrActivity.class
         * alone, and a lambda adds no class file. */
        runOnUiThread(() -> {
            Display d = getDisplay();
            Display.Mode cur = d.getMode();
            int pick = 0;
            float pickRate = 0;
            boolean pickWhole = false;
            if (hz > 0) {
                for (Display.Mode m : d.getSupportedModes()) {
                    if (m.getPhysicalWidth() != cur.getPhysicalWidth()
                            || m.getPhysicalHeight() != cur.getPhysicalHeight())
                        continue;
                    float r = m.getRefreshRate(), k = r / hz;
                    boolean whole = k >= 0.99f && Math.abs(k - Math.round(k)) < 0.01f;
                    boolean better = pick == 0
                        || (whole && (!pickWhole || r < pickRate))
                        || (!whole && !pickWhole
                            && Math.abs(r - hz) < Math.abs(pickRate - hz));
                    if (better) {
                        pick = m.getModeId();
                        pickRate = r;
                        pickWhole = whole;
                    }
                }
            }
            WindowManager.LayoutParams lp = getWindow().getAttributes();
            if (lp.preferredDisplayModeId == pick)
                return;
            lp.preferredDisplayModeId = pick;
            getWindow().setAttributes(lp);
            Log.i(TAG, "display rate: mode " + pick + " (" + pickRate + " Hz) for "
                + hz + " Hz; the panel was at " + cur.getRefreshRate() + " Hz");
        });
    }

    private static boolean allowed(String key) {
        return key.startsWith("RECOMP_") || key.startsWith("XBOXRECOMP_")
            || key.startsWith("SDL_") || key.equals("LOG_KEEP");
    }
}

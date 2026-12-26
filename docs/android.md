# The Android host layer

A title builds for Android (arm64-v8a, API 30 and later) as `libmain.so`,
which SDL's Java side loads and enters through `SDL_main`. Rendering is the
CPU rasteriser until an OpenGL ES backend exists. Games drive the build
through their CLI (`<game> setup --android`, `<game> build android`); this
page is the toolkit's side.

## Pieces

| Piece | What it does |
|---|---|
| `src/platform/android_host.c` | `SDL_main`: the early guest window (the 4 GB reservation, refused with a dialog naming the address space when the system will not give it, and on non-4 KB pages), the external files dir layout (`game_files/`, `hdd/`, `config/`, `logs/`), the APK's assets copied to the app's files dir (`recomp_exe_dir_set`), `launch.env` and the path keys (set-if-unset), the first-run dialog, a 30 s memory line (PSS, RSS, MemAvailable) to logcat tag `xbr`, then `recomp_title_main` |
| `src/platform/host_mobile.h` | `XBOX_HOST_IOS`, `XBOX_HOST_ANDROID`, `XBOX_HOST_MOBILE`: what both phones share (the lifecycle gates, ignoring quit, skipping frames while suspended) is `XBOX_HOST_MOBILE`; the iOS-only pieces stay `XBOX_HOST_IOS` |
| `src/platform/win32_compat.c` | guest RAM on `memfd_create`, `ASharedMemory` when memfd is refused (`w32_filemap_force_ashmem` tests it); a fixed `VirtualAlloc` answered elsewhere is refused on every non-Apple host; affinity through `sched_setaffinity` and the thread's tid; `TerminateThread` marks the thread exited (no `pthread_cancel` on Android) |
| `src/kernel/kernel_bridge.c`, `src/video/fb_present_sdl.c` | the timer loops and the present wait at `xbox_HostGate` while the app is in the background; render-device and target resets remake the window textures |
| `cmake/android_app.cmake` | `xboxrecomp_android_app(target NAME PACKAGE LAUNCH_ENV [CONFIG_DEFAULT] [ICON_DIR] [ASSETS])`: the APK without Gradle (aapt2, javac `--release 17`, d8, zip, `zipalign -P 16`, apksigner with the debug keystore) |
| `cmake/android/` | the manifest template, `XbrActivity` (SDL's activity plus the `xbr.env` intent extra, set-if-unset), the launcher label, the asset list writer |
| `cmake/dsp56300.cmake` | the `aarch64-linux-android` archive by path and sha256 (`XBOXRECOMP_DSP56300_ARCHIVE`, `XBOXRECOMP_DSP56300_SHA256`), built locally by the CLI; its link libraries from `native-static-libs.txt` |
| `tests/android_device.sh` | the platform ctests cross-built and run on a device over `adb shell` in `/data/local/tmp` |

## The xbr.env extra and debuggable builds

`XBOXRECOMP_ANDROID_DEBUGGABLE` (CMake, default OFF; the CLI's `build
android --debuggable` turns it ON) sets the manifest's `android:debuggable`,
which run-as, ndk-stack and simpleperf need. The default is the players'
build: on a debuggable APK the runtime runs SDL's Java side (the touch and
gesture detectors on every touch event) in the interpreter, with CheckJNI,
which cost the Moto Edge 20 Lite a share of a core while steering with the
touch stick. On a debuggable build the `xbr.env` intent extra is
honoured, and since the activity is exported (it is the launcher), any app on
the device can start it with the extra and set any `RECOMP_*`,
`XBOXRECOMP_*` or `SDL_*` key (and `LOG_KEEP`); other keys are dropped. A
release build ignores the extra. Both are signed with the same debug
keystore, so `adb install -r` swaps one for the other and keeps the app's
data; run-as stops working while the release one is installed, but the
external files dir (`files/`: `hdd/`, `config/`, `logs/`) stays readable
over adb.

## The GLES seam

`pb_backend_built()` says which backends this build has, `pb_backend_known()`
which names exist at all. A known backend that is not built (`d3d11` or
`metal` on Android, `d3d11` on a Mac without DXVK-native) is drawn by the CPU
rasteriser, with one `[GPU] ... not in this build` line. An OpenGL ES backend
adds `gles` to the built list under `XBOXRECOMP_PB_GLES`, and its window
branch goes where `fb_present_sdl.c` marks the seam, beside the SDL renderer
window; nothing else in the Android layer changes.

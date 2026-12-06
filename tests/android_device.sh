#!/usr/bin/env bash
# The platform ctests on an Android device (the android-port change, 6.1):
# cross-built with the NDK for arm64-v8a, pushed to /data/local/tmp/xbr-ctest
# and run there over adb shell, one verdict line each, exit 0 only when none
# failed. The memory, mapping, lifecycle, backend and settle-default tests are the ones whose
# answers differ on Android (memfd/ASharedMemory, the 4 GB window, the
# gates), so they must run on the device, not only on the Mac.
#
#   ANDROID_NDK=<ndk dir> SDL3_ANDROID=<prefix> tests/android_device.sh [BUILD_DIR]
#
# ANDROID_NDK defaults to the CLI's pinned NDK under ~/Library/Android/sdk;
# SDL3_ANDROID is a game's external/sdl3-android/arm64-v8a (setup --android),
# needed by the tests that link the whole runtime. ANDROID_SERIAL picks the
# device when several are attached. Nothing is installed: the binaries run
# from /data/local/tmp as the shell user, and the dir is removed at the end
# (KEEP=1 keeps it).
#
# GAME_BUILD=<a game's build-android> adds the tests only a game build makes
# (GAME_TESTS, default nv2a_backend_smoke: it links the whole runtime): each
# is built there by target and run with its ctest commands, libSDL3.so from
# that build. DEVICE_ENV="K=V ..." is set for every device command (e.g.
# RECOMP_SMOKE_BACKEND=gles).
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
B=${1:-$root/build/android-ctest}
mkdir -p "$B"
B=$(cd "$B" && pwd)
sdk=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-$HOME/Library/Android/sdk}}
ndk=${ANDROID_NDK:-$(ls -d "$sdk"/ndk/* 2>/dev/null | sort -V | tail -n 1)}
adb=${ADB:-$sdk/platform-tools/adb}
[ -x "$adb" ] || adb=$(command -v adb) || { echo "no adb" >&2; exit 2; }
tc=$ndk/build/cmake/android.toolchain.cmake
[ -f "$tc" ] || { echo "no NDK toolchain at $tc (set ANDROID_NDK)" >&2; exit 2; }
remote=/data/local/tmp/xbr-ctest
TESTS=${TESTS:-"input_touch launch_env host_lifecycle pb_backend occ_reports win32_compat_posix memory_layout_posix recomp_env_list gles_probe"}

cargs=(-G Ninja -DCMAKE_BUILD_TYPE=Release "-DCMAKE_TOOLCHAIN_FILE=$tc"
       -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=none
       -DXBOXRECOMP_APU_DSP=OFF)
[ -n "${SDL3_ANDROID:-}" ] && cargs+=("-DSDL3_DIR=$SDL3_ANDROID/lib/cmake/SDL3")

"$adb" shell "rm -rf $remote && mkdir -p $remote" || exit 2
# libSDL3.so beside the binaries that need it (LD_LIBRARY_PATH below).
if [ -n "${SDL3_ANDROID:-}" ]; then
    "$adb" push "$SDL3_ANDROID/lib/libSDL3.so" "$remote/" >/dev/null || exit 2
fi
fails=0
: >"$B/summary.txt"
say() { echo "$*" | tee -a "$B/summary.txt"; }
# Runs every add_test command of the ctest dir $1 (test $2) on the device.
run_dir() {
    local dir=$1 t=$2 name cmd line a
    # Each add_test command: the binary, then its arguments; an argument
    # that is a host file is pushed and renamed to its device path.
    while IFS=$'\t' read -r name cmd; do
        [ -n "$name" ] || continue
        line=""
        for a in $cmd; do
            if [ -f "$a" ]; then
                "$adb" push "$a" "$remote/" >/dev/null
                a=$remote/$(basename "$a")
            fi
            line="$line '$a'"
        done
        "$adb" shell "mkdir -p $remote/tmp $remote/xdg && cd $remote && \
                LD_LIBRARY_PATH=$remote TMPDIR=$remote/tmp XDG_DATA_HOME=$remote/xdg ${DEVICE_ENV:-} $line" \
                >"$B/$name.device.log" 2>&1
        case $? in
        0)  say "pass  $t/$name" ;;
        77) say "skip  $t/$name (77: not for this host or backend)" ;;
        *)  say "FAIL  $t/$name (see $B/$name.device.log)"; fails=$((fails + 1)) ;;
        esac
    done < <(cd "$dir" && ctest --show-only=json-v1 | python3 -c '
import json, sys
for t in json.load(sys.stdin).get("tests", []):
    c = t.get("command") or []
    if c:
        print(t["name"] + "\t" + " ".join(c))
')
}

for t in $TESTS; do
    dir=$B/$t
    # An in-tree dir (no project(): the runtime's CMakeLists adds it, as
    # src/input does input_touch) fails on its own with "No
    # cmake_minimum_required"; it builds from one configure of the toolkit
    # root, by its dir's all target, as tests/posix_ctest.sh runs it.
    if ! grep -qiE '^[[:space:]]*project[[:space:]]*\(' "$here/$t/CMakeLists.txt"; then
        if [ ! -f "$B/_root/build.ninja" ] &&
            ! cmake -S "$root" -B "$B/_root" "${cargs[@]}" >"$B/_root.cfg.log" 2>&1; then
            say "FAIL  $t: toolkit root configure (see $B/_root.cfg.log)"; fails=$((fails + 1))
            continue
        fi
        dir=$(dirname "$(find "$B/_root" -path "*/$t/CTestTestfile.cmake" | head -n 1)")
        if [ "$dir" = . ]; then
            say "n/a   $t: this host's toolkit build does not add it"; continue
        fi
        if ! cmake --build "$B/_root" --target "${dir#"$B/_root/"}/all" -j "${JOBS:-8}" \
                >"$B/$t.build.log" 2>&1; then
            say "FAIL  $t: build (see $B/$t.build.log)"; fails=$((fails + 1)); continue
        fi
    elif ! cmake -S "$here/$t" -B "$B/$t" "${cargs[@]}" >"$B/$t.cfg.log" 2>&1; then
        if grep -q "xr_test_refuse\|FATAL_ERROR" "$B/$t.cfg.log" && grep -q "refuse" "$B/$t.cfg.log"; then
            say "n/a   $t: refused at configure"
        else
            say "FAIL  $t: configure (see $B/$t.cfg.log)"; fails=$((fails + 1))
        fi
        continue
    elif ! cmake --build "$B/$t" -j "${JOBS:-8}" >"$B/$t.build.log" 2>&1; then
        say "FAIL  $t: build (see $B/$t.build.log)"; fails=$((fails + 1)); continue
    fi
    run_dir "$dir" "$t"
done
if [ -n "${GAME_BUILD:-}" ]; then
    lib=$(find "$GAME_BUILD" -name libSDL3.so -path '*arm64*' | head -n 1)
    [ -n "$lib" ] || lib=$(find "$GAME_BUILD" -name libSDL3.so | head -n 1)
    [ -n "$lib" ] && "$adb" push "$lib" "$remote/" >/dev/null
    for t in ${GAME_TESTS:-nv2a_backend_smoke}; do
        if ! cmake --build "$GAME_BUILD" --target "$t" -j "${JOBS:-8}" >"$B/$t.build.log" 2>&1; then
            say "FAIL  $t: build in $GAME_BUILD (see $B/$t.build.log)"; fails=$((fails + 1))
            continue
        fi
        dir=$(dirname "$(find "$GAME_BUILD" -path "*/$t/CTestTestfile.cmake" | head -n 1)")
        run_dir "$dir" "$t"
    done
fi
[ "${KEEP:-0}" = 1 ] || "$adb" shell "rm -rf $remote"
say "android_device: $fails failed"
[ "$fails" -eq 0 ]

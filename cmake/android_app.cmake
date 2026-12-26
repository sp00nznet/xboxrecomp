# xboxrecomp_android_app(<target> NAME <label> PACKAGE <id> LAUNCH_ENV <file>
#                        [CONFIG_DEFAULT <file>] [ICON_DIR <res dir>]
#                        [ASSETS <files...>])
#
# Makes a title's target the Android app (the Android port spec, D3): the
# target, a SHARED library on Android (a target cannot change kind, so the
# title makes it add_library(SHARED) there), becomes libmain.so, gets the
# toolkit's entry src/platform/android_host.c (SDL_main, which calls the
# title's recomp_title_main), and <target>_apk builds a signed APK beside
# it, <NAME>.apk, with no Gradle:
#
#   1. AndroidManifest.xml from cmake/android/AndroidManifest.xml.in;
#   2. aapt2 compile (strings, the icon) and aapt2 link (manifest, assets);
#   3. javac --release 17 on XbrActivity.java against android.jar and SDL's
#      jar, then d8 over both into classes.dex;
#   4. classes.dex, then lib/arm64-v8a/libmain.so and libSDL3.so stored
#      (jar --no-compress: with extractNativeLibs=false the loader maps
#      them from the APK);
#   5. zipalign -P 16 (16 KB-aligned libraries), apksigner sign, verify.
#
# Every step runs the same on a macOS, Windows or Linux host
# (android-build-anywhere D4): d8 and apksigner run as `java -cp d8.jar`
# and `java -jar apksigner.jar`, what the build-tools' shell and .bat
# wrappers do, and the zip steps are the JDK's own `jar`, so no host shell
# tool (zip, sh) is needed.
#
# LAUNCH_ENV goes into the APK's assets as launch.env.default,
# CONFIG_DEFAULT as config.default.toml, and ASSETS under their own names;
# android_host.c copies them out to the app's files dir, which then is
# recomp_exe_dir. ICON_DIR is an Android res/ tree with mipmap-*/ic_launcher
# (`<game> setup --android` writes it from the game's XBE into
# build-android-icon/res, git-ignored); without it the app has the system's
# default icon.
#
# Inputs, given on the configure line by `<game> build android` (the CLI's
# android/pins.json pins each):
#   XBOXRECOMP_ANDROID_SDK            the SDK root (~/Library/Android/sdk)
#   XBOXRECOMP_ANDROID_BUILD_TOOLS    build-tools version (aapt2, d8, ...)
#   XBOXRECOMP_ANDROID_PLATFORM       android-NN, whose android.jar compiles
#   XBOXRECOMP_ANDROID_SDL3           the SDL3 prefix (lib/libSDL3.so and
#                                     share/java/SDL3/SDL3-*.jar)
#   XBOXRECOMP_ANDROID_KEYSTORE       the debug keystore (~/.android/
#                                     debug.keystore; never in a repo)
#   XBOXRECOMP_ANDROID_JAVA_HOME      the JDK the build tools run on: java,
#                                     javac and jar (default: the one java
#                                     on PATH is from)
#   XBOXRECOMP_ANDROID_VERSION_CODE   versionCode (default 1; adb install -r
#                                     takes an equal code)
#   XBOXRECOMP_ANDROID_TARGET_SDK     targetSdkVersion (default 33)
#   XBOXRECOMP_ANDROID_DEBUGGABLE     android:debuggable (default OFF, the
#                                     players' build: SDL's Java side runs
#                                     compiled and the xbr.env extra is
#                                     ignored; ON for run-as, ndk-stack,
#                                     simpleperf and the extra, which on
#                                     such a build any app on the device
#                                     can send)
# minSdk is the toolchain's ANDROID_PLATFORM (30: memfd_create in bionic,
# native ELF TLS).

include(${CMAKE_CURRENT_LIST_DIR}/android/res_escape.cmake)

set(XBOXRECOMP_ANDROID_SDK "" CACHE PATH "Android SDK root (<game> setup --android)")
set(XBOXRECOMP_ANDROID_BUILD_TOOLS "" CACHE STRING "Android build-tools version")
set(XBOXRECOMP_ANDROID_PLATFORM "" CACHE STRING "Android platform to compile against (android-NN)")
set(XBOXRECOMP_ANDROID_SDL3 "" CACHE PATH "SDL3 built for Android (its install prefix)")
set(XBOXRECOMP_ANDROID_KEYSTORE "" CACHE FILEPATH "the keystore the APK is signed with")
set(XBOXRECOMP_ANDROID_JAVA_HOME "" CACHE PATH "the JDK for javac, d8 and apksigner")
set(XBOXRECOMP_ANDROID_VERSION_CODE 1 CACHE STRING "the APK's versionCode")
set(XBOXRECOMP_ANDROID_TARGET_SDK 33 CACHE STRING "the APK's targetSdkVersion")
option(XBOXRECOMP_ANDROID_DEBUGGABLE "a debuggable APK (run-as, the xbr.env intent extra)" OFF)

function(xboxrecomp_android_app target)
    set(_dir ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/android)
    set(_host ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/platform/android_host.c)
    cmake_parse_arguments(A "" "NAME;PACKAGE;LAUNCH_ENV;CONFIG_DEFAULT;ICON_DIR" "ASSETS" ${ARGN})
    if(NOT A_NAME OR NOT A_PACKAGE OR NOT A_LAUNCH_ENV)
        message(FATAL_ERROR "xboxrecomp_android_app(${target}): NAME, PACKAGE and LAUNCH_ENV are required")
    endif()
    foreach(v SDK BUILD_TOOLS PLATFORM SDL3 KEYSTORE)
        if(NOT XBOXRECOMP_ANDROID_${v})
            message(FATAL_ERROR "xboxrecomp_android_app(${target}): XBOXRECOMP_ANDROID_${v} is not "
                "set; build with '<game> build android' after '<game> setup --android'")
        endif()
    endforeach()
    get_target_property(_type ${target} TYPE)
    if(NOT _type STREQUAL "SHARED_LIBRARY")
        message(FATAL_ERROR "xboxrecomp_android_app(${target}): the target must be "
            "add_library(${target} SHARED ...) on Android (SDL loads libmain.so)")
    endif()

    set(bt ${XBOXRECOMP_ANDROID_SDK}/build-tools/${XBOXRECOMP_ANDROID_BUILD_TOOLS})
    set(x "${CMAKE_HOST_EXECUTABLE_SUFFIX}")
    set(android_jar ${XBOXRECOMP_ANDROID_SDK}/platforms/${XBOXRECOMP_ANDROID_PLATFORM}/android.jar)
    set(sdl_so ${XBOXRECOMP_ANDROID_SDL3}/lib/libSDL3.so)
    file(GLOB sdl_jar ${XBOXRECOMP_ANDROID_SDL3}/share/java/SDL3/SDL3-*.jar)
    list(FILTER sdl_jar EXCLUDE REGEX "-(sources|javadoc)\\.jar$")
    foreach(f ${bt}/aapt2${x} ${bt}/lib/d8.jar ${bt}/zipalign${x} ${bt}/lib/apksigner.jar
              ${android_jar} ${sdl_so})
        if(NOT EXISTS ${f})
            message(FATAL_ERROR "xboxrecomp_android_app(${target}): ${f} is missing; "
                "run '<game> setup --android'")
        endif()
    endforeach()
    list(LENGTH sdl_jar n)
    if(NOT n EQUAL 1)
        message(FATAL_ERROR "xboxrecomp_android_app(${target}): expected one SDL3-*.jar in "
            "${XBOXRECOMP_ANDROID_SDL3}/share/java/SDL3, found '${sdl_jar}'")
    endif()
    if(XBOXRECOMP_ANDROID_JAVA_HOME)
        set(jhome ${XBOXRECOMP_ANDROID_JAVA_HOME})
    else()
        find_program(_java java REQUIRED)
        get_filename_component(jhome ${_java} REALPATH)
        get_filename_component(jhome ${jhome} DIRECTORY)
        get_filename_component(jhome ${jhome} DIRECTORY)
    endif()
    file(TO_CMAKE_PATH "${jhome}" jhome)
    set(javac ${jhome}/bin/javac${x})
    set(jar ${jhome}/bin/jar${x})
    # The build-tools' d8 and apksigner wrappers are shell scripts (.bat on
    # Windows) that look for java on PATH; the JDK's java runs their jars
    # directly, with the wrappers' heap.
    set(d8 ${jhome}/bin/java${x} -Xmx2G -cp ${bt}/lib/d8.jar com.android.tools.r8.D8)
    set(apksigner ${jhome}/bin/java${x} -Xmx2G -jar ${bt}/lib/apksigner.jar)
    foreach(f ${javac} ${jar} ${jhome}/bin/java${x})
        if(NOT EXISTS ${f})
            message(FATAL_ERROR "xboxrecomp_android_app(${target}): ${f} is missing; "
                "XBOXRECOMP_ANDROID_JAVA_HOME must be a JDK ('<game> setup --android')")
        endif()
    endforeach()
    # javac's classpath separator is the host's. The custom commands are
    # VERBATIM, so a build folder with spaces stays one argument on every
    # host.
    if(CMAKE_HOST_WIN32)
        set(cpsep "$<SEMICOLON>")
    else()
        set(cpsep ":")
    endif()

    # The library: SDL's Java side loads libmain.so and calls SDL_main.
    target_sources(${target} PRIVATE ${_host})
    set_target_properties(${target} PROPERTIES OUTPUT_NAME main)
    target_link_libraries(${target} PRIVATE android log)
    # NDK r30's default; said here so any loader page size maps it. The
    # runtime refuses pages that are not 4 KB on its own (D4).
    target_link_options(${target} PRIVATE -Wl,-z,max-page-size=16384)
    # The game is a library here, so every call between its own functions
    # (the recompiled code's ~4.5k direct callees, the runtime's) went
    # through a PLT stub, as if another library could replace them. None
    # can: bind them inside libmain.so.
    target_link_options(${target} PRIVATE -Wl,-Bsymbolic-functions)

    set(w ${CMAKE_CURRENT_BINARY_DIR}/${target}_apk)
    if(NOT PROJECT_VERSION)
        set(XBR_VERSION_NAME 1.0)
    else()
        set(XBR_VERSION_NAME ${PROJECT_VERSION})
    endif()
    # strings.xml takes the label escaped for XML and aapt2 (an & or ' in a
    # game's name broke aapt2 compile); the APK's file name keeps A_NAME.
    xbr_android_res_escape(XBR_LABEL "${A_NAME}")
    set(XBR_PACKAGE "${A_PACKAGE}")
    set(XBR_VERSION_CODE ${XBOXRECOMP_ANDROID_VERSION_CODE})
    set(XBR_MIN_SDK ${ANDROID_NATIVE_API_LEVEL})
    if(NOT XBR_MIN_SDK)
        set(XBR_MIN_SDK 30)
    endif()
    set(XBR_TARGET_SDK ${XBOXRECOMP_ANDROID_TARGET_SDK})
    if(XBOXRECOMP_PB_GLES)
        set(XBR_GLES_VERSION 0x00030000)
    else()
        set(XBR_GLES_VERSION 0x00020000)
    endif()
    if(XBOXRECOMP_ANDROID_DEBUGGABLE)
        set(XBR_DEBUGGABLE true)
    else()
        set(XBR_DEBUGGABLE false)
    endif()

    # Resources: the label, and the icon when there is one.
    set(res ${w}/res)
    file(REMOVE_RECURSE ${res})
    configure_file(${_dir}/strings.xml.in ${res}/values/strings.xml @ONLY)
    set(XBR_ICON_ATTR "")
    set(icon_files)
    if(A_ICON_DIR AND EXISTS ${A_ICON_DIR}/mipmap-mdpi/ic_launcher.png)
        set(XBR_ICON_ATTR "android:icon=\"@mipmap/ic_launcher\"")
        # values/ holds the adaptive icon's background colour, which
        # mipmap-anydpi-v26/ic_launcher.xml names: without it aapt2 link fails.
        # Its file name differs from strings.xml's, so the two merge.
        file(GLOB_RECURSE icon_files RELATIVE ${A_ICON_DIR}
            ${A_ICON_DIR}/mipmap-*/* ${A_ICON_DIR}/values/*)
        foreach(f IN LISTS icon_files)
            # configure_file: a new icon (a new XBE) reconfigures and recopies.
            configure_file(${A_ICON_DIR}/${f} ${res}/${f} COPYONLY)
        endforeach()
        message(STATUS "${target}: Android launcher icon from ${A_ICON_DIR}")
    else()
        message(STATUS "${target}: no Android launcher icon (${A_ICON_DIR}): "
            "run '<game> setup --android' to make it from the game's XBE")
    endif()
    configure_file(${_dir}/AndroidManifest.xml.in ${w}/AndroidManifest.xml @ONLY)
    file(GLOB_RECURSE res_files ${res}/*)

    # Assets, staged under the names the app reads.
    set(assets ${w}/assets)
    file(REMOVE_RECURSE ${assets})
    configure_file(${A_LAUNCH_ENV} ${assets}/launch.env.default COPYONLY)
    set(names launch.env.default)
    if(A_CONFIG_DEFAULT)
        configure_file(${A_CONFIG_DEFAULT} ${assets}/config.default.toml COPYONLY)
        list(APPEND names config.default.toml)
    endif()
    foreach(f IN LISTS A_ASSETS)
        get_filename_component(nm ${f} NAME)
        configure_file(${f} ${assets}/${nm} COPYONLY)
        list(APPEND names ${nm})
    endforeach()
    list(TRANSFORM names PREPEND ${assets}/ OUTPUT_VARIABLE asset_paths)
    # Commas, not a CMake list: the generator writes a list's semicolons
    # into the shell line as is, which then runs as two commands.
    list(JOIN names "," names_csv)
    add_custom_command(
        OUTPUT ${assets}/xbr-assets.txt
        COMMAND ${CMAKE_COMMAND} -DDIR=${assets} -DOUT=${assets}/xbr-assets.txt
                -DFILES=${names_csv} -P ${_dir}/assets_list.cmake
        DEPENDS ${asset_paths} ${_dir}/assets_list.cmake
        COMMENT "${target}: the APK's asset list"
        VERBATIM)

    # 2. aapt2: compiled resources, then the base APK (manifest, resources,
    # assets; no code yet).
    add_custom_command(
        OUTPUT ${w}/res.zip
        COMMAND ${bt}/aapt2${x} compile --dir ${res} -o ${w}/res.zip
        DEPENDS ${res_files}
        COMMENT "${target}: aapt2 compile"
        VERBATIM)
    add_custom_command(
        OUTPUT ${w}/base.apk
        COMMAND ${bt}/aapt2${x} link -o ${w}/base.apk -I ${android_jar}
                --manifest ${w}/AndroidManifest.xml -A ${assets} ${w}/res.zip
        DEPENDS ${w}/res.zip ${w}/AndroidManifest.xml ${asset_paths} ${assets}/xbr-assets.txt
        COMMENT "${target}: aapt2 link"
        VERBATIM)

    # 3. The Java: XbrActivity against android.jar and SDL's jar; class
    # files at 17, which d8 reads whatever the JDK.
    add_custom_command(
        OUTPUT ${w}/dex/classes.dex
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${w}/classes ${w}/dex
        COMMAND ${CMAKE_COMMAND} -E make_directory ${w}/classes ${w}/dex
        COMMAND ${javac} --release 17 -encoding utf-8 -nowarn
                -cp ${android_jar}${cpsep}${sdl_jar} -d ${w}/classes ${_dir}/XbrActivity.java
        COMMAND ${d8} --release --min-api ${XBR_MIN_SDK} --lib ${android_jar}
                --output ${w}/dex ${w}/classes/org/xboxrecomp/host/XbrActivity.class ${sdl_jar}
        DEPENDS ${_dir}/XbrActivity.java ${sdl_jar} ${android_jar}
        COMMENT "${target}: javac and d8"
        VERBATIM)

    # 4. Code and native libraries into the APK; the libraries stored.
    set(lib ${w}/stage/lib/arm64-v8a)
    add_custom_command(
        OUTPUT ${w}/unaligned.apk
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${w}/stage ${w}/unaligned.apk
        COMMAND ${CMAKE_COMMAND} -E make_directory ${lib}
        COMMAND ${CMAKE_COMMAND} -E copy ${w}/base.apk ${w}/unaligned.apk
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${target}> ${lib}/libmain.so
        COMMAND ${CMAKE_COMMAND} -E copy ${sdl_so} ${lib}/libSDL3.so
        COMMAND ${CMAKE_COMMAND} -E copy ${w}/dex/classes.dex ${w}/stage/classes.dex
        COMMAND ${jar} --update --no-manifest --file ${w}/unaligned.apk -C ${w}/stage classes.dex
        COMMAND ${jar} --update --no-manifest --no-compress --file ${w}/unaligned.apk
                -C ${w}/stage lib/arm64-v8a/libmain.so -C ${w}/stage lib/arm64-v8a/libSDL3.so
        DEPENDS ${w}/base.apk ${w}/dex/classes.dex ${target} ${sdl_so}
        COMMENT "${target}: classes.dex and the native libraries"
        VERBATIM)

    # 5. Align and sign. The key is the user's one debug keystore, so an
    # adb install -r from any tree replaces the app in place and keeps its
    # files (an uninstall would delete the game files and saves).
    set(apk ${CMAKE_CURRENT_BINARY_DIR}/${A_NAME}.apk)
    add_custom_command(
        OUTPUT ${apk}
        COMMAND ${bt}/zipalign${x} -P 16 -f 4 ${w}/unaligned.apk ${w}/aligned.apk
        COMMAND ${apksigner} sign --ks ${XBOXRECOMP_ANDROID_KEYSTORE}
                --ks-pass pass:android --ks-key-alias androiddebugkey --key-pass pass:android
                --out ${apk} ${w}/aligned.apk
        COMMAND ${apksigner} verify ${apk}
        DEPENDS ${w}/unaligned.apk ${XBOXRECOMP_ANDROID_KEYSTORE}
        COMMENT "${target}: zipalign, apksigner sign and verify -> ${A_NAME}.apk"
        VERBATIM)
    add_custom_target(${target}_apk ALL DEPENDS ${apk})
    set_property(TARGET ${target} PROPERTY XBOXRECOMP_ANDROID_APK ${apk})
endfunction()

# xboxrecomp_ios_app(<target> NAME <display name> BUNDLE_ID <id>
#                    LAUNCH_ENV <file> [CONFIG_DEFAULT <file>] [EVA])
#
# Makes a title's executable the iOS/iPadOS app (the iPadOS port spec, D3):
# an app bundle from cmake/ios/Info.plist.in (Files and Finder see its
# Documents, landscape, game controllers, a blank launch screen), with
# src/platform/ios_host.m as its main, which calls the title's
# recomp_title_main. LAUNCH_ENV is copied into the bundle as
# launch.env.default and CONFIG_DEFAULT as config.default.toml, beside the
# executable, where ios_host.m and recomp_exe_dir look. EVA signs with the
# Extended Virtual Addressing entitlement (paid teams only). The signing
# team comes from -DCMAKE_XCODE_ATTRIBUTE_DEVELOPMENT_TEAM on the command
# line, never from a repo. No icon: no game art goes in a repo.
#
# Generator: Xcode (-G Xcode -DCMAKE_SYSTEM_NAME=iOS). Device or Simulator
# is picked at configure time (-DCMAKE_OSX_SYSROOT=iphoneos|iphonesimulator),
# one build tree each: a title links the SDL3 built for that SDK
# (external/sdl3-ios/<sdk>), which it selects when it configures.

function(xboxrecomp_ios_app target)
    # The toolkit's own files, wherever the game includes it from.
    set(_XBOXRECOMP_IOS_DIR ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ios)
    set(_XBOXRECOMP_IOS_HOST ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/platform/ios_host.m)
    cmake_parse_arguments(A "EVA" "NAME;BUNDLE_ID;LAUNCH_ENV;CONFIG_DEFAULT" "" ${ARGN})
    if(NOT A_NAME OR NOT A_BUNDLE_ID OR NOT A_LAUNCH_ENV)
        message(FATAL_ERROR "xboxrecomp_ios_app(${target}): NAME, BUNDLE_ID and LAUNCH_ENV are required")
    endif()
    target_sources(${target} PRIVATE ${_XBOXRECOMP_IOS_HOST})
    set_source_files_properties(${_XBOXRECOMP_IOS_HOST} PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(${target} PRIVATE "-framework Foundation" "-framework UIKit")

    # Staged under the names the bundle holds, then copied in as resources
    # (an iOS bundle is flat: resources sit beside the executable).
    set(stage ${CMAKE_CURRENT_BINARY_DIR}/${target}_ios)
    configure_file(${A_LAUNCH_ENV} ${stage}/launch.env.default COPYONLY)
    set(res ${stage}/launch.env.default)
    if(A_CONFIG_DEFAULT)
        configure_file(${A_CONFIG_DEFAULT} ${stage}/config.default.toml COPYONLY)
        list(APPEND res ${stage}/config.default.toml)
    endif()
    target_sources(${target} PRIVATE ${res})

    if(NOT PROJECT_VERSION)
        set(ver 1.0)
    else()
        set(ver ${PROJECT_VERSION})
    endif()
    set_target_properties(${target} PROPERTIES
        MACOSX_BUNDLE ON
        MACOSX_BUNDLE_INFO_PLIST ${_XBOXRECOMP_IOS_DIR}/Info.plist.in
        MACOSX_BUNDLE_BUNDLE_NAME "${A_NAME}"
        MACOSX_BUNDLE_GUI_IDENTIFIER "${A_BUNDLE_ID}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${ver}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${ver}"
        RESOURCE "${res}"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${A_BUNDLE_ID}"
        # iPhone and iPad: BLiNX 1 runs on an iPhone 17 Pro as on the iPad
        # (the 4 GB window held, about 0.9 GB used of 2.5 GB available).
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Automatic"
        XCODE_ATTRIBUTE_ENABLE_BITCODE "NO"
        # The fault handler names the generated function from the symbol
        # table, as on the other hosts: keep it.
        XCODE_ATTRIBUTE_STRIP_INSTALLED_PRODUCT "NO"
        XCODE_ATTRIBUTE_DEAD_CODE_STRIPPING "NO")
    if(A_EVA)
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS ${_XBOXRECOMP_IOS_DIR}/eva.entitlements)
    endif()
endfunction()

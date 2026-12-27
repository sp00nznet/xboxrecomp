# xboxrecomp_mods(<target>)
#
# Compiles a game's mod packages and their generated registration table into
# <target> (drop-in mods D5, D7). The game calls it once, after
# add_subdirectory(xboxrecomp), guarded so an older toolkit stops the
# configure instead of building without mods:
#
#   if(COMMAND xboxrecomp_mods)
#       xboxrecomp_mods(blinx1_recomp)
#   else()
#       message(FATAL_ERROR "this toolkit has no xboxrecomp_mods(); ...")
#   endif()
#
# What it reads, first found:
#   - XBR_MODS_CMAKE, the build set the CLI generated (the CLI passes
#     -DXBR_MODS_CMAKE=<out>/mods/xbr_mods.cmake; a relative path is the
#     build tree's);
#   - <game root>/mods/xbr_mods.builtin.cmake: the game's tracked table of
#     its built-in packages, which `<game> mods generate --builtin` writes.
#     So a configure that never ran the CLI (Xcode for iOS, a hand cmake)
#     still builds every built-in.
# Neither there is an error: a game that calls this has packages, and a
# build that silently left them out would ship without its reference look.
# For tests and odd layouts, LIST <file> and BUILTIN <file> stand in for
# the second, and SLOTS <file> names the slot file; XBR_MODS_CMAKE still
# comes first.
#
# With XBOXRECOMP_ENHANCE off it does nothing at all: no source, no define,
# so xbr_mods_register() does not exist either. The game's call to it sits
# under XBR_HAVE_MOD_TABLE (or RECOMP_ENV_HAVE_ENHANCE_KEYS), as D5's does.
#
# The list file (schema 1) is CMake that only sets variables. A relative
# path in it is relative to the list file's folder, except a package's
# sources and include dirs, which are relative to that package's DIR. Every
# package sets all four of its variables (an empty INCLUDES or DEFINES too),
# so nothing of the same name in the caller's scope leaks in:
#
#   set(XBR_MODS_SCHEMA 1)
#   set(XBR_MODS_TABLE "xbr_mods.c")          # the generated table (D5)
#   set(XBR_MODS_PACKAGES "draw_distance;demo_shuffle")   # (order, id) order
#   set(XBR_MODS_PKG_demo_shuffle_DIR "/path/to/mods/demo_shuffle")
#   set(XBR_MODS_PKG_demo_shuffle_SOURCES "src/demo_shuffle.c")
#   set(XBR_MODS_PKG_demo_shuffle_INCLUDES "include")      # may be ""
#   set(XBR_MODS_PKG_demo_shuffle_DEFINES "DS_FOO=1")      # may be ""
#   set(XBR_MODS_ENV_HEADER "recomp_env_mods.h")   # optional (D7)
#   set(XBR_MODS_SLOTS_FILE "../src/recomp/gen/recomp_hook_slots.c")  # optional
#   set(XBR_MODS_REQUIRED_SLOTS "draw_distance|0x0009AD80|gfx_sphere_visible")
#
# What it does with it:
#   - the table and every package source join <target>, each source with its
#     package's include dirs and defines (per source, so one package's never
#     reach another's or the game's), and XBR_HAVE_MOD_TABLE=1 on <target>;
#   - paths: a third-party package sits outside the game tree and the build
#     tree (the player's mods folder), and so may the CLI's generated
#     folder. Compiled in place, their absolute paths would reach the exe:
#     through __FILE__, the debug info, and the object file names CMake
#     derives from a source's full path (CMakeFiles/<t>.dir/<full path>/...),
#     which a -g macOS link's debug map and a Windows PDB's module list
#     record. So such a folder is staged first: every file of the package
#     (but .git and other dot entries, and directories) is copied, only
#     when it changed, to <build>/xbr_mods/t/<target>/pkg/<id>/, and a staged
#     file the package no longer has is removed (with the stage of a
#     package that left the build set), so a deleted header fails the
#     build as it would in place. The table goes to
#     <build>/xbr_mods/t/<target>/gen/, and the env header, when its own
#     folder is outside both trees, to <build>/xbr_mods/env/. Package ids
#     must match [A-Za-z_][A-Za-z0-9_]*. The
#     copies are compiled, with -ffile-prefix-map so __FILE__ reads
#     mods/<id>/... and mods-gen/.... What can remain is the build tree's
#     own path, as for every other source of the game. A package in
#     the game tree or the build tree is compiled where it is;
#   - env rows (D7): with XBR_MODS_ENV_HEADER, its folder is put on
#     recomp_env's include path and RECOMP_ENV_HAVE_MOD_KEYS defined there,
#     both PUBLIC, the way a game adds its own keys, so the toolkit's TUs
#     (mod.c's env_id) and the game's agree on the table. There is one
#     table: a second call naming a different env header stops;
#   - hook slots: each XBR_MODS_REQUIRED_SLOTS entry (mod|VA|name) must have
#     its slot in the generated slot file (SLOTS, else XBR_MODS_SLOTS_FILE,
#     else <game root>/src/recomp/gen/recomp_hook_slots.c). The check
#     matches the text "{ 0x%08Xu," that the CLI's slot writer (hooks.py,
#     slots_c) emits per slot. A missing one stops the configure naming the
#     mod and the VA: without its slot a hook is refused at run time with
#     one log line, and the mod ships half wired (a CLI at an old pin
#     generates slots only from game.toml).
#
# The list file, the staged packages' files and folder listings, the env
# header and the slot file are configure dependencies, so a change to any of
# them re-runs this.

include_guard(GLOBAL)
include(CheckCCompilerFlag)

set_property(GLOBAL PROPERTY XBR_MODS_TOOLKIT_DIR "${CMAKE_CURRENT_LIST_DIR}/..")

# path made absolute against base (a list file's or a package's folder).
function(_xbr_mods_abs out path base)
    if(IS_ABSOLUTE "${path}")
        set(_p "${path}")
    else()
        set(_p "${base}/${path}")
    endif()
    get_filename_component(_p "${_p}" ABSOLUTE)
    set(${out} "${_p}" PARENT_SCOPE)
endfunction()

# The -ffile-prefix-map options for dir=name, and its real path's when a
# link leads there (the compiler sees whichever path CMake passes).
function(_xbr_mods_maps out dir name)
    set(_o "-ffile-prefix-map=${dir}=${name}")
    get_filename_component(_real "${dir}" REALPATH)
    if(NOT _real STREQUAL dir)
        list(APPEND _o "-ffile-prefix-map=${_real}=${name}")
    endif()
    set(${out} "${_o}" PARENT_SCOPE)
endfunction()

# Stages src (a file) as dst, copied only when its bytes changed, so a
# reconfigure does not recompile it.
function(_xbr_mods_stage src dst)
    configure_file("${src}" "${dst}" COPYONLY)
endfunction()

# Removes every file under dir whose path relative to dir is not in keep,
# or whose top-level folder is not (keep names files, or top-level
# folders), then every folder left empty, nested ones first. Run before
# staging: on a case-insensitive file system a file renamed by case only
# (Foo.h to foo.h) is then copied afresh, not pruned after the copy.
function(_xbr_mods_prune dir keep)
    if(NOT IS_DIRECTORY "${dir}")
        return()
    endif()
    file(GLOB_RECURSE _have LIST_DIRECTORIES false RELATIVE "${dir}" "${dir}/*")
    foreach(_h IN LISTS _have)
        string(REGEX REPLACE "/.*" "" _top "${_h}")
        if(NOT _h IN_LIST keep AND NOT _top IN_LIST keep)
            file(REMOVE "${dir}/${_h}")
        endif()
    endforeach()
    file(GLOB_RECURSE _dirs LIST_DIRECTORIES true "${dir}/*")
    list(SORT _dirs ORDER DESCENDING)       # a folder after its children
    foreach(_d IN LISTS _dirs)
        if(IS_DIRECTORY "${_d}")
            file(GLOB _left "${_d}/*")
            if(NOT _left)
                file(REMOVE_RECURSE "${_d}")
            endif()
        endif()
    endforeach()
endfunction()

# The files of a package folder, relative to root, into out: dot entries
# (.git) are skipped and so never watched; a link to a folder is skipped
# with a warning (its target may be anywhere). Each folder's listing is a
# configure dependency (CONFIGURE_DEPENDS, one folder at a time), so a
# file added to the package re-runs the configure.
function(_xbr_mods_list out root rel)
    set(_r "")
    file(GLOB _names CONFIGURE_DEPENDS LIST_DIRECTORIES true RELATIVE "${root}" "${root}/${rel}*")
    foreach(_n IN LISTS _names)
        get_filename_component(_base "${_n}" NAME)
        if(_base MATCHES "^\\.")
            continue()
        endif()
        if(IS_DIRECTORY "${root}/${_n}")
            if(IS_SYMLINK "${root}/${_n}")
                message(WARNING "xboxrecomp_mods: ${root}/${_n} is a link to a folder; "
                    "it is not staged, so nothing in it builds")
                continue()
            endif()
            _xbr_mods_list(_sub "${root}" "${_n}/")
            list(APPEND _r ${_sub})
        else()
            list(APPEND _r "${_n}")
        endif()
    endforeach()
    set(${out} "${_r}" PARENT_SCOPE)
endfunction()

# At the end of the top-level configure: the env stage goes when no call
# staged a header this run.
function(_xbr_mods_env_sweep)
    get_property(_staged GLOBAL PROPERTY XBR_MODS_ENV_STAGED)
    if(NOT _staged)
        file(REMOVE_RECURSE "${CMAKE_BINARY_DIR}/xbr_mods/env")
    endif()
endfunction()

# 1 when path is dir or under it.
function(_xbr_mods_under out path dir)
    file(RELATIVE_PATH _rel "${dir}" "${path}")
    if(_rel STREQUAL "" OR (NOT IS_ABSOLUTE "${_rel}" AND NOT _rel MATCHES "^\\.\\.(/|$)"))
        set(${out} 1 PARENT_SCOPE)
    else()
        set(${out} 0 PARENT_SCOPE)
    endif()
endfunction()

function(xboxrecomp_mods target)
    if(NOT XBOXRECOMP_ENHANCE)
        return()
    endif()
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "LIST;BUILTIN;SLOTS" "")
    if(ARG_UNPARSED_ARGUMENTS)
        message(FATAL_ERROR "xboxrecomp_mods(${target}): unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
    endif()
    if(NOT TARGET ${target})
        message(FATAL_ERROR "xboxrecomp_mods: no target ${target}")
    endif()
    get_property(_tk GLOBAL PROPERTY XBR_MODS_TOOLKIT_DIR)

    if(XBR_MODS_CMAKE)
        _xbr_mods_abs(_list "${XBR_MODS_CMAKE}" "${CMAKE_BINARY_DIR}")
    elseif(ARG_LIST)
        _xbr_mods_abs(_list "${ARG_LIST}" "${CMAKE_CURRENT_SOURCE_DIR}")
    elseif(ARG_BUILTIN)
        _xbr_mods_abs(_list "${ARG_BUILTIN}" "${CMAKE_CURRENT_SOURCE_DIR}")
    else()
        set(_list "${CMAKE_SOURCE_DIR}/mods/xbr_mods.builtin.cmake")
    endif()
    if(NOT EXISTS "${_list}")
        message(FATAL_ERROR "xboxrecomp_mods(${target}): no mod list at ${_list}. "
            "Build through the game's CLI, which passes XBR_MODS_CMAKE, or write the "
            "tracked built-in table with `<game> mods generate --builtin`.")
    endif()
    get_filename_component(_ldir "${_list}" DIRECTORY)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_list}")

    # The list only sets variables, read here in this function's scope. Set
    # empty, not unset: an unset name would read a cache entry of the same
    # name (a -D on the configure line).
    foreach(_v SCHEMA TABLE PACKAGES ENV_HEADER SLOTS_FILE REQUIRED_SLOTS)
        set(XBR_MODS_${_v} "")
    endforeach()
    include("${_list}")
    if(NOT XBR_MODS_SCHEMA STREQUAL "1")
        message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list} has schema "
            "'${XBR_MODS_SCHEMA}', this toolkit reads 1. Regenerate it with this "
            "toolkit's CLI, or use a toolkit that reads it.")
    endif()
    if(NOT XBR_MODS_TABLE)
        message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list} names no XBR_MODS_TABLE")
    endif()

    # ---- the hook slots the built-ins need --------------------------------
    if(XBR_MODS_REQUIRED_SLOTS)
        if(ARG_SLOTS)
            _xbr_mods_abs(_slots "${ARG_SLOTS}" "${CMAKE_CURRENT_SOURCE_DIR}")
        elseif(XBR_MODS_SLOTS_FILE)
            _xbr_mods_abs(_slots "${XBR_MODS_SLOTS_FILE}" "${_ldir}")
        else()
            set(_slots "${CMAKE_SOURCE_DIR}/src/recomp/gen/recomp_hook_slots.c")
        endif()
        set(_text "")
        if(EXISTS "${_slots}")
            file(READ "${_slots}" _text)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_slots}")
        endif()
        set(_missing "")
        foreach(_req IN LISTS XBR_MODS_REQUIRED_SLOTS)
            string(REPLACE "|" ";" _f "${_req}")
            list(LENGTH _f _nf)
            if(NOT _nf EQUAL 3)
                message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list}: required slot "
                    "'${_req}' is not mod|VA|name")
            endif()
            list(GET _f 0 _mod)
            list(GET _f 1 _va)
            list(GET _f 2 _fn)
            # The slot table spells a VA as 0x%08Xu (hooks.slots_c).
            string(TOUPPER "${_va}" _hex)
            string(REGEX REPLACE "^0X" "" _hex "${_hex}")
            if(NOT _hex MATCHES "^[0-9A-F]+$")
                message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list}: required slot "
                    "'${_req}' has no hex VA")
            endif()
            string(LENGTH "${_hex}" _len)
            while(_len LESS 8)
                string(PREPEND _hex "0")
                math(EXPR _len "${_len} + 1")
            endwhile()
            string(FIND "${_text}" "{ 0x${_hex}u," _at)
            if(_at LESS 0)
                string(APPEND _missing "\n  ${_mod}: 0x${_hex} (${_fn})")
            endif()
        endforeach()
        if(_missing)
            if(NOT EXISTS "${_slots}")
                set(_why "there is no ${_slots}")
            else()
                set(_why "${_slots} has no slot for")
            endif()
            message(FATAL_ERROR "xboxrecomp_mods(${target}): a built-in mod's hook slot "
                "is missing: ${_why}:${_missing}\n"
                "Without it the mod's hook is refused at run time and the mod runs half "
                "wired. Regenerate gen/ with a CLI that merges the packages' hooks, or keep "
                "the function in game.toml [mods] hook_functions.")
        endif()
    endif()

    # ---- staging and the prefix maps ----------------------------------------
    check_c_compiler_flag("-ffile-prefix-map=/a=b" _xr_has_prefix_map)
    # Per target under t/, so no target's name can meet another's stage or
    # the env stage.
    set(_stage "${CMAKE_BINARY_DIR}/xbr_mods/t/${target}/pkg")
    set(_gstage "${CMAKE_BINARY_DIR}/xbr_mods/t/${target}/gen")
    get_property(_swept GLOBAL PROPERTY XBR_MODS_ENV_SWEEP)
    if(NOT _swept)
        set_property(GLOBAL PROPERTY XBR_MODS_ENV_SWEEP 1)
        cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL _xbr_mods_env_sweep)
    endif()
    set(_pkg_maps "")
    set(_gen_maps "")
    if(_xr_has_prefix_map)
        _xbr_mods_maps(_pkg_maps "${_stage}" "mods")
        _xbr_mods_maps(_gen_maps "${_gstage}" "mods-gen")
    endif()
    # A folder outside both trees is staged (above, "paths").
    _xbr_mods_under(_in_src "${_ldir}" "${CMAKE_SOURCE_DIR}")
    _xbr_mods_under(_in_bin "${_ldir}" "${CMAKE_BINARY_DIR}")
    if(_in_src OR _in_bin)
        set(_gen_out 0)
    else()
        set(_gen_out 1)
    endif()

    # ---- the table and the packages ----------------------------------------
    _xbr_mods_abs(_table "${XBR_MODS_TABLE}" "${_ldir}")
    if(NOT EXISTS "${_table}")
        message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list} names the table "
            "${_table}, which is not there")
    endif()
    if(_gen_out)
        get_filename_component(_tn "${_table}" NAME)
        _xbr_mods_prune("${_gstage}" "${_tn}")
        _xbr_mods_stage("${_table}" "${_gstage}/${_tn}")
        set(_table "${_gstage}/${_tn}")
    else()
        file(REMOVE_RECURSE "${_gstage}")
    endif()
    target_sources(${target} PRIVATE "${_table}")
    set_source_files_properties("${_table}" TARGET_DIRECTORY ${target} PROPERTIES
        INCLUDE_DIRECTORIES "${_tk}/src/enhance"
        COMPILE_OPTIONS "${_gen_maps}")
    # An id names a folder of the stage and a CMake variable: nothing that
    # could leave the stage or be read as a path.
    foreach(_id IN LISTS XBR_MODS_PACKAGES)
        if(NOT _id MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
            message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list}: package id '${_id}' "
                "is not [A-Za-z_][A-Za-z0-9_]*")
        endif()
    endforeach()
    set(_staged "")
    foreach(_id IN LISTS XBR_MODS_PACKAGES)
        if(NOT XBR_MODS_PKG_${_id}_DIR OR NOT XBR_MODS_PKG_${_id}_SOURCES)
            message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list}: package ${_id} "
                "has no DIR or no SOURCES")
        endif()
        _xbr_mods_abs(_pdir "${XBR_MODS_PKG_${_id}_DIR}" "${_ldir}")
        _xbr_mods_under(_in_src "${_pdir}" "${CMAKE_SOURCE_DIR}")
        _xbr_mods_under(_in_bin "${_pdir}" "${CMAKE_BINARY_DIR}")
        # The sources must be in the package itself: a staged copy of one
        # since deleted would otherwise build on.
        foreach(_s IN LISTS XBR_MODS_PKG_${_id}_SOURCES)
            _xbr_mods_abs(_a "${_s}" "${_pdir}")
            if(NOT EXISTS "${_a}" OR IS_DIRECTORY "${_a}")
                message(FATAL_ERROR "xboxrecomp_mods(${target}): package ${_id}: no source ${_a}")
            endif()
        endforeach()
        set(_maps "")
        if(NOT _in_src AND NOT _in_bin)
            # The whole package, so its headers and relative includes come
            # along (_xbr_mods_list: no dot entries, no linked folders).
            # A file deleted or renamed in the package leaves the stage
            # first, so a removed header fails the build as it would in
            # place.
            _xbr_mods_list(_files "${_pdir}" "")
            _xbr_mods_prune("${_stage}/${_id}" "${_files}")
            foreach(_f IN LISTS _files)
                _xbr_mods_stage("${_pdir}/${_f}" "${_stage}/${_id}/${_f}")
            endforeach()
            list(APPEND _staged "${_id}")
            set(_pdir "${_stage}/${_id}")
            set(_maps ${_pkg_maps})
        endif()
        set(_incs "")
        foreach(_i IN LISTS XBR_MODS_PKG_${_id}_INCLUDES)
            _xbr_mods_abs(_a "${_i}" "${_pdir}")
            list(APPEND _incs "${_a}")
        endforeach()
        foreach(_s IN LISTS XBR_MODS_PKG_${_id}_SOURCES)
            _xbr_mods_abs(_a "${_s}" "${_pdir}")
            target_sources(${target} PRIVATE "${_a}")
            set_source_files_properties("${_a}" TARGET_DIRECTORY ${target} PROPERTIES
                INCLUDE_DIRECTORIES "${_incs}"
                COMPILE_DEFINITIONS "${XBR_MODS_PKG_${_id}_DEFINES}"
                COMPILE_OPTIONS "${_maps}")
        endforeach()
    endforeach()
    # A package that left the build set (or moved into a tree) leaves the
    # stage.
    _xbr_mods_prune("${_stage}" "${_staged}")
    target_compile_definitions(${target} PRIVATE XBR_HAVE_MOD_TABLE=1)

    # ---- the packages' env rows (D7) ------------------------------------------
    if(XBR_MODS_ENV_HEADER)
        _xbr_mods_abs(_envh "${XBR_MODS_ENV_HEADER}" "${_ldir}")
        if(NOT EXISTS "${_envh}")
            message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_list} names the env header "
                "${_envh}, which is not there")
        endif()
        get_filename_component(_envn "${_envh}" NAME)
        if(NOT _envn STREQUAL "recomp_env_mods.h")
            message(FATAL_ERROR "xboxrecomp_mods(${target}): the env header must be named "
                "recomp_env_mods.h (recomp_env.h includes it by that name), not ${_envn}")
        endif()
        if(NOT TARGET recomp_env)
            message(FATAL_ERROR "xboxrecomp_mods(${target}): no recomp_env target for the "
                "packages' env rows; call it after add_subdirectory(xboxrecomp)")
        endif()
        # One env table for the whole program: a second call must name the
        # same rows.
        file(SHA256 "${_envh}" _envsum)
        get_property(_seen GLOBAL PROPERTY XBR_MODS_ENV_SUM)
        if(_seen AND NOT _seen STREQUAL _envsum)
            get_property(_seenp GLOBAL PROPERTY XBR_MODS_ENV_PATH)
            message(FATAL_ERROR "xboxrecomp_mods(${target}): ${_envh} differs from "
                "${_seenp}, which an earlier call put on recomp_env; the program has "
                "one env table")
        endif()
        if(NOT _seen)
            set_property(GLOBAL PROPERTY XBR_MODS_ENV_SUM "${_envsum}")
            set_property(GLOBAL PROPERTY XBR_MODS_ENV_PATH "${_envh}")
            get_filename_component(_envd "${_envh}" DIRECTORY)
            _xbr_mods_under(_in_src "${_envd}" "${CMAKE_SOURCE_DIR}")
            _xbr_mods_under(_in_bin "${_envd}" "${CMAKE_BINARY_DIR}")
            if(NOT _in_src AND NOT _in_bin)
                set(_envd "${CMAKE_BINARY_DIR}/xbr_mods/env")
                _xbr_mods_stage("${_envh}" "${_envd}/recomp_env_mods.h")
                set_property(GLOBAL PROPERTY XBR_MODS_ENV_STAGED 1)
            endif()
            target_include_directories(recomp_env PUBLIC "${_envd}")
            target_compile_definitions(recomp_env PUBLIC RECOMP_ENV_HAVE_MOD_KEYS)
        endif()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_envh}")
    endif()
endfunction()

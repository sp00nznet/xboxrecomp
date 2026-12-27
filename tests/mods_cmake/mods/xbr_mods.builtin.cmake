# The fixture game's tracked built-in table, as `<game> mods generate
# --builtin` would write it (schema 1, cmake/xboxrecomp_mods.cmake): the
# fallback a configure without the CLI reads. Relative paths are this
# folder's.
set(XBR_MODS_SCHEMA 1)
set(XBR_MODS_TABLE "xbr_mods.builtin.c")
set(XBR_MODS_PACKAGES "core")
set(XBR_MODS_PKG_core_DIR "core")
set(XBR_MODS_PKG_core_SOURCES "src/core.c")
set(XBR_MODS_PKG_core_INCLUDES "")
set(XBR_MODS_PKG_core_DEFINES "")
# core hooks the fixture's one generated slot (src/recomp/gen, the default
# slot file under the game root).
set(XBR_MODS_REQUIRED_SLOTS "core|0x7C9D0|demo_play_load")

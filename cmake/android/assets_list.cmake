# cmake -DDIR=<assets dir> -DOUT=<xbr-assets.txt> -DFILES=<name,...> -P assets_list.cmake
#
# The APK's asset list (android_app.cmake): "<sha256> <name>" per staged
# asset. android_host.c copies the listed files out of the APK, and copies
# them again only when this list changes (another build installed), since
# the native side cannot enumerate APK assets through SDL.
string(REPLACE "," ";" FILES "${FILES}")
set(lines "# xboxrecomp android assets\n")
foreach(f IN LISTS FILES)
    file(SHA256 "${DIR}/${f}" h)
    string(APPEND lines "${h} ${f}\n")
endforeach()
# LF on every host: file(WRITE) on a Windows host wrote CRLF, and
# android_host.c then looked for "launch.env.default\r" (no such asset).
file(CONFIGURE OUTPUT "${OUT}.tmp" CONTENT "${lines}" @ONLY NEWLINE_STYLE UNIX)
file(COPY_FILE "${OUT}.tmp" "${OUT}" ONLY_IF_DIFFERENT)
file(REMOVE "${OUT}.tmp")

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
file(WRITE "${OUT}.tmp" "${lines}")
file(COPY_FILE "${OUT}.tmp" "${OUT}" ONLY_IF_DIFFERENT)
file(REMOVE "${OUT}.tmp")

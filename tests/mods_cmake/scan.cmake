# cmake -DBIN=<exe> -DNEEDLES=<path;...> -DWANT=<text> -P scan.cmake
# Fails when the binary holds any needle's bytes (a folder a package or the
# generated table came from), or lacks WANT (the mapped __FILE__ a package
# logs, so the scan is known to see the strings at all).
file(READ "${BIN}" _hex HEX)
foreach(_n IN LISTS NEEDLES)
    string(HEX "${_n}" _nh)
    string(FIND "${_hex}" "${_nh}" _at)
    # Hex digits pair up: only an even offset is a real byte match.
    while(_at GREATER -1)
        math(EXPR _odd "${_at} % 2")
        if(NOT _odd)
            message(FATAL_ERROR "${BIN} holds the path ${_n}")
        endif()
        math(EXPR _from "${_at} + 1")
        string(SUBSTRING "${_hex}" ${_from} -1 _rest)
        string(FIND "${_rest}" "${_nh}" _at2)
        if(_at2 LESS 0)
            break()
        endif()
        math(EXPR _at "${_from} + ${_at2}")
    endwhile()
endforeach()
string(HEX "${WANT}" _wh)
string(FIND "${_hex}" "${_wh}" _at)
if(_at LESS 0)
    message(FATAL_ERROR "${BIN} lacks ${WANT}: the package's mapped __FILE__ is not there")
endif()
message(STATUS "${BIN}: no byte of ${NEEDLES}; ${WANT} present")

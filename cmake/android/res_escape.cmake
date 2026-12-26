# xbr_android_res_escape(<out var> <text>)
#
# <text> as the body of an Android string resource (res/values/strings.xml),
# for the launcher label. Two layers read it: the XML parser, which needs
# & and < (and > for symmetry) as entities, and aapt2's own string syntax,
# where a bare ' or " is an error or is dropped, a backslash starts an
# escape, and a leading @ or ? makes the whole value a resource or
# attribute reference. A label is the game's name ("Tony Hawk's ...",
# "Ratchet & Clank"), so each is escaped, not refused.
function(xbr_android_res_escape out text)
    string(REPLACE "\\" "\\\\" text "${text}")
    string(REPLACE "&" "&amp;" text "${text}")
    string(REPLACE "<" "&lt;" text "${text}")
    string(REPLACE ">" "&gt;" text "${text}")
    string(REPLACE "'" "\\'" text "${text}")
    string(REPLACE "\"" "\\\"" text "${text}")
    if(text MATCHES "^[@?]")
        string(PREPEND text "\\")
    endif()
    set(${out} "${text}" PARENT_SCOPE)
endfunction()

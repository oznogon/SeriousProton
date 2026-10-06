# Splits a two-stage .shader file ([vertex]/[fragment] markers, same convention
# as sp::Shader) into separate GLSL stage files for glslangValidator.
# Usage: cmake -DSHADER=<in> -DVERT_OUT=<out.vert> -DFRAG_OUT=<out.frag> -P SplitShader.cmake
file(READ "${SHADER}" _content)
# Normalize line endings.
string(REPLACE "\r\n" "\n" _content "${_content}")
string(REPLACE "\r" "\n" _content "${_content}")

set(_mode -1)
set(_vert "")
set(_frag "")
# NOTE: do NOT use foreach(IN LISTS) here: list iteration splits on ';' and
# would eat the semicolons that terminate every GLSL statement. Walk lines
# manually instead.
set(_rest "${_content}\n")
while(NOT _rest STREQUAL "")
    string(FIND "${_rest}" "\n" _pos)
    string(SUBSTRING "${_rest}" 0 ${_pos} _line)
    math(EXPR _next "${_pos} + 1")
    string(SUBSTRING "${_rest}" ${_next} -1 _rest)
    string(STRIP "${_line}" _stripped)
    string(TOLOWER "${_stripped}" _lower)
    if(_lower STREQUAL "[vertex]")
        set(_mode 0)
    elseif(_lower STREQUAL "[fragment]")
        set(_mode 1)
    elseif(_mode EQUAL 0)
        string(APPEND _vert "${_line}\n")
    elseif(_mode EQUAL 1)
        string(APPEND _frag "${_line}\n")
    endif()
endwhile()

if(_mode EQUAL -1)
    message(FATAL_ERROR "SplitShader: no [vertex]/[fragment] markers in ${SHADER}")
endif()

file(WRITE "${VERT_OUT}" "${_vert}")
file(WRITE "${FRAG_OUT}" "${_frag}")

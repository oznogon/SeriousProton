# Build-time GPU shader pipeline (SDL3 GPU migration, Phase 2).
#
# sp_gpu_shaders(<out_headers_var> SHADERS <name>... SHADER_DIR <dir> OUTPUT_DIR <dir>
#                [PERMS <name:DEFINE[+DEFINE...]>...] [ENTRY <main>] [TARGET_ENV <vulkan1.0>])
#
# PERMS lists extra define permutations, e.g. "objectShader:SPECULAR".
# The no-define variant is always built.
# For each <name>.shader (two-stage [vertex]/[fragment] GLSL-450 source):
#   1. splits stages via SplitShader.cmake,
#   2. compiles each stage to SPIRV with glslang-standalone (plus -D defines),
#   3. embeds both stages into <OUTPUT_DIR>/gpu_spv_<name>.h
#      (gpu_spv_<name>_<PERM>.h per permutation).
# Appends all generated headers to <out_headers_var>.
# Requires WITH_SDL_GPU (glslang-standalone target) and python-free cmake only.
function(sp_gpu_shaders OUT_VAR)
    cmake_parse_arguments(ARG "" "SHADER_DIR;OUTPUT_DIR;ENTRY;TARGET_ENV" "SHADERS;PERMS" ${ARGN})
    if(NOT ARG_SHADER_DIR OR NOT ARG_OUTPUT_DIR OR NOT ARG_SHADERS)
        message(FATAL_ERROR "sp_gpu_shaders: SHADERS, SHADER_DIR and OUTPUT_DIR are required")
    endif()
    if(NOT ARG_ENTRY)
        set(ARG_ENTRY "main")
    endif()
    if(NOT ARG_TARGET_ENV)
        set(ARG_TARGET_ENV "vulkan1.0")
    endif()
    if(NOT TARGET glslang-standalone)
        message(FATAL_ERROR "sp_gpu_shaders: glslang-standalone target missing (WITH_SDL_GPU required)")
    endif()

    # When cross-compiling (for example to Emscripten), glslang-standalone is
    # a target-architecture executable and cannot read host source files from
    # its sandboxed filesystem. Use a native host build of glslang instead,
    # supplied by the caller (GLSLANG_HOST_EXECUTABLE).
    set(_glslang_cmd $<TARGET_FILE:glslang-standalone>)
    set(_glslang_dep glslang-standalone)
    if(CMAKE_CROSSCOMPILING AND GLSLANG_HOST_EXECUTABLE)
        set(_glslang_cmd "${GLSLANG_HOST_EXECUTABLE}")
        set(_glslang_dep "")
    elseif(CMAKE_CROSSCOMPILING AND CMAKE_CROSSCOMPILING_EMULATOR)
        set(_glslang_cmd ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:glslang-standalone>)
    endif()

    file(MAKE_DIRECTORY "${ARG_OUTPUT_DIR}")
    set(_headers "")
    foreach(_name IN LISTS ARG_SHADERS)
        # Optional per-shader define permutations from PERMS entries
        # "<name>:DEFINE[+DEFINE...]". The no-define variant is always built.
        set(_perm_lists "__nodefs__")
        foreach(_perm_entry IN LISTS ARG_PERMS)
            string(FIND "${_perm_entry}" ":" _colon)
            if(_colon GREATER -1)
                string(SUBSTRING "${_perm_entry}" 0 ${_colon} _perm_name)
                if(_perm_name STREQUAL _name)
                    math(EXPR _def_start "${_colon} + 1")
                    string(SUBSTRING "${_perm_entry}" ${_def_start} -1 _perm_defs)
                    list(APPEND _perm_lists "${_perm_defs}")
                endif()
            endif()
        endforeach()

        set(_src "${ARG_SHADER_DIR}/${_name}.shader")
        foreach(_perm IN LISTS _perm_lists)
            if(_perm STREQUAL "__nodefs__")
                set(_suffix "")
                set(_glslang_defs "")
                set(_sym "${_name}")
            else()
                # _perm is "+"-joined defines, e.g. "SPECULAR+NORMAL".
                string(REPLACE "+" ";" _defs "${_perm}")
                string(REPLACE "+" "_" _suffix "_${_perm}")
                set(_glslang_defs "")
                foreach(_d IN LISTS _defs)
                    list(APPEND _glslang_defs "-D${_d}=1")
                endforeach()
                string(REPLACE "." "_" _sym "${_name}${_suffix}")
                string(REPLACE "-" "_" _sym "${_sym}")
            endif()
            string(REPLACE "." "_" _sym "${_sym}")
            string(REPLACE "-" "_" _sym "${_sym}")

            set(_gen_vert "${ARG_OUTPUT_DIR}/${_name}${_suffix}.vert")
            set(_gen_frag "${ARG_OUTPUT_DIR}/${_name}${_suffix}.frag")
            set(_spv_vert "${ARG_OUTPUT_DIR}/${_name}${_suffix}.vert.spv")
            set(_spv_frag "${ARG_OUTPUT_DIR}/${_name}${_suffix}.frag.spv")
            set(_header "${ARG_OUTPUT_DIR}/gpu_spv_${_sym}.h")

            add_custom_command(
                OUTPUT "${_gen_vert}" "${_gen_frag}"
                COMMAND ${CMAKE_COMMAND}
                    -DSHADER=${_src}
                    -DVERT_OUT=${_gen_vert}
                    -DFRAG_OUT=${_gen_frag}
                    -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SplitShader.cmake"
                MAIN_DEPENDENCY "${_src}"
                DEPENDS "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SplitShader.cmake"
                COMMENT "Splitting GPU shader ${_name}${_suffix}"
                VERBATIM
            )
            add_custom_command(
                OUTPUT "${_spv_vert}"
                COMMAND ${_glslang_cmd}
                    -V -S vert --target-env ${ARG_TARGET_ENV}
                    ${_glslang_defs}
                    -o "${_spv_vert}" "${_gen_vert}"
                DEPENDS "${_gen_vert}" ${_glslang_dep}
                COMMENT "Compiling ${_name}${_suffix} vertex to SPIRV"
                VERBATIM
            )
            add_custom_command(
                OUTPUT "${_spv_frag}"
                COMMAND ${_glslang_cmd}
                    -V -S frag --target-env ${ARG_TARGET_ENV}
                    ${_glslang_defs}
                    -o "${_spv_frag}" "${_gen_frag}"
                DEPENDS "${_gen_frag}" ${_glslang_dep}
                COMMENT "Compiling ${_name}${_suffix} fragment to SPIRV"
                VERBATIM
            )
            add_custom_command(
                OUTPUT "${_header}"
                COMMAND ${CMAKE_COMMAND}
                    -DSPV=${_spv_vert} -DHEADER_OUT=${_header} -DSYMBOL=kSpv_${_sym}_vert
                    -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedSpv.cmake"
                COMMAND ${CMAKE_COMMAND}
                    -DSPV=${_spv_frag} -DHEADER_OUT=${_header} -DSYMBOL=kSpv_${_sym}_frag -DAPPEND=1
                    -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedSpv.cmake"
                DEPENDS "${_spv_vert}" "${_spv_frag}"
                    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/EmbedSpv.cmake"
                COMMENT "Embedding SPIRV for ${_name}${_suffix}"
                VERBATIM
            )
            list(APPEND _headers "${_header}")
        endforeach()
    endforeach()
    set(${OUT_VAR} ${${OUT_VAR}} ${_headers} PARENT_SCOPE)
endfunction()

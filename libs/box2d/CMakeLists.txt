cmake_minimum_required(VERSION 3.7)
project(Box2D VERSION 3.2.0 LANGUAGES C)

file(GLOB source_files src/*.c)

# Large-world support: double-precision world positions (b2Pos). This must be
# PUBLIC: headers change ABI (b2BodyDef::position, b2Body_GetPosition, ...),
# and box2d.h renames b2CreateWorld when defined so mismatched TUs fail to link.
option(BOX2D_DOUBLE_PRECISION "Build Box2D with double-precision world positions for large worlds" ON)

add_library(box2d STATIC ${source_files})

if(BOX2D_DOUBLE_PRECISION)
    target_compile_definitions(box2d PUBLIC BOX2D_DOUBLE_PRECISION)
endif()

# Box2D uses C17 for _Static_assert and anonymous unions
set_target_properties(box2d PROPERTIES
    C_STANDARD 17
    C_STANDARD_REQUIRED YES
)

if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang" AND CMAKE_C_COMPILER_ARCHITECTURE_ID MATCHES "^(x64|X86)$")
    # contact_solver_w8.c requires AVX2 code generation on MSVC (runtime dispatched)
    set_source_files_properties(src/contact_solver_w8.c PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
endif()

if(UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    target_link_libraries(box2d PUBLIC m)
endif()

target_include_directories(box2d
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)

install(
    TARGETS box2d
    EXPORT box2d
    DESTINATION lib
)
install(
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/include/box2d
    DESTINATION include
)
install(
    EXPORT box2d
    DESTINATION share/box2d
)

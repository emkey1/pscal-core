# pscal-core — the shared PSCAL runtime (VM, bytecode compiler, AST, lexer,
# symbol table, builtin backend). Builds standalone; front ends consume it.
#
# Minimal config (SDL / curl / sqlite OFF by default). The optional
# graphics/network/db features are added behind options as the extraction
# matures.
cmake_minimum_required(VERSION 3.18)
project(pscal_core C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
add_compile_options(-Wall)
if(UNIX AND NOT APPLE)
    add_compile_definitions(_GNU_SOURCE _POSIX_C_SOURCE=200809L)
endif()
if(CMAKE_C_COMPILER_ID STREQUAL "AppleClang")
    add_compile_options(-Wno-nullability-completeness)
endif()
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    # PSCAL_VALUE_FIELD (core/types.h) keeps a `const Value` _Generic branch
    # for compilers that do not drop qualifiers during lvalue conversion;
    # clang does drop them and warns the branch is unreachable.
    add_compile_options(-Wno-unreachable-code-generic-assoc)
endif()

option(PSCAL_SDL "Enable the SDL graphics/audio backend (sdl/gl/audio + 3D)" OFF)
option(PSCAL_CURL "Enable libcurl-based networking (apiSend/HTTP session builtins)" OFF)
option(PSCAL_SQLITE "Enable the SQLite builtins (sqliteopen, ...); links the system libsqlite3" OFF)
option(PSCAL_OPENAI "Enable the OpenAI chat builtin (openaichatcompletions); needs PSCAL_CURL" OFF)
option(PSCAL_VALUE_ACCESS_LINT
    "Poison raw Value payload field names outside the representation layer (VM 2.0 Phase 0 accessor-sweep lint)" OFF)
if(PSCAL_VALUE_ACCESS_LINT)
    add_compile_definitions(PSCAL_VALUE_ACCESS_LINT)
    message(STATUS "pscal-core: Value access lint ENABLED")
endif()

# VM 2.0 Phase 2a (plan Docs/pscal_vm2_plan.md §5.6, goal G2): mprotect(PROT_READ)
# a chunk's CODE buffer once it's prepared for execution, so any code path that
# still tries to write into it (i.e. a regression back toward self-modifying
# bytecode) crashes loudly instead of silently succeeding. Defaults on for
# Debug builds, off otherwise (mmap+mprotect has a small per-chunk cost).
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    option(PSCAL_VM_CODE_PROTECT "mprotect(PROT_READ) bytecode CODE after load (debug-only immutability enforcement)" ON)
else()
    option(PSCAL_VM_CODE_PROTECT "mprotect(PROT_READ) bytecode CODE after load (debug-only immutability enforcement)" OFF)
endif()
if(PSCAL_VM_CODE_PROTECT)
    add_compile_definitions(PSCAL_VM_CODE_PROTECT)
    message(STATUS "pscal-core: VM CODE-section mprotect ENABLED")
endif()

# VM 2.0 Phase 7 (plan Docs/pscal_vm2_plan.md §7.1): dlopen-based plugin
# loading (--ext/PSCAL_EXT_DIR). Deployment-level hard gate, independent of
# the runtime --deny ext / PSCAL_VM_DENY=ext sandbox control -- turning
# this OFF means the real dlopen path is compiled out of the binary
# entirely (ext_builtins/plugin_loader.c falls back to the same clean
# rejection iOS already gets), so no runtime flag or env var can re-enable
# native plugin loading in a build that doesn't have it. Default ON;
# desktop/server builds that never want this capability available at all
# (e.g. an agent-facing deployment where only a compile-time guarantee is
# trustworthy) should configure with -DPSCAL_ENABLE_EXT_PLUGINS=OFF.
option(PSCAL_ENABLE_EXT_PLUGINS "Enable dlopen-based plugin loading (--ext/PSCAL_EXT_DIR)" ON)
if(NOT PSCAL_ENABLE_EXT_PLUGINS)
    add_compile_definitions(PSCAL_EXT_PLUGINS_DISABLED)
    message(STATUS "pscal-core: dlopen plugin loading DISABLED at build time")
endif()

set(SRC "${CMAKE_CURRENT_SOURCE_DIR}/src")

find_package(Threads REQUIRED)

if(PSCAL_CURL)
    find_package(CURL REQUIRED)
    set(_PSCAL_NETWORK_API_SRC ${SRC}/backend_ast/builtin_network_api.c)
else()
    set(_PSCAL_NETWORK_API_SRC ${SRC}/backend_ast/builtin_network_api_stub.c)
endif()

# Generate pscal_paths.h (install-path fallbacks).
set(PSCAL_INSTALL_ROOT "/usr/local/pscal" CACHE PATH "Default PSCAL install root")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
configure_file("${SRC}/core/pscal_paths.h.in" "${CMAKE_BINARY_DIR}/generated/pscal_paths.h" @ONLY)

include_directories(
    "${CMAKE_BINARY_DIR}/generated"
    "${SRC}"
    "${SRC}/third_party/yyjson"
    "${CMAKE_CURRENT_SOURCE_DIR}/lib"
    "${CMAKE_CURRENT_SOURCE_DIR}/third-party/nextvi"
)

add_compile_definitions(
    PROGRAM_VERSION="0.0.0"
    PSCAL_GIT_TAG="untagged"
    ENABLE_EXT_BUILTIN_MATH
    ENABLE_EXT_BUILTIN_STRINGS
    ENABLE_EXT_BUILTIN_SYSTEM
    ENABLE_EXT_BUILTIN_USER
    ENABLE_EXT_BUILTIN_YYJSON
    ENABLE_EXT_BUILTIN_3D
    ENABLE_EXT_BUILTIN_GRAPHICS
)

set(PSCAL_CORE_SOURCES
    ${SRC}/core/globals.c ${SRC}/core/type_registry.c ${SRC}/core/types.c
    ${SRC}/core/utils.c ${SRC}/core/list.c ${SRC}/core/preproc.c ${SRC}/core/version.c
    ${SRC}/core/obj_header.c
    ${SRC}/ast/ast.c ${SRC}/ast/closure_registry.c
    ${SRC}/symbol/symbol.c
    ${SRC}/lexer/lexer.c
    ${SRC}/backend_ast/builtin.c ${_PSCAL_NETWORK_API_SRC}
    ${SRC}/backend_ast/shell_runtime_stub.c ${SRC}/backend_ast/thread_wrappers.c
    ${SRC}/compiler/bytecode.c ${SRC}/compiler/bytecode_verify.c ${SRC}/compiler/bytecode_link.c ${SRC}/compiler/explore.c ${SRC}/compiler/compiler.c
    ${SRC}/core/cache.c ${SRC}/core/bundle.c
    ${SRC}/common/runtime_params.c ${SRC}/common/runtime_tty.c ${SRC}/common/runtime_clipboard.c
    ${SRC}/common/env_snapshot.c ${SRC}/common/pscal_hosts.c ${SRC}/common/path_truncate.c ${SRC}/common/net_snapshot.c
    ${SRC}/common/path_virtualization.c ${SRC}/common/pscal_terminal_host.c
    ${SRC}/common/frontend_kind.c ${SRC}/common/runtime_paths.c ${SRC}/common/pascal_state.c
    ${SRC}/common/stack_guard.c
    ${SRC}/core/diagmap.c
    ${SRC}/vm/vm.c ${SRC}/vm/step.c
    ${SRC}/vm/vm_fx_policy.c
    ${SRC}/backend_ast/pscal_ext_api.c
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/noise/noise.c
    ${SRC}/runtime/terrain/terrain_generator.c ${SRC}/runtime/shaders/shader_common.c
    ${SRC}/runtime/shaders/terrain/terrain_shader.c ${SRC}/runtime/shaders/sky/sky_dome.c
    ${SRC}/runtime/shaders/sky/cloud_layer.c
    ${CMAKE_CURRENT_SOURCE_DIR}/third-party/nextvi/vi.c
    ${SRC}/ext_builtins/register.c ${SRC}/ext_builtins/registry.c
    ${SRC}/ext_builtins/plugin_loader.c
    ${SRC}/ext_builtins/query_builtin.c ${SRC}/ext_builtins/dump.c
    ${SRC}/ext_builtins/math/chudnovsky.c ${SRC}/ext_builtins/math/factorial.c
    ${SRC}/ext_builtins/math/fibonacci.c ${SRC}/ext_builtins/math/mandelbrot.c
    ${SRC}/ext_builtins/math/register.c
    ${SRC}/ext_builtins/strings/register.c ${SRC}/ext_builtins/strings/atoi.c
    ${SRC}/ext_builtins/strings/parse.c ${SRC}/ext_builtins/strings/stdlib.c
    ${SRC}/ext_builtins/system/fileexists.c ${SRC}/ext_builtins/system/getcurrentdir.c
    ${SRC}/ext_builtins/system/getpid.c ${SRC}/ext_builtins/system/realtimeclock.c
    ${SRC}/ext_builtins/system/swap.c ${SRC}/ext_builtins/system/systeminfo.c ${SRC}/ext_builtins/system/register.c
    ${SRC}/ext_builtins/yyjson/yyjson_builtins.c ${SRC}/ext_builtins/yyjson/register.c
    ${SRC}/ext_builtins/user/register.c ${SRC}/ext_builtins/user/landscape.c
    ${SRC}/ext_builtins/user/sierpinski_threads.c
    ${SRC}/ext_builtins/threed/register.c ${SRC}/ext_builtins/threed/balls3d.c
    ${SRC}/ext_builtins/graphics/register.c
    ${SRC}/third_party/yyjson/yyjson.c
)

set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/third-party/nextvi/vi.c PROPERTIES
    COMPILE_DEFINITIONS "main=nextvi_main_entry"
    COMPILE_OPTIONS "-Wno-gnu-folding-constant")

add_library(pscal_core_static STATIC ${PSCAL_CORE_SOURCES})
target_compile_definitions(pscal_core_static PRIVATE PSCAL_NO_CLI_ENTRYPOINTS)
target_link_libraries(pscal_core_static PUBLIC Threads::Threads m)

# ---- Optional SDL graphics/audio backend -------------------------------------
# Compiles the SDL-gated sources (sdl/gl/audio + the platform 3D backend) and
# links SDL2 + OpenGL (plus the Metal/Quartz/Foundation frameworks on Apple). The
# `SDL` define and the libraries are PUBLIC, so any consumer that links
# pscal_core_static (e.g. aether) inherits both. Mirrors the umbrella recipe.
if(PSCAL_SDL)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PC_SDL2       REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(PC_SDL2_IMAGE REQUIRED IMPORTED_TARGET SDL2_image)
    pkg_check_modules(PC_SDL2_TTF   REQUIRED IMPORTED_TARGET SDL2_ttf)
    pkg_check_modules(PC_SDL2_MIXER REQUIRED IMPORTED_TARGET SDL2_mixer)
    find_package(OpenGL REQUIRED)

    set(_PSCAL_SDL_SRCS
        ${SRC}/backend_ast/sdl.c
        ${SRC}/backend_ast/sdl3d.c
        ${SRC}/backend_ast/gl.c
        ${SRC}/backend_ast/audio.c
        ${SRC}/common/smallclue_applets_stub.c)
    if(APPLE)
        enable_language(OBJC)
        list(APPEND _PSCAL_SDL_SRCS
            ${SRC}/backend_ast/graphics_3d_backend_ios.c
            ${SRC}/backend_ast/graphics_3d_metal_apple.m)
    else()
        list(APPEND _PSCAL_SDL_SRCS
            ${SRC}/backend_ast/graphics_3d_backend_gl.c)
    endif()
    target_sources(pscal_core_static PRIVATE ${_PSCAL_SDL_SRCS})

    target_compile_definitions(pscal_core_static PUBLIC SDL)
    target_link_libraries(pscal_core_static PUBLIC
        PkgConfig::PC_SDL2 PkgConfig::PC_SDL2_IMAGE
        PkgConfig::PC_SDL2_TTF PkgConfig::PC_SDL2_MIXER
        OpenGL::GL)
    if(APPLE)
        target_link_libraries(pscal_core_static PUBLIC
            "-framework Metal" "-framework QuartzCore" "-framework Foundation")
    endif()
    message(STATUS "pscal-core: SDL backend ENABLED (sdl/gl/audio + 3D)")
endif()

# ---- Optional libcurl networking backend -------------------------------------
# Swaps in the real HTTP/socket builtins (apiSend, HttpSession, etc.) in place
# of the no-op stub. CURL::libcurl is PUBLIC so consumers (e.g. aether) inherit
# the link requirement. Mirrors the SDL recipe above.
if(PSCAL_CURL)
    target_link_libraries(pscal_core_static PUBLIC CURL::libcurl)
    message(STATUS "pscal-core: libcurl networking ENABLED")
endif()

# ---- Optional SQLite and OpenAI builtins ---------------------------------------
# The ext_builtins/sqlite and ext_builtins/openai sources, which only the PBuild
# umbrella compiled before: a front end that documents them (Aether's sqlite_*
# and ai_chat) turns these on. SQLite::SQLite3 is PUBLIC like CURL::libcurl.
if(PSCAL_SQLITE)
    find_package(SQLite3 REQUIRED)
    target_sources(pscal_core_static PRIVATE ${SRC}/ext_builtins/sqlite/sqlite_builtins.c)
    target_compile_definitions(pscal_core_static PRIVATE ENABLE_EXT_BUILTIN_SQLITE)
    # CMake 4 renamed the imported target; older CMake (the Linux hosts) has
    # only the first name.
    if(TARGET SQLite3::SQLite3)
        target_link_libraries(pscal_core_static PUBLIC SQLite3::SQLite3)
    else()
        target_link_libraries(pscal_core_static PUBLIC SQLite::SQLite3)
    endif()
    message(STATUS "pscal-core: SQLite builtins ENABLED")
endif()
if(PSCAL_OPENAI)
    if(NOT PSCAL_CURL)
        message(FATAL_ERROR "PSCAL_OPENAI needs PSCAL_CURL (the OpenAI builtin calls libcurl)")
    endif()
    target_sources(pscal_core_static PRIVATE
        ${SRC}/ext_builtins/openai/openai_chat.c ${SRC}/ext_builtins/openai/register.c)
    target_compile_definitions(pscal_core_static PRIVATE ENABLE_EXT_BUILTIN_OPENAI)
    message(STATUS "pscal-core: OpenAI chat builtin ENABLED")
endif()

# ---- Install ----------------------------------------------------------------
# pscal-core is the shared runtime library. Installing it makes the static lib +
# public headers available to external consumers. Guard to standalone builds so
# that front ends which FetchContent pscal-core do not drag its lib/headers/docs
# into their own `cmake --install`.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(GNUInstallDirs)
    install(TARGETS pscal_core_static ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY ${SRC}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pscal-core
            FILES_MATCHING PATTERN "*.h")
    install(FILES ${CMAKE_BINARY_DIR}/generated/pscal_paths.h
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/pscal-core)
    install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/docs/
            DESTINATION ${CMAKE_INSTALL_DOCDIR})
    install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/README.md
            DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()

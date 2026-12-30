cmake_minimum_required(VERSION 3.14)
# MSVC_RUNTIME_LIBRARY (dv-solve-smt2 on the static C runtime, below) rather
# than /MD in the default flags. CMake 3.15+.
if(POLICY CMP0091)
    cmake_policy(SET CMP0091 NEW)
endif()
project(dv_solve C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Threading backend for the parallel cube engine (src/c/dvs_thread.c). Uses
# pthreads on POSIX; on Windows the Win32 threading APIs need no extra link
# library, so Threads::Threads is a no-op there.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Export all symbols from the shared libraries on Windows so the ctypes loader
# can resolve them (MSVC exports nothing by default). No effect on ELF/Mach-O.
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

# ------------------------------------------------------------------ #
# ivpm packages directory                                             #
# ------------------------------------------------------------------ #
# Where `ivpm update` put the fetched dependencies (currently just
# cadical). ./packages is only correct when dv-solve is the root project;
# as a dependency inside another workspace the packages directory is the
# *parent* of the dv-solve source tree. Candidates, in priority order:
#
#   1. -DPACKAGES_DIR=... — what the ivpm_build PEP 517 backend passes on
#      the cmake command line (CmakeBuilder.configure). It already resolves
#      to <proj>/packages for a root project and to the parent directory
#      otherwise, so it is right in both layouts.
#   2. $IVPM_PACKAGES — exported by the generated packages.envrc once direnv
#      has loaded it. Not set by `ivpm update` itself, so it is a fallback.
#   3. <source>/packages — dv-solve configured standalone as a root project.
#   4. The directory containing dv-solve — checked out under another
#      project's packages/ dir and configured by plain cmake with no
#      -DPACKAGES_DIR.
if(NOT PACKAGES_DIR)
    if(DEFINED ENV{IVPM_PACKAGES})
        set(PACKAGES_DIR $ENV{IVPM_PACKAGES})
    elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/packages)
        set(PACKAGES_DIR ${CMAKE_CURRENT_SOURCE_DIR}/packages)
    else()
        get_filename_component(PACKAGES_DIR ${CMAKE_CURRENT_SOURCE_DIR} DIRECTORY)
    endif()
endif()
set(PACKAGES_DIR ${PACKAGES_DIR} CACHE PATH "ivpm packages (dependency) directory")
message(STATUS "dv-solve: PACKAGES_DIR=${PACKAGES_DIR}")

# ------------------------------------------------------------------ #
# Vendored SAT solver (kissat) — Phase B.0                            #
# ------------------------------------------------------------------ #

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/kissat.cmake)

# ------------------------------------------------------------------ #
# Optional incremental SAT backend (CaDiCaL)                          #
# ------------------------------------------------------------------ #
# CaDiCaL is C++ and adds a libstdc++ dependency. It is the incremental
# backend for the bit-blast / formal path; kissat stays the one-shot and
# the lightweight-embeddable backend. -DDVS_WITH_CADICAL=OFF yields a
# pure-C, kissat-only build with no C++ runtime (see
# docs/cadical_integration_plan.md).
option(DVS_WITH_CADICAL "Build the incremental CaDiCaL SAT backend (adds a C++/libstdc++ dependency)" ON)
if(DVS_WITH_CADICAL)
    enable_language(CXX)
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/cadical.cmake)
endif()

# Apply the CaDiCaL backend wiring to a dv-solve library target: link the
# static archive, define DVS_WITH_CADICAL for the dvs_sat dispatcher, and
# force C++ linking so libstdc++ is pulled in (a C target won't auto-detect
# the C++ runtime from a static archive).
function(dvs_apply_cadical tgt)
    if(DVS_WITH_CADICAL)
        target_link_libraries(${tgt} PRIVATE cadical)
        target_compile_definitions(${tgt} PRIVATE DVS_WITH_CADICAL=1)
        set_target_properties(${tgt} PROPERTIES LINKER_LANGUAGE CXX)
    endif()
endfunction()

# DVS_API (src/c/dvs_api.h) is dllexport while dv-solve itself is compiled.
# Only Windows reads it.
add_compile_definitions(DVS_BUILDING)

# MSVC portability for the dv-solve C sources (applies to every target defined
# below — libraries, the CLI and the C tests). DVS_WIN_COMPAT is set in
# kissat.cmake. Force-includes the builtins/stat shim and puts the POSIX shim
# headers on the include path; kissat handles its own flags above.
if(MSVC)
    add_compile_options(/FI${DVS_WIN_COMPAT}/msvc_compat.h /wd4244 /wd4267 /wd4146)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS WIN32_LEAN_AND_MEAN)
    include_directories(${DVS_WIN_COMPAT})
endif()

# The C unit-test executables are developer tools, not part of any wheel. They
# also pull in POSIX-only APIs (setenv) and internal data symbols that aren't
# exported from the DLLs, so skip them on MSVC.
# Force the portable (no __int128, no GCC overflow builtins) arithmetic path of
# src/c/dvs_i128.h -- what MSVC builds use -- so it can be tested on Linux.
option(DVS_NO_INT128 "Use the portable 64-bit code instead of __int128" OFF)
if(DVS_NO_INT128)
    add_compile_definitions(DVS_NO_INT128=1)
endif()

# The C test and benchmark executables. Wheel builds turn them off through the
# DV_SOLVE_BUILD_TOOLS environment variable (set in pyproject.toml's
# [tool.cibuildwheel] section), since the ivpm_build backend has no way to pass
# -D options and the wheel ships none of them.
if(DEFINED ENV{DV_SOLVE_BUILD_TOOLS})
    set(_dvs_tools_default $ENV{DV_SOLVE_BUILD_TOOLS})
else()
    set(_dvs_tools_default ON)
endif()
option(DV_SOLVE_BUILD_TOOLS "Build the C test and benchmark executables" ${_dvs_tools_default})
if(MSVC)
    set(DV_SOLVE_BUILD_TOOLS OFF)
endif()

# The dv-solve-smt2 CLI. It ships in the wheel (pip puts it on PATH), so it is
# built independently of DV_SOLVE_BUILD_TOOLS.
option(DVS_BUILD_SMT2 "Build the dv-solve-smt2 SMT-LIB2 command-line tool" ON)

if(DV_SOLVE_BUILD_TOOLS)
add_executable(test_kissat_smoke tests/c/test_kissat_smoke.c)
target_link_libraries(test_kissat_smoke PRIVATE kissat)
target_include_directories(test_kissat_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/resources/kissat/src)
endif()
# Registered with CTest below, after enable_testing().

# ------------------------------------------------------------------ #
# Contradiction analysis (optional module)                            #
# ------------------------------------------------------------------ #

option(DVS_CONTRADICTION_ANALYSIS "Build contradiction analysis module" OFF)

# Soundness step checker (tests only; never in a release). Every learnt clause
# is checked, in a forked child, against the problem with learning off: a
# solution that violates the clause aborts the run. See
# docs/soundness_coverage_plan.md, P1.
option(DVS_STEP_CHECK "Check every learnt clause against the problem (slow; tests only)" OFF)
if(DVS_STEP_CHECK)
    add_compile_definitions(DVS_STEP_CHECK=1)
endif()

# Stale-pointer check (tests only). Every DVS_RESIZE moves the block and
# poisons the old one, so a pointer held across a table growth fails under
# ASan. See docs/dynamic_pool_plan.md.
option(DVS_DEBUG_ALWAYS_MOVE "Make every allocator resize move and poison the old block (tests only)" OFF)
if(DVS_DEBUG_ALWAYS_MOVE)
    add_compile_definitions(DVS_DEBUG_ALWAYS_MOVE=1)
endif()

set(DVS_CONTRA_SOURCES
    src/c/dvs_contradiction.c
)

# Without a build type, single-config generators compile with no
# optimisation: a benchmark build from a plain `cmake ..` then runs several
# times slower. Default to Release; give a build type to choose another.
get_property(_dvs_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT _dvs_multi_config AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type (default Release)" FORCE)
    message(STATUS "dv-solve: no CMAKE_BUILD_TYPE given; using Release")
endif()

# ------------------------------------------------------------------ #
# Version                                                             #
# ------------------------------------------------------------------ #
# src/dv_solve/__version__.py is the single source of the version. The
# SMT-LIB2 tool reports it (--version, get-info :version).

file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/src/dv_solve/__version__.py _dvs_base
    REGEX "^BASE = ")
string(REGEX REPLACE "^BASE = \"([^\"]*)\".*" "\\1" DVS_VERSION "${_dvs_base}")
message(STATUS "dv-solve: version ${DVS_VERSION}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dv_solve/__version__.py)
set_source_files_properties(src/c/smt2/smt2_main.c src/c/smt2/smt2_frontend.c
    PROPERTIES COMPILE_DEFINITIONS "DVS_VERSION=\"${DVS_VERSION}\"")
# The oracle's run record names the commit the build was configured at.
execute_process(COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE DVS_GIT_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET RESULT_VARIABLE _dvs_git_rc)
if(NOT _dvs_git_rc EQUAL 0 OR DVS_GIT_COMMIT STREQUAL "")
    set(DVS_GIT_COMMIT "unknown")
endif()
set_source_files_properties(src/c/dvs_oracle_core.c
    PROPERTIES COMPILE_DEFINITIONS
    "DVS_VERSION=\"${DVS_VERSION}\";DVS_GIT_COMMIT=\"${DVS_GIT_COMMIT}\"")
# dvs_build_info(): commit and dirty state regenerated on every build (a
# configure-time commit goes stale), plus the build type.
set(DVS_GIT_INFO_H ${CMAKE_CURRENT_BINARY_DIR}/generated/dvs_git_info.h)
add_custom_target(dvs_git_info ALL
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${DVS_GIT_INFO_H}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dvs_git_info.cmake
    BYPRODUCTS ${DVS_GIT_INFO_H}
    COMMENT "dv-solve: build info")
set_source_files_properties(src/c/dvs_build_info.c PROPERTIES
    COMPILE_DEFINITIONS "DVS_BI_BUILD_TYPE=\"$<CONFIG>\""
    INCLUDE_DIRECTORIES ${CMAKE_CURRENT_BINARY_DIR}/generated
    OBJECT_DEPENDS ${DVS_GIT_INFO_H})

# ------------------------------------------------------------------ #
# Source list                                                          #
# ------------------------------------------------------------------ #

set(DVS_SOURCES
    src/c/dvs_block_alloc.c
    src/c/dvs_build_info.c
    src/c/dvs_builder.c
    src/c/dvs_compile.c
    src/c/dvs_conflict.c
    src/c/dvs_ctx.c
    src/c/dvs_nogood.c
    src/c/dvs_pool.c
    src/c/dvs_spool.c
    src/c/dvs_problem.c
    src/c/dvs_propagate.c
    src/c/dvs_prop_templates.c
    src/c/dvs_search.c
    src/c/dvs_shave.c
    src/c/dvs_analysis.c
    src/c/dvs_numth.c
    src/c/dvs_stack.c
    src/c/dvs_checkpoint.c
    src/c/dvs_trail.c
    src/c/dvs_kb.c
    src/c/dvs_validate.c
    src/c/dvs_sv.c
    src/c/dvs_placement.c
    src/c/dvs_wiremask.c
    src/c/dvs_costguided.c
    src/c/dvs_lcg.c
    src/c/dvs_explain.c
    src/c/dvs_diffcycle.c
    src/c/dvs_relate.c
    src/c/dvs_relprop.c
    src/c/dvs_reach.c
    src/c/dvs_enumerate.c
    src/c/dvs_instance.c
    src/c/dvs_linprobe.c
    src/c/dvs_clause_prop.c
    src/c/dvs_sat.c
    src/c/dvs_sat_kissat.c
    src/c/dvs_aig.c
    src/c/dvs_aig_cnf.c
    src/c/dvs_bitblast.c
    src/c/dvs_bbsolver.c
    src/c/dvs_components.c
    src/c/dvs_cube.c
    src/c/dvs_presolve.c
    src/c/dvs_shape.c
    src/c/dvs_aigsim.c
    src/c/dvs_affine.c
    src/c/dvs_bbsum.c
    src/c/dvs_bbword.c
    src/c/dvs_thread.c
    src/c/dvs_arena.c
    src/c/dvs_bv.c
    src/c/dvs_wide.c
    src/c/dvs_bvdom.c
    src/c/dvs_bvbounds.c
    src/c/dvs_oracle_core.c
    src/c/dvs_smt2_emit.c
    src/c/dvs_oracle.c
    src/c/dvs_capture.c
    src/c/dvs_arrange.c
    src/c/dvs_handle.c
    src/c/dvs_engine.c
    src/c/dvs_image.c
    src/c/dvs_parts.c
    src/c/dvs_tmpl.c
    src/c/dvs_text.c
)

# The CaDiCaL backend translation unit (pure C over the ccadical.h C API) is
# compiled into every dv-solve library only when the backend is enabled.
if(DVS_WITH_CADICAL)
    list(APPEND DVS_SOURCES src/c/dvs_sat_cadical.c)
endif()

# ------------------------------------------------------------------ #
# Shared library target                                                #
# ------------------------------------------------------------------ #

add_library(dv_solve SHARED ${DVS_SOURCES})
target_link_libraries(dv_solve PRIVATE kissat Threads::Threads)
dvs_apply_cadical(dv_solve)

if(DVS_CONTRADICTION_ANALYSIS)
    target_sources(dv_solve PRIVATE ${DVS_CONTRA_SOURCES})
    target_compile_definitions(dv_solve PRIVATE DVS_CONTRADICTION_ANALYSIS=1)
endif()

target_include_directories(dv_solve PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
    $<INSTALL_INTERFACE:include>
)

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(dv_solve PRIVATE -fsanitize=address -g -O0)
    target_link_options(dv_solve PRIVATE -fsanitize=address)
endif()

# ------------------------------------------------------------------ #
# Installation                                                         #
# ------------------------------------------------------------------ #

install(TARGETS dv_solve EXPORT dv-solveTargets
    LIBRARY DESTINATION lib        # .so/.dylib (Unix)
    RUNTIME DESTINATION lib        # .dll (Windows)
    ARCHIVE DESTINATION lib        # import .lib (Windows)
)

# Public C headers → include/dv_solve (consumed by ivpm-build extra-data and by
# in-tree C consumers). Install all dv-solve headers but exclude the vendored
# kissat fork, whose headers are an internal implementation detail.
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/src/c/
    DESTINATION include/dv_solve
    FILES_MATCHING
        PATTERN "*.h"
        PATTERN "sat/kissat" EXCLUDE
)

# ------------------------------------------------------------------ #
# Debug library (always includes contradiction analysis)              #
# ------------------------------------------------------------------ #

add_library(dv_solve_debug SHARED ${DVS_SOURCES} ${DVS_CONTRA_SOURCES})
target_link_libraries(dv_solve_debug PRIVATE kissat Threads::Threads)
dvs_apply_cadical(dv_solve_debug)

target_compile_definitions(dv_solve_debug PRIVATE DVS_CONTRADICTION_ANALYSIS=1)

target_include_directories(dv_solve_debug PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
)

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(dv_solve_debug PRIVATE -fsanitize=address -g -O0)
    target_link_options(dv_solve_debug PRIVATE -fsanitize=address)
endif()

install(TARGETS dv_solve_debug
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION lib
    ARCHIVE DESTINATION lib
)

# ------------------------------------------------------------------ #
# DPI shared library target                                            #
# ------------------------------------------------------------------ #

add_library(dv_solve_dpi SHARED
    src/c/dvs_dpi.c
    ${DVS_SOURCES}
)
target_link_libraries(dv_solve_dpi PRIVATE kissat Threads::Threads)
dvs_apply_cadical(dv_solve_dpi)

target_include_directories(dv_solve_dpi PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
)

# The shared libraries are linked straight into <build>/lib, the directory
# `cmake --install` puts them in when the prefix is the build tree (as
# ivpm-build and the documented recipe configure it). One file, then, not two:
# with the link output in <build>/ and the installed copy in <build>/lib, a
# plain `ninja` refreshed the first while dv_solve._resolve, which prefers
# <build>/lib, kept loading the copy from the last install -- stale, and
# against headers from the live src/c. Import libraries (.lib) and executables
# stay where they were.
set_target_properties(dv_solve dv_solve_debug dv_solve_dpi PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

target_compile_definitions(dv_solve_dpi PRIVATE)

install(TARGETS dv_solve_dpi
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION lib
    ARCHIVE DESTINATION lib
)

# ------------------------------------------------------------------ #
# Embeddable libraries: the writer and the static runtime             #
# ------------------------------------------------------------------ #
# For programs that carry dv-solve inside them, such as Verilator and the
# models it generates. Both are static and position-independent. Their only
# global symbols are the DVS_API functions, and those are hidden too
# (DVS_STATIC): a shared object they are linked into exports no dv-solve
# symbol, so two copies in one process cannot bind to each other.
#
# The global symbols to keep are listed from the DVS_API declarations.
function(dvs_api_symbols out)
    set(_syms)
    foreach(_h IN LISTS ARGN)
        file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/src/c/${_h} _decls REGEX "^DVS_API ")
        foreach(_d IN LISTS _decls)
            string(REGEX MATCH "([a-z0-9_]+)\\(" _m "${_d}")
            list(APPEND _syms ${CMAKE_MATCH_1})
        endforeach()
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            ${CMAKE_CURRENT_SOURCE_DIR}/src/c/${_h})
    endforeach()
    list(JOIN _syms "\n" _syms)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/${out} "${_syms}\nDW.ref.*\n")
endfunction()

# The writer builds problem images. It needs only libc: no solver, no threads.
add_library(dv_solve_writer STATIC src/c/dvs_builder.c src/c/dvs_image.c
    src/c/dvs_text.c)
set_target_properties(dv_solve_writer PROPERTIES
    C_VISIBILITY_PRESET hidden EXPORT_NAME writer)
target_compile_definitions(dv_solve_writer PUBLIC DVS_STATIC)
target_include_directories(dv_solve_writer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
    $<INSTALL_INTERFACE:include>)

# The static runtime, libdv_solve.a. Its objects, kissat's and CaDiCaL's
# included, are merged into one relocatable object (so their references to
# each other resolve), and every global but DVS_API is then made local, except
# vague-linkage (COMDAT) definitions, which must stay global so a program that
# defines the same ones can discard our copies (cmake/dvs_localize.cmake).
# Never built with ASan, whatever the build type.
#
# Needs GNU ld and objcopy: not built on MSVC or macOS yet.
if(DVS_WITH_CADICAL)
    if(APPLE)
        set(DVS_CXX_RUNTIME c++)
    else()
        set(DVS_CXX_RUNTIME stdc++)
    endif()
endif()
if(NOT MSVC AND NOT APPLE)
    dvs_api_symbols(dv_solve_writer.syms dvs_writer.h)
    set(_dvs_localize ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DOBJCOPY=${CMAKE_OBJCOPY})
    set(_dvs_localize_script ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dvs_localize.cmake)
    # Its objects call each other (the text parser calls the builder), so they
    # are merged into one relocatable object first, as the runtime's are, and
    # the archive is remade from that.
    set(_dvs_writer_merged ${CMAKE_CURRENT_BINARY_DIR}/dv_solve_writer_merged.o)
    add_custom_command(TARGET dv_solve_writer POST_BUILD
        COMMAND ${CMAKE_LINKER} -r --whole-archive $<TARGET_FILE:dv_solve_writer>
                --no-whole-archive -o ${_dvs_writer_merged}
        COMMAND ${_dvs_localize} -DIN=${_dvs_writer_merged}
                -DKEEP_FILE=${CMAKE_CURRENT_BINARY_DIR}/dv_solve_writer.syms
                -P ${_dvs_localize_script}
        COMMAND ${CMAKE_COMMAND} -E remove $<TARGET_FILE:dv_solve_writer>
        COMMAND ${CMAKE_AR} qc $<TARGET_FILE:dv_solve_writer> ${_dvs_writer_merged}
        COMMAND ${CMAKE_RANLIB} $<TARGET_FILE:dv_solve_writer>
        VERBATIM)

    add_library(dv_solve_rt_objs OBJECT ${DVS_SOURCES})
    set_target_properties(dv_solve_rt_objs PROPERTIES C_VISIBILITY_PRESET hidden)
    target_compile_definitions(dv_solve_rt_objs PRIVATE DVS_STATIC)
    target_include_directories(dv_solve_rt_objs PRIVATE ${KISSAT_SRC})
    if(DVS_WITH_CADICAL)
        target_compile_definitions(dv_solve_rt_objs PRIVATE DVS_WITH_CADICAL=1)
        target_include_directories(dv_solve_rt_objs PRIVATE ${CADICAL_SRC})
        set(_dvs_rt_cadical ${CADICAL_LOCALIZED})
        set(_dvs_rt_cadical_dep cadical_localize)
    endif()

    dvs_api_symbols(dv_solve_rt.syms dv_solve.h dvs_writer.h)
    set(_dvs_rt_merged ${CMAKE_CURRENT_BINARY_DIR}/dv_solve_rt_merged.o)
    set(_dvs_rt_obj    ${CMAKE_CURRENT_BINARY_DIR}/dv_solve_rt.o)
    add_custom_command(OUTPUT ${_dvs_rt_obj}
        COMMAND ${CMAKE_LINKER} -r $<TARGET_OBJECTS:dv_solve_rt_objs>
                --whole-archive $<TARGET_FILE:kissat> --no-whole-archive
                ${_dvs_rt_cadical} -o ${_dvs_rt_merged}
        COMMAND ${_dvs_localize} -DIN=${_dvs_rt_merged} -DOUT=${_dvs_rt_obj}
                -DKEEP_FILE=${CMAKE_CURRENT_BINARY_DIR}/dv_solve_rt.syms
                -P ${_dvs_localize_script}
        DEPENDS dv_solve_rt_objs $<TARGET_OBJECTS:dv_solve_rt_objs> kissat
                ${_dvs_rt_cadical} ${_dvs_rt_cadical_dep}
                ${CMAKE_CURRENT_BINARY_DIR}/dv_solve_rt.syms ${_dvs_localize_script}
        COMMAND_EXPAND_LISTS VERBATIM
        COMMENT "Merging the dv-solve static runtime (keeps only DVS_API global)")
    set_source_files_properties(${_dvs_rt_obj} PROPERTIES
        EXTERNAL_OBJECT TRUE GENERATED TRUE)

    add_library(dv_solve_rt STATIC ${_dvs_rt_obj})
    set_target_properties(dv_solve_rt PROPERTIES
        OUTPUT_NAME dv_solve EXPORT_NAME dv_solve_static LINKER_LANGUAGE C)
    target_compile_definitions(dv_solve_rt INTERFACE DVS_STATIC)
    target_include_directories(dv_solve_rt INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
        $<INSTALL_INTERFACE:include>)
    target_link_libraries(dv_solve_rt INTERFACE
        Threads::Threads ${DVS_CXX_RUNTIME} m ${CMAKE_DL_LIBS})
    set(_dvs_rt_target dv_solve_rt)
endif()

install(TARGETS dv_solve_writer ${_dvs_rt_target} EXPORT dv-solveTargets
    ARCHIVE DESTINATION lib)

# ------------------------------------------------------------------ #
# pkg-config and CMake package files                                 #
# ------------------------------------------------------------------ #
# Relocatable: the .pc files locate the prefix from their own directory, so
# a moved tree (a wheel, a verilator-bin bundle) stays usable.

file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/src/c/dvs_writer.h _dvs_fmt
    REGEX "^#define DVS_PROBLEM_FORMAT_VERSION ")
string(REGEX REPLACE ".* ([0-9]+)u?$" "\\1" DVS_PROBLEM_FORMAT_VERSION "${_dvs_fmt}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/c/dvs_writer.h)
set(DVS_PC_LIBS_PRIVATE "-lpthread -lm")
if(DVS_WITH_CADICAL)
    string(APPEND DVS_PC_LIBS_PRIVATE " -l${DVS_CXX_RUNTIME}")
endif()
if(CMAKE_DL_LIBS)
    string(APPEND DVS_PC_LIBS_PRIVATE " -l${CMAKE_DL_LIBS}")
endif()
foreach(_pc dv-solve dv-solve-writer)
    configure_file(cmake/${_pc}.pc.in ${CMAKE_CURRENT_BINARY_DIR}/${_pc}.pc @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${_pc}.pc DESTINATION lib/pkgconfig)
endforeach()

include(CMakePackageConfigHelpers)
configure_file(cmake/dv-solveConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/dv-solveConfig.cmake @ONLY)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/dv-solveConfigVersion.cmake
    VERSION ${DVS_VERSION} COMPATIBILITY SameMinorVersion)
install(EXPORT dv-solveTargets NAMESPACE dv_solve::
    DESTINATION lib/cmake/dv-solve)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dv-solveConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/dv-solveConfigVersion.cmake
    DESTINATION lib/cmake/dv-solve)

# License notices of everything in libdv_solve.a: whoever ships a program
# linked with it must ship these too
install(FILES LICENSE DESTINATION share/doc/dv-solve)
install(FILES src/c/sat/kissat/LICENSE DESTINATION share/doc/dv-solve RENAME LICENSE.kissat)
if(DVS_WITH_CADICAL)
    install(FILES ${CADICAL_SRC_ROOT}/LICENSE DESTINATION share/doc/dv-solve
        RENAME LICENSE.cadical)
endif()

# ------------------------------------------------------------------ #
# SMT-LIB2 lexer test                                                 #
# ------------------------------------------------------------------ #

if(DV_SOLVE_BUILD_TOOLS)

enable_testing()

add_executable(test_smt2_lexer
    tests/c/test_smt2_lexer.c
    src/c/smt2/smt2_lexer.c
)
target_include_directories(test_smt2_lexer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/c
)
add_test(NAME test_smt2_lexer COMMAND test_smt2_lexer)
add_test(NAME test_kissat_smoke COMMAND test_kissat_smoke)

add_executable(test_dvs_sat tests/c/test_dvs_sat.c)
target_link_libraries(test_dvs_sat PRIVATE dv_solve kissat)
target_include_directories(test_dvs_sat PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_sat COMMAND test_dvs_sat)

add_executable(test_kissat_dvs_alloc tests/c/test_kissat_dvs_alloc.c)
target_link_libraries(test_kissat_dvs_alloc PRIVATE dv_solve kissat)
target_include_directories(test_kissat_dvs_alloc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_kissat_dvs_alloc COMMAND test_kissat_dvs_alloc)

add_executable(test_dvs_sat_incremental tests/c/test_dvs_sat_incremental.c)
target_link_libraries(test_dvs_sat_incremental PRIVATE dv_solve kissat)
target_include_directories(test_dvs_sat_incremental PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_sat_incremental COMMAND test_dvs_sat_incremental)

# CaDiCaL backend tests: exercise real incremental behavior. Skips itself at
# runtime when built with -DDVS_WITH_CADICAL=OFF, so it is always safe to run.
add_executable(test_dvs_sat_cadical tests/c/test_dvs_sat_cadical.c)
target_link_libraries(test_dvs_sat_cadical PRIVATE dv_solve)
target_include_directories(test_dvs_sat_cadical PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_sat_cadical COMMAND test_dvs_sat_cadical)

add_executable(test_dvs_aig tests/c/test_dvs_aig.c)
target_link_libraries(test_dvs_aig PRIVATE dv_solve)
target_include_directories(test_dvs_aig PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_aig COMMAND test_dvs_aig)

add_executable(test_dvs_aig_cnf tests/c/test_dvs_aig_cnf.c)
target_link_libraries(test_dvs_aig_cnf PRIVATE dv_solve kissat)
target_include_directories(test_dvs_aig_cnf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_aig_cnf COMMAND test_dvs_aig_cnf)

add_executable(test_dvs_bitblast tests/c/test_dvs_bitblast.c)
target_link_libraries(test_dvs_bitblast PRIVATE dv_solve kissat)
target_include_directories(test_dvs_bitblast PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bitblast COMMAND test_dvs_bitblast)

add_executable(test_dvs_bbsolver tests/c/test_dvs_bbsolver.c)
target_link_libraries(test_dvs_bbsolver PRIVATE dv_solve kissat)
target_include_directories(test_dvs_bbsolver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bbsolver COMMAND test_dvs_bbsolver)

add_executable(test_handle tests/c/test_handle.c)
target_link_libraries(test_handle PRIVATE dv_solve)
target_include_directories(test_handle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_handle COMMAND test_handle)

add_executable(test_linprobe tests/c/test_linprobe.c)
target_link_libraries(test_linprobe PRIVATE dv_solve)
target_include_directories(test_linprobe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_linprobe COMMAND test_linprobe)

add_executable(test_slice_share tests/c/test_slice_share.c)
target_link_libraries(test_slice_share PRIVATE dv_solve)
target_include_directories(test_slice_share PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_slice_share COMMAND test_slice_share)

add_executable(test_in_set tests/c/test_in_set.c)
target_link_libraries(test_in_set PRIVATE dv_solve)
target_include_directories(test_in_set PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_in_set COMMAND test_in_set)

add_executable(test_concat_learn tests/c/test_concat_learn.c)
target_link_libraries(test_concat_learn PRIVATE dv_solve)
target_include_directories(test_concat_learn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_concat_learn COMMAND test_concat_learn)

add_executable(test_truth_at tests/c/test_truth_at.c)
target_link_libraries(test_truth_at PRIVATE dv_solve)
target_include_directories(test_truth_at PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_truth_at COMMAND test_truth_at)

add_executable(test_deep_sum tests/c/test_deep_sum.c)
target_link_libraries(test_deep_sum PRIVATE dv_solve)
target_include_directories(test_deep_sum PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_deep_sum COMMAND test_deep_sum)

add_executable(test_presolve tests/c/test_presolve.c)
target_link_libraries(test_presolve PRIVATE dv_solve)
target_include_directories(test_presolve PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_presolve COMMAND test_presolve)
set_tests_properties(test_presolve PROPERTIES SKIP_RETURN_CODE 77)

add_executable(test_engine tests/c/test_engine.c)
target_link_libraries(test_engine PRIVATE dv_solve)
target_include_directories(test_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_engine COMMAND test_engine)

add_executable(test_canonical tests/c/test_canonical.c)
target_link_libraries(test_canonical PRIVATE dv_solve)
target_include_directories(test_canonical PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_canonical COMMAND test_canonical)

add_executable(test_evict tests/c/test_evict.c)
target_link_libraries(test_evict PRIVATE dv_solve)
target_include_directories(test_evict PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_evict COMMAND test_evict)

add_executable(test_arrays tests/c/test_arrays.c)
target_link_libraries(test_arrays PRIVATE dv_solve)
target_include_directories(test_arrays PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_arrays COMMAND test_arrays)

add_executable(test_parts tests/c/test_parts.c)
target_link_libraries(test_parts PRIVATE dv_solve)
target_include_directories(test_parts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_parts COMMAND test_parts)

add_executable(test_image tests/c/test_image.c)
target_link_libraries(test_image PRIVATE dv_solve)
target_include_directories(test_image PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_image COMMAND test_image)

add_executable(test_text tests/c/test_text.c)
target_link_libraries(test_text PRIVATE dv_solve)
target_include_directories(test_text PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_text COMMAND test_text)

add_executable(test_signed_slice tests/c/test_signed_slice.c)
target_link_libraries(test_signed_slice PRIVATE dv_solve)
target_include_directories(test_signed_slice PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_signed_slice COMMAND test_signed_slice)

add_executable(test_analysis_bounds tests/c/test_analysis_bounds.c)
target_link_libraries(test_analysis_bounds PRIVATE dv_solve)
target_include_directories(test_analysis_bounds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_analysis_bounds COMMAND test_analysis_bounds)

# The text form over a corpus of captured images (*.bin): set DVS_TEXT_CORPUS
# to the directory to make it a test.
add_executable(test_text_corpus tests/c/test_text_corpus.c)
target_link_libraries(test_text_corpus PRIVATE dv_solve)
target_include_directories(test_text_corpus PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
set(DVS_TEXT_CORPUS "" CACHE PATH "Directory of problem images for test_text_corpus")
if(DVS_TEXT_CORPUS)
    add_test(NAME test_text_corpus COMMAND test_text_corpus ${DVS_TEXT_CORPUS} --solve 200)
endif()

# Installs into the build tree and builds tests/pkgconfig against it with only
# the pkg-config flags, as an embedding program would (static runtime included).
find_program(DVS_PKG_CONFIG pkg-config)
if(TARGET dv_solve_rt AND DVS_PKG_CONFIG)
    set(_pc_prefix ${CMAKE_CURRENT_BINARY_DIR}/test_pkgconfig/prefix)
    set(_pc_cxx c++)
    if(CMAKE_CXX_COMPILER)
        set(_pc_cxx ${CMAKE_CXX_COMPILER})
    endif()
    add_test(NAME test_pkgconfig COMMAND sh -c
        "\"$0\" --install \"$1\" --prefix \"$2\" >/dev/null && CXX=\"$3\" sh \"$4\" \"$2\" \"$5\""
        ${CMAKE_COMMAND} ${CMAKE_BINARY_DIR} ${_pc_prefix} ${_pc_cxx}
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/pkgconfig/run.sh
        ${CMAKE_CURRENT_BINARY_DIR}/test_pkgconfig/work)
endif()

add_executable(test_dvs_bbsolver_incremental tests/c/test_dvs_bbsolver_incremental.c)
target_link_libraries(test_dvs_bbsolver_incremental PRIVATE dv_solve kissat)
target_include_directories(test_dvs_bbsolver_incremental PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bbsolver_incremental COMMAND test_dvs_bbsolver_incremental)

add_executable(test_bb_enumsamp tests/c/test_bb_enumsamp.c)
target_link_libraries(test_bb_enumsamp PRIVATE dv_solve kissat)
target_include_directories(test_bb_enumsamp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_bb_enumsamp COMMAND test_bb_enumsamp)

add_executable(test_bb_typed tests/c/test_bb_typed.c)
target_link_libraries(test_bb_typed PRIVATE dv_solve kissat)
target_include_directories(test_bb_typed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_bb_typed COMMAND test_bb_typed)

add_executable(test_cdcl_typed tests/c/test_cdcl_typed.c)
target_link_libraries(test_cdcl_typed PRIVATE dv_solve)
target_include_directories(test_cdcl_typed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_cdcl_typed COMMAND test_cdcl_typed)

add_executable(test_dvs_block_alloc_cache tests/c/test_dvs_block_alloc_cache.c)
target_link_libraries(test_dvs_block_alloc_cache PRIVATE dv_solve)
target_include_directories(test_dvs_block_alloc_cache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_block_alloc_cache COMMAND test_dvs_block_alloc_cache)

add_executable(test_dvs_alloc_resize tests/c/test_dvs_alloc_resize.c)
target_link_libraries(test_dvs_alloc_resize PRIVATE dv_solve)
target_include_directories(test_dvs_alloc_resize PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_alloc_resize COMMAND test_dvs_alloc_resize)

add_executable(test_checkpoint_pool tests/c/test_checkpoint_pool.c)
target_link_libraries(test_checkpoint_pool PRIVATE dv_solve)
target_include_directories(test_checkpoint_pool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_checkpoint_pool COMMAND test_checkpoint_pool)

add_executable(test_deep_checkpoints tests/c/test_deep_checkpoints.c)
target_link_libraries(test_deep_checkpoints PRIVATE dv_solve)
target_include_directories(test_deep_checkpoints PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_deep_checkpoints COMMAND test_deep_checkpoints)

add_executable(test_problem_lifetime tests/c/test_problem_lifetime.c)
target_link_libraries(test_problem_lifetime PRIVATE dv_solve)
target_include_directories(test_problem_lifetime PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_problem_lifetime COMMAND test_problem_lifetime)

add_executable(test_add_var_ids tests/c/test_add_var_ids.c)
target_link_libraries(test_add_var_ids PRIVATE dv_solve)
target_include_directories(test_add_var_ids PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_add_var_ids COMMAND test_add_var_ids)

add_executable(test_constraint_ids tests/c/test_constraint_ids.c)
target_link_libraries(test_constraint_ids PRIVATE dv_solve)
target_include_directories(test_constraint_ids PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_constraint_ids COMMAND test_constraint_ids)

add_executable(test_explain tests/c/test_explain.c)
target_link_libraries(test_explain PRIVATE dv_solve)
target_include_directories(test_explain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_explain COMMAND test_explain)

add_executable(test_signed_fold tests/c/test_signed_fold.c)
target_link_libraries(test_signed_fold PRIVATE dv_solve)
target_include_directories(test_signed_fold PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_signed_fold COMMAND test_signed_fold)

add_executable(test_growable_tables tests/c/test_growable_tables.c)
target_link_libraries(test_growable_tables PRIVATE dv_solve)
target_include_directories(test_growable_tables PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_growable_tables COMMAND test_growable_tables)

add_executable(test_clause_arena tests/c/test_clause_arena.c)
target_link_libraries(test_clause_arena PRIVATE dv_solve)
target_include_directories(test_clause_arena PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_clause_arena COMMAND test_clause_arena)

# The segmented pool at the default slot size, and at 256-byte slots so the
# test's allocations cross slots and take the large-object path constantly.
add_executable(test_dvs_spool tests/c/test_dvs_spool.c src/c/dvs_spool.c src/c/dvs_block_alloc.c)
target_include_directories(test_dvs_spool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_spool COMMAND test_dvs_spool)
add_executable(test_dvs_spool_shift8 tests/c/test_dvs_spool.c src/c/dvs_spool.c src/c/dvs_block_alloc.c)
target_include_directories(test_dvs_spool_shift8 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
target_compile_definitions(test_dvs_spool_shift8 PRIVATE DVS_SEG_SHIFT=8u)
add_test(NAME test_dvs_spool_shift8 COMMAND test_dvs_spool_shift8)

# The public API through dv_solve.h alone; the test includes no other header.
add_executable(test_public_api tests/c/test_public_api.c)
target_link_libraries(test_public_api PRIVATE dv_solve)
add_test(NAME test_public_api COMMAND test_public_api)

add_executable(test_ctx_dirty_buffer tests/c/test_ctx_dirty_buffer.c)
target_link_libraries(test_ctx_dirty_buffer PRIVATE dv_solve)
add_test(NAME test_ctx_dirty_buffer COMMAND test_ctx_dirty_buffer)

add_executable(test_reset_memory tests/c/test_reset_memory.c)
target_link_libraries(test_reset_memory PRIVATE dv_solve)
target_include_directories(test_reset_memory PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_reset_memory COMMAND test_reset_memory)

add_executable(test_clause_notify tests/c/test_clause_notify.c)
target_link_libraries(test_clause_notify PRIVATE dv_solve)
target_include_directories(test_clause_notify PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_clause_notify COMMAND test_clause_notify)

add_executable(test_dvs_arena tests/c/test_dvs_arena.c)
target_link_libraries(test_dvs_arena PRIVATE dv_solve)
target_include_directories(test_dvs_arena PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_arena COMMAND test_dvs_arena)

add_executable(test_dvs_bvdom tests/c/test_dvs_bvdom.c)
target_link_libraries(test_dvs_bvdom PRIVATE dv_solve)
target_include_directories(test_dvs_bvdom PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bvdom COMMAND test_dvs_bvdom)

add_executable(test_dvs_bv tests/c/test_dvs_bv.c)
target_link_libraries(test_dvs_bv PRIVATE dv_solve)
target_include_directories(test_dvs_bv PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bv COMMAND test_dvs_bv)

add_executable(test_wide_trail tests/c/test_wide_trail.c)
target_link_libraries(test_wide_trail PRIVATE dv_solve)
target_include_directories(test_wide_trail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_wide_trail COMMAND test_wide_trail)

add_executable(test_wide_gate tests/c/test_wide_gate.c)
target_link_libraries(test_wide_gate PRIVATE dv_solve)
target_include_directories(test_wide_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_wide_gate COMMAND test_wide_gate)

# Same test on the portable word loops only (no unsigned __int128).
add_executable(test_dvs_bv_noint128 tests/c/test_dvs_bv.c src/c/dvs_bv.c)
target_compile_definitions(test_dvs_bv_noint128 PRIVATE DVS_NO_INT128)
target_include_directories(test_dvs_bv_noint128 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bv_noint128 COMMAND test_dvs_bv_noint128)

# Line-oriented drivers for the randomized differential test
# tests/unit/test_dvs_bv_diff.py (checked against Python integers).
add_executable(dvs_bv_driver tests/c/dvs_bv_driver.c)
target_link_libraries(dvs_bv_driver PRIVATE dv_solve)
target_include_directories(dvs_bv_driver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_executable(dvs_bv_driver_noint128 tests/c/dvs_bv_driver.c src/c/dvs_bv.c)
target_compile_definitions(dvs_bv_driver_noint128 PRIVATE DVS_NO_INT128)
target_include_directories(dvs_bv_driver_noint128 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)

# ns/op micro-benchmark of dvs_bv vs the old smt2_eval.c limb loops.
add_executable(bench_dvs_bv tests/c/bench_dvs_bv.c src/c/dvs_bv.c)
target_include_directories(bench_dvs_bv PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_executable(bench_dvs_bv_noint128 tests/c/bench_dvs_bv.c src/c/dvs_bv.c)
target_compile_definitions(bench_dvs_bv_noint128 PRIVATE DVS_NO_INT128)
target_include_directories(bench_dvs_bv_noint128 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)

add_executable(test_prop_exhaustive tests/c/test_prop_exhaustive.c)
target_link_libraries(test_prop_exhaustive PRIVATE dv_solve)
target_include_directories(test_prop_exhaustive PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_prop_exhaustive COMMAND test_prop_exhaustive)

add_executable(test_dvs_bvbounds tests/c/test_dvs_bvbounds.c)
target_link_libraries(test_dvs_bvbounds PRIVATE dv_solve)
target_include_directories(test_dvs_bvbounds PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_bvbounds COMMAND test_dvs_bvbounds)

add_executable(test_dvs_wide_arith tests/c/test_dvs_wide_arith.c)
target_link_libraries(test_dvs_wide_arith PRIVATE dv_solve)
target_include_directories(test_dvs_wide_arith PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
add_test(NAME test_dvs_wide_arith COMMAND test_dvs_wide_arith)

# ------------------------------------------------------------------ #
# SMT-LIB2 parser test                                                 #
# ------------------------------------------------------------------ #

add_executable(test_smt2_parser
    tests/c/test_smt2_parser.c
    src/c/smt2/smt2_lexer.c
    src/c/smt2/smt2_parser.c
)
target_include_directories(test_smt2_parser PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/c
)
add_test(NAME test_smt2_parser COMMAND test_smt2_parser)

# In-process randomize() benchmark: reuses the frontend parser to build one
# problem once, then times rediversify+readback -- the per-randomize cost an
# embedded (DPI) Verilator integration would pay, with no parse/build/reset/IPC.
add_executable(bench_inproc
    tests/c/bench_inproc.c
    src/c/smt2/smt2_lexer.c
    src/c/smt2/smt2_parser.c
    src/c/smt2/smt2_frontend.c
    src/c/smt2/smt2_eval.c
)
target_link_libraries(bench_inproc PRIVATE dv_solve)
target_include_directories(bench_inproc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)

# The rand-core suite's C-API arm: compile a problem buffer once, then time
# N x (reset, solve, get values) with no Python in the timed path.
add_executable(bench_rand_capi tests/c/bench_rand_capi.c)
target_link_libraries(bench_rand_capi PRIVATE dv_solve)
target_include_directories(bench_rand_capi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)

# Replays a captured Verilator session over a pipe, through the in-process
# SMT-LIB front end, and through the builder API (cold and with a compiled-
# context cache), to cost each layer of the SMT-LIB integration.
add_executable(bench_vlt_replay
    tests/c/bench_vlt_replay.c
    src/c/smt2/smt2_lexer.c
    src/c/smt2/smt2_parser.c
    src/c/smt2/smt2_frontend.c
    src/c/smt2/smt2_eval.c
)
target_link_libraries(bench_vlt_replay PRIVATE dv_solve m)
target_include_directories(bench_vlt_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)


# ------------------------------------------------------------------ #
# SMT-LIB2 frontend unit tests                                        #
# ------------------------------------------------------------------ #

add_executable(test_smt2_frontend
    tests/c/test_smt2_frontend.c
    src/c/smt2/smt2_lexer.c
    src/c/smt2/smt2_parser.c
    src/c/smt2/smt2_frontend.c
    src/c/smt2/smt2_eval.c
)
target_link_libraries(test_smt2_frontend PRIVATE dv_solve)
target_include_directories(test_smt2_frontend PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/c
)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_options(test_smt2_frontend PRIVATE -fsanitize=address -g -O0)
    target_link_options(test_smt2_frontend PRIVATE -fsanitize=address)
endif()
add_test(NAME test_smt2_frontend COMMAND test_smt2_frontend)

endif()  # DV_SOLVE_BUILD_TOOLS

# ------------------------------------------------------------------ #
# dv-solve-smt2 executable                                            #
# ------------------------------------------------------------------ #
# Linked against a static build of the library, so the executable is
# self-contained: pip installs it into <env>/bin, and the relative path from
# there to site-packages/dv_solve (where the shared library lives) differs
# between venv, --user and system installs, so no RPATH could reach it.

if(DVS_BUILD_SMT2)

# On MSVC "self-contained" also means the static C runtime (/MT): pip's
# Scripts directory holds no VCRUNTIME140.dll or MSVCP140.dll, and delvewheel
# bundles them only for the package's own DLLs. Every object linked in has to
# agree on the runtime, so kissat and CaDiCaL get /MT copies for it.
set(_dvs_smt2_kissat kissat)
set(_dvs_smt2_cadical cadical)
set(_dvs_static_crt "MultiThreaded$<$<CONFIG:Debug>:Debug>")
if(MSVC)
    dvs_add_kissat(kissat_mt)
    set_target_properties(kissat_mt PROPERTIES MSVC_RUNTIME_LIBRARY ${_dvs_static_crt})
    set(_dvs_smt2_kissat kissat_mt)
    if(DVS_WITH_CADICAL)
        dvs_add_cadical_msvc(cadical_mt_objs cadical_mt kissat_mt)
        set_target_properties(cadical_mt_objs cadical_mt PROPERTIES
            MSVC_RUNTIME_LIBRARY ${_dvs_static_crt})
        set(_dvs_smt2_cadical cadical_mt)
    endif()
endif()

add_library(dv_solve_static STATIC ${DVS_SOURCES})
target_link_libraries(dv_solve_static PUBLIC ${_dvs_smt2_kissat} Threads::Threads)
if(DVS_WITH_CADICAL)
    # PUBLIC rather than dvs_apply_cadical's PRIVATE: a static archive does
    # not carry its dependencies, so they have to reach the executable's link.
    target_link_libraries(dv_solve_static PUBLIC ${_dvs_smt2_cadical})
    target_compile_definitions(dv_solve_static PRIVATE DVS_WITH_CADICAL=1)
endif()
if(DVS_CONTRADICTION_ANALYSIS)
    target_sources(dv_solve_static PRIVATE ${DVS_CONTRA_SOURCES})
    target_compile_definitions(dv_solve_static PRIVATE DVS_CONTRADICTION_ANALYSIS=1)
endif()
target_include_directories(dv_solve_static PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/c>
)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT MSVC)
    target_compile_options(dv_solve_static PRIVATE -fsanitize=address -g -O0)
endif()

set(SMT2_SOURCES
    src/c/smt2/smt2_lexer.c
    src/c/smt2/smt2_parser.c
    src/c/smt2/smt2_frontend.c
    src/c/smt2/smt2_eval.c
    src/c/smt2/smt2_oracle.c
    src/c/smt2/smt2_main.c
)

add_executable(dv-solve-smt2 ${SMT2_SOURCES})
if(MSVC)
    set_target_properties(dv_solve_static dv-solve-smt2 PROPERTIES
        MSVC_RUNTIME_LIBRARY ${_dvs_static_crt})
endif()
target_link_libraries(dv-solve-smt2 PRIVATE dv_solve_static Threads::Threads)

# Solves a DVS_CAPTURE file (src/c/dvs_capture.h) again through the handle
# API: checks the results and times the calls, without the client. Linked
# statically, as a simulator links the library, so its times are a floor.
add_executable(dvs_capture_replay tests/c/dvs_capture_replay.c)
target_link_libraries(dvs_capture_replay PRIVATE dv_solve_static Threads::Threads)
target_include_directories(dvs_capture_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/c)
if(DVS_WITH_CADICAL)
    set_target_properties(dvs_capture_replay PROPERTIES LINKER_LANGUAGE CXX)
endif()
# test_parts captured, replayed and an extract of it replayed
# (tests/c/test_capture_parts.sh). test_parts is a tool: a wheel build
# (DV_SOLVE_BUILD_TOOLS=OFF) has none, and naming it there fails the configure.
if(UNIX AND TARGET test_parts)
    add_test(NAME test_capture_parts COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/c/test_capture_parts.sh
             $<TARGET_FILE:test_parts> $<TARGET_FILE:dvs_capture_replay>)
endif()
if(DVS_WITH_CADICAL)
    # CaDiCaL is C++; link with the C++ driver so libstdc++/libc++ is pulled in.
    set_target_properties(dv-solve-smt2 PROPERTIES LINKER_LANGUAGE CXX)
    # Link libstdc++ statically into the CLI. One process per solve
    # (one-shot use, benchmark sweeps) otherwise pays the dynamic loader for
    # libstdc++.so's relocations at every start: ~19% of the user cycles of
    # 2170 small solves (docs/perf_plan_2026-10-17.md, item 4). The check
    # program throws, so it links the exception-handling objects the real
    # link needs (cmake/cadical.cmake keeps the DW.ref.* symbols they use).
    #
    # libgcc stays DYNAMIC (no -static-libgcc). The static libgcc_eh unwinder
    # of newer GCCs calls _dl_find_object, which needs GLIBC_2.35. RHEL 9 /
    # AlmaLinux 9 backport it into their glibc 2.34, so the link succeeds in
    # the manylinux_2_34 image, but auditwheel rejects the wheel and the
    # binary would not load on a stock glibc 2.34. libgcc_s.so.1 is on the
    # manylinux allow-list and is tiny, so dynamic linking costs nothing.
    option(DVS_STATIC_LIBSTDCXX "Link libstdc++ statically into dv-solve-smt2 (GNU/Linux)" ON)
    if(DVS_STATIC_LIBSTDCXX AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
            AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        include(CheckCXXSourceCompiles)
        set(_dvs_throw_src "#include <stdexcept>
int main() { try { throw std::runtime_error(\"x\"); } catch (...) {} return 0; }")
        set(CMAKE_REQUIRED_LINK_OPTIONS -static-libstdc++)
        check_cxx_source_compiles("${_dvs_throw_src}" DVS_HAVE_STATIC_LIBSTDCXX)
        if(DVS_HAVE_STATIC_LIBSTDCXX)
            target_link_options(dv-solve-smt2 PRIVATE -static-libstdc++)
        endif()
        unset(CMAKE_REQUIRED_LINK_OPTIONS)
    endif()
endif()
target_include_directories(dv-solve-smt2 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/c
)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT MSVC)
    target_compile_options(dv-solve-smt2 PRIVATE -fsanitize=address -g -O0)
    target_link_options(dv-solve-smt2 PRIVATE -fsanitize=address)
endif()
# Strip release builds: the wheel ships this file, and the symbol table is
# most of its size. -x on macOS keeps what dyld needs from a Mach-O exe.
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND CMAKE_STRIP AND NOT MSVC)
    if(APPLE)
        set(_dvs_strip_args -x)
    else()
        set(_dvs_strip_args --strip-all)
    endif()
    add_custom_command(TARGET dv-solve-smt2 POST_BUILD
        COMMAND ${CMAKE_STRIP} ${_dvs_strip_args} $<TARGET_FILE:dv-solve-smt2>
        VERBATIM)
endif()
# Drop the GNU property note from the Linux x86_64 executable. The
# manylinux_2_34 image (AlmaLinux 9) builds glibc for x86-64-v2, so its
# crt1.o is marked "ISA needed: x86-64-v2", and the linker copies that into
# every executable (not into shared libraries, which do not link crt1.o).
# auditwheel then refuses the wheel for the baseline x86_64 policy, although
# none of dv-solve's own code needs more than baseline. -z x86-64-baseline
# cannot override it: that image's ld aborts on the merge. The note also holds
# the CET (IBT/SHSTK) markers, which are lost with it.
if(CMAKE_BUILD_TYPE STREQUAL "Release" AND CMAKE_OBJCOPY
        AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
        AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    add_custom_command(TARGET dv-solve-smt2 POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} --remove-section .note.gnu.property
                $<TARGET_FILE:dv-solve-smt2>
        VERBATIM)
endif()
install(TARGETS dv-solve-smt2 RUNTIME DESTINATION bin)

endif()  # DVS_BUILD_SMT2

# Every target that compiles dvs_build_info.c needs the generated header first.
foreach(_dvs_t dv_solve dv_solve_debug dv_solve_dpi dv_solve_static dv_solve_rt_objs)
    if(TARGET ${_dvs_t})
        add_dependencies(${_dvs_t} dvs_git_info)
        target_link_libraries(${_dvs_t} PRIVATE ${CMAKE_DL_LIBS})   # dladdr
    endif()
endforeach()

# Tests re-check every model against the problem (dvs_handle.c; off by
# default, for speed).
if(DV_SOLVE_BUILD_TOOLS)
    get_property(_dvs_tests DIRECTORY PROPERTY TESTS)
    set_tests_properties(${_dvs_tests} PROPERTIES ENVIRONMENT DVS_VALIDATE=1)
endif()

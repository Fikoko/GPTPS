cmake_minimum_required(VERSION 3.13)
project(gptps VERSION 1.19.0 LANGUAGES C)

# GPTPS - General Purpose Task Processing System.
# Embeddable, in-process C99 task-processing library. Core is strict C99;
# platform specifics live behind the HAL (see include/gptps_hal.h).

include(GNUInstallDirs)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(WIN32)
    # mingw's <windows.h> relies on GNU extensions; the core itself stays C99-portable.
    set(CMAKE_C_EXTENSIONS ON)
endif()
if(MSVC)
    # MSVC has no /std:c99; C11 is its earliest selectable C mode and a superset of
    # the C99 the core targets. (Default MSVC is C89 and would reject C99 syntax.)
    set(CMAKE_C_STANDARD 11)
    # Quiet the C4996 deprecation noise MSVC emits for ISO C (fopen, ...) and POSIX
    # (_isatty, ...) names; the code uses them portably and correctly.
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
    # Sources are UTF-8. Without /utf-8 MSVC reads a file with no byte order mark in
    # the build machine's ANSI code page, so a non-ASCII letter in a string literal
    # (or a comment) would mean something else on each runner. The sources spell such
    # letters with escapes anyway; this keeps a slip from changing a test's meaning.
    add_compile_options(/utf-8)
    # The test/example suite uses GCC __atomic_* builtins for cross-thread counters;
    # force-include a shim mapping them to Win32 Interlocked* under MSVC. Inert for
    # the library itself (it routes atomics through the HAL, not these builtins).
    add_compile_options(/FI${CMAKE_CURRENT_SOURCE_DIR}/tests/test_atomic_compat.h)
endif()

# The release version necessarily lives in two places: project(VERSION) drives
# packaging (gptps.pc, gptps-config-version.cmake), while GPTPS_VERSION_STRING is what
# a consumer compiles against - and it is the ONLY one that exists for the
# amalgamation or a plain `cc -std=c99` build, where CMake never runs. Assert they
# agree here, so drift is a configure error rather than a shipped inconsistency.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/include/gptps.h _gptps_hdr)
string(REGEX MATCH "#define[ \t]+GPTPS_VERSION_STRING[ \t]+\"([0-9]+\\.[0-9]+\\.[0-9]+)\"" _ "${_gptps_hdr}")
if(NOT CMAKE_MATCH_1)
    message(FATAL_ERROR "could not read GPTPS_VERSION_STRING from include/gptps.h")
elseif(NOT CMAKE_MATCH_1 STREQUAL PROJECT_VERSION)
    message(FATAL_ERROR
        "version drift: project(VERSION ${PROJECT_VERSION}) but include/gptps.h says "
        "GPTPS_VERSION_STRING \"${CMAKE_MATCH_1}\". Update both.")
endif()

# The public numeric macros are part of the same release contract.  Checking only
# GPTPS_VERSION_STRING previously allowed a release to report a different version
# to callers that use GPTPS_VERSION_MAJOR/MINOR/PATCH.
foreach(_part MAJOR MINOR PATCH)
    string(REGEX MATCH
        "#define[ \t]+GPTPS_VERSION_${_part}[ \t]+([0-9]+)"
        _ "${_gptps_hdr}")
    if(CMAKE_MATCH_1 STREQUAL "")
        message(FATAL_ERROR
            "could not read GPTPS_VERSION_${_part} from include/gptps.h")
    endif()
    if(NOT CMAKE_MATCH_1 EQUAL PROJECT_VERSION_${_part})
        message(FATAL_ERROR
            "version drift: project ${_part} is ${PROJECT_VERSION_${_part}} but "
            "GPTPS_VERSION_${_part} is ${CMAKE_MATCH_1}")
    endif()
endforeach()
unset(_gptps_hdr)

# --- library (grows as modules land) ---------------------------------------
# Core is portable C99; the HAL + executor backend are selected per platform.
set(GPTPS_SRC src/alloc.c src/config.c src/config_toml.c src/settings.c src/engine.c)
if(WIN32)
    set(_gptps_hal src/hal_win.c)
    set(_gptps_exec src/exec_win.c)                             # CreateProcess/Job-Object program executor
else()
    set(_gptps_hal src/hal_posix.c)
    set(_gptps_exec src/exec_oop_posix.c)                       # out-of-process executor
endif()
# The HAL is a real module boundary (freestanding/hal_stub.c proves it), so a
# downstream on an unlisted platform can substitute its own implementation of
# include/gptps_hal.h wholesale. This was documented below as supported but never
# actually read, which meant setting it silently built the stock HAL anyway.
set(GPTPS_HAL_SOURCE "" CACHE FILEPATH
    "Replace the bundled HAL with this implementation of include/gptps_hal.h")
if(GPTPS_HAL_SOURCE)
    if(NOT EXISTS "${GPTPS_HAL_SOURCE}")
        message(FATAL_ERROR "GPTPS_HAL_SOURCE does not exist: ${GPTPS_HAL_SOURCE}")
    endif()
    set(_gptps_hal "${GPTPS_HAL_SOURCE}")
    message(STATUS "gptps: using custom HAL ${GPTPS_HAL_SOURCE}")
endif()
# The process executors (GPTPS_EXEC_OOP / GPTPS_EXEC_PROGRAM) are platform code
# without being HAL: the engine calls gptps_oop_execute and gptps_program_execute
# unconditionally, so a target is linked with exactly one file defining both. The
# bundled ones need fork/poll/<sys/wait.h> (POSIX) or CreateProcess (Windows). A
# target with no process model - an RTOS, bare metal - replaces it here, usually with
# freestanding/exec_stub.c, which reports GPTPS_E_IO for every such job. Without this
# option -DGPTPS_HAL_SOURCE alone still compiled exec_oop_posix.c and could not
# configure or build for such a target at all.
set(GPTPS_EXEC_SOURCE "" CACHE FILEPATH
    "Replace the bundled process executor with this file (e.g. freestanding/exec_stub.c)")
if(GPTPS_EXEC_SOURCE)
    if(NOT EXISTS "${GPTPS_EXEC_SOURCE}")
        message(FATAL_ERROR "GPTPS_EXEC_SOURCE does not exist: ${GPTPS_EXEC_SOURCE}")
    endif()
    set(_gptps_exec "${GPTPS_EXEC_SOURCE}")
    message(STATUS "gptps: using custom process executor ${GPTPS_EXEC_SOURCE}")
endif()
list(APPEND GPTPS_SRC ${_gptps_exec} ${_gptps_hal})
add_library(gptps STATIC ${GPTPS_SRC})
target_include_directories(gptps
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
# Feature-test macros are defined inside the HAL sources themselves (so the
# single-file amalgamation and a plain `cc -std=c99` build too), not here.
if(NOT MSVC)
    target_compile_options(gptps PRIVATE -Wall -Wextra)
endif()

# Optional platform-optimized HAL: a build-time scale knob (adaptive/spin mutexes on
# glibc) that stays OFF by default, so the portable C99 path is the untouched default.
# The whole HAL is a module boundary, so scaling here needs no core change. A downstream
# can also replace the HAL source wholesale via -DGPTPS_HAL_SOURCE=<file> (declared
# with the library sources above).
option(GPTPS_HAL_FAST "Build the platform-optimized HAL (adaptive mutexes; glibc)" OFF)
if(GPTPS_HAL_FAST)
    target_compile_definitions(gptps PRIVATE GPTPS_HAL_FAST)
endif()
# --- what to build (a downstream consumer gets the LIBRARY only) -----------
# Default ON at top level, OFF when GPTPS is add_subdirectory'd / FetchContent'd:
# without this a consumer inherited all 43 CTest tests and had to build every test
# and example binary to get libgptps.a. (PROJECT_IS_TOP_LEVEL needs CMake 3.21 and
# this project supports 3.13, hence the explicit comparison.)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(GPTPS_IS_TOP_LEVEL ON)
else()
    set(GPTPS_IS_TOP_LEVEL OFF)
endif()
option(GPTPS_BUILD_TESTS    "Build the GPTPS test suite"  ${GPTPS_IS_TOP_LEVEL})
option(GPTPS_BUILD_EXAMPLES "Build the GPTPS examples"    ${GPTPS_IS_TOP_LEVEL})

# The thread library and the dynamic loader. The bundled HALs use them (pthreads and
# dlopen on POSIX), and so does the bundled POSIX executor (pthread_sigmask). A port
# that replaces BOTH files (-DGPTPS_HAL_SOURCE and -DGPTPS_EXEC_SOURCE) gets neither
# from here: the core itself calls only the HAL, so an RTOS or bare-metal target
# configures with no thread library at all, and links whatever its own HAL needs
# (target_link_libraries(gptps ...) after add_subdirectory, or GPTPS_PORT_LIBS). Said
# once at configure time, so nobody is left wondering where -lpthread went.
# The suite and the examples are hosted programs that use threads themselves, so
# building them still requires the library.
set(GPTPS_PORT_LIBS "" CACHE STRING
    "Libraries a custom HAL / executor needs (linked PUBLIC to gptps)")
if(GPTPS_HAL_SOURCE AND GPTPS_EXEC_SOURCE)
    set(_gptps_bundled_platform OFF)
else()
    set(_gptps_bundled_platform ON)
endif()
set(GPTPS_PC_PRIVATE_LIBS "")
if(_gptps_bundled_platform OR GPTPS_BUILD_TESTS OR GPTPS_BUILD_EXAMPLES)
    set(THREADS_PREFER_PTHREAD_FLAG ON)
    find_package(Threads REQUIRED)
endif()
if(_gptps_bundled_platform)
    target_link_libraries(gptps PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    # The core calls dlopen for the add-on loader, so a static `pkg-config --libs gptps`
    # link without -ldl fails with an undefined reference on glibc < 2.34.
    set(GPTPS_PC_PRIVATE_LIBS "-lpthread")
    foreach(_l IN LISTS CMAKE_DL_LIBS)
        set(GPTPS_PC_PRIVATE_LIBS "${GPTPS_PC_PRIVATE_LIBS} -l${_l}")
    endforeach()
    set(GPTPS_CONFIG_NEEDS_THREADS ON)
else()
    message(STATUS "gptps: custom HAL and executor - linking no thread or loader "
                   "library into gptps; GPTPS_PORT_LIBS='${GPTPS_PORT_LIBS}'")
    set(GPTPS_CONFIG_NEEDS_THREADS OFF)
endif()
if(GPTPS_PORT_LIBS)
    target_link_libraries(gptps PUBLIC ${GPTPS_PORT_LIBS})
    foreach(_l IN LISTS GPTPS_PORT_LIBS)
        if(_l MATCHES "^-" OR IS_ABSOLUTE "${_l}")
            set(GPTPS_PC_PRIVATE_LIBS "${GPTPS_PC_PRIVATE_LIBS} ${_l}")
        else()
            set(GPTPS_PC_PRIVATE_LIBS "${GPTPS_PC_PRIVATE_LIBS} -l${_l}")
        endif()
    endforeach()
endif()

# pkg-config substitutions. Computed HERE, above add_subdirectory(addons), because
# the add-on .pc files are generated inside that subdirectory and would otherwise
# interpolate an empty prefix - which resolves to the pkgconfig directory itself and
# produces -I paths that silently do not exist.
#
# GPTPS_PC_PREFIX_REL: how many levels up from <libdir>/pkgconfig the install prefix
# is. Computed rather than hardcoded "../.." because libdir is `lib` on some systems,
# `lib64` on others and `lib/x86_64-linux-gnu` on Debian multiarch. This is what makes
# the generated .pc files relocatable; see cmake/gptps.pc.in.
file(RELATIVE_PATH GPTPS_PC_PREFIX_REL
     "${CMAKE_INSTALL_FULL_LIBDIR}/pkgconfig" "${CMAKE_INSTALL_PREFIX}")
string(REGEX REPLACE "/$" "" GPTPS_PC_PREFIX_REL "${GPTPS_PC_PREFIX_REL}")
# GPTPS_PC_PRIVATE_LIBS (-lpthread, -ldl, or a port's own) is set with the thread
# library above.

# --- add-ons (one installable library each) --------------------------------
# The suite links the real add-on LIBRARIES rather than compiling their sources in,
# so a broken add-on target - a missing install, a wrong INSTALL_INTERFACE, a source
# dropped from the table - fails the existing suite immediately instead of surviving
# until a stranger tries to link it.
#
# The downstream guarantee is preserved: an add_subdirectory/FetchContent consumer
# gets GPTPS_IS_TOP_LEVEL=OFF, so tests, examples AND add-ons all default OFF - just
# libgptps.a. Opting in is two lines:
#     set(GPTPS_BUILD_ADDONS ON)
#     set(GPTPS_ADDONS "durable_queue;pool")
if(GPTPS_BUILD_TESTS OR GPTPS_BUILD_EXAMPLES)
    set(_addons_default ON)
else()
    set(_addons_default ${GPTPS_IS_TOP_LEVEL})
endif()
option(GPTPS_BUILD_ADDONS "Build the bundled add-on libraries" ${_addons_default})
if(GPTPS_BUILD_ADDONS)
    add_subdirectory(addons)
elseif(GPTPS_BUILD_TESTS OR GPTPS_BUILD_EXAMPLES)
    message(FATAL_ERROR
        "GPTPS_BUILD_TESTS/EXAMPLES need GPTPS_BUILD_ADDONS=ON: many of the tests and "
        "examples exercise the add-ons. Configure with -DGPTPS_BUILD_ADDONS=ON, or turn "
        "the suite off. (Silently dropping those tests would be the worse answer.)")
endif()


# --- install / packaging (cmake --install; find_package(gptps); pkg-config) -
# NOTE: this block must stay BELOW add_subdirectory(addons) - install(EXPORT) has to
# follow every install(TARGETS ... EXPORT gptps-targets), and gptps-config.cmake.in
# interpolates GPTPS_BUILT_ADDONS.
include(CMakePackageConfigHelpers)
# Without PIC, libgptps.a cannot be linked into a consumer's shared library - a
# normal thing for an ecosystem host to be.
set_target_properties(gptps PROPERTIES POSITION_INDEPENDENT_CODE ON)
install(TARGETS gptps EXPORT gptps-targets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES include/gptps.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT gptps-targets
        FILE gptps-targets.cmake NAMESPACE gptps::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/gptps)
configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gptps-config.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/gptps-config.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/gptps)
write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/gptps-config-version.cmake
        VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/gptps-config.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/gptps-config-version.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/gptps)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/gptps.pc.in
               ${CMAKE_CURRENT_BINARY_DIR}/gptps.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/gptps.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

# --- plug-in conformance harness (a shipped tool, not a test artefact) ------
# Links libgptps so it can SYNTHESISE historical host-table shapes out of public
# symbols - which is how it tests the one thing the engine structurally cannot: that
# a plug-in does not read past the table size it was handed. Installed to bin/ so a
# third-party author can run it against their own .so.
# It used to be built inside the GPTPS_BUILD_TESTS block, so `cmake --install` from a
# default (tests-off) consumer build silently produced no bin/gptps_conformance at
# all - while docs/PACKAGING.md listed it as part of the install tree and
# docs/PLUGINS.md told authors to run it. Its own option, defaulting on, so the
# documented install tree is what a packager actually gets.
option(GPTPS_BUILD_CONFORMANCE
       "Build and install the plug-in conformance harness (bin/gptps_conformance)" ON)
if(GPTPS_BUILD_CONFORMANCE)
    add_executable(gptps_conformance tools/gptps_conformance.c)
    target_include_directories(gptps_conformance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(gptps_conformance PRIVATE gptps)
    install(TARGETS gptps_conformance RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# Examples register CTest tests too, so testing is enabled when EITHER is on.
if(GPTPS_BUILD_TESTS OR GPTPS_BUILD_EXAMPLES)
    enable_testing()
endif()

if(GPTPS_BUILD_TESTS)
# --- tests (CTest) ---------------------------------------------------------
add_executable(test_constraint tests/test_constraint.c)
target_include_directories(test_constraint
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_constraint PRIVATE gptps)
add_test(NAME constraint COMMAND test_constraint)
set_tests_properties(constraint PROPERTIES TIMEOUT 30)

add_executable(test_cancel tests/test_cancel.c)
target_include_directories(test_cancel
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_cancel PRIVATE gptps)
add_test(NAME cancel COMMAND test_cancel)
set_tests_properties(cancel PROPERTIES TIMEOUT 30)

add_executable(test_service tests/test_service.c)
target_include_directories(test_service
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_service PRIVATE gptps)
add_test(NAME service COMMAND test_service)
set_tests_properties(service PROPERTIES TIMEOUT 30)

add_executable(test_abi tests/test_abi.c)   # append-safe input-struct guards (frozen minimums)
target_include_directories(test_abi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_abi PRIVATE gptps)
# read back to check every GPTPS_TASK_* / _SUBMIT_* / ... flag is listed and distinct
target_compile_definitions(test_abi PRIVATE
    GPTPS_PUBLIC_HEADER="${CMAKE_CURRENT_SOURCE_DIR}/include/gptps.h")
add_test(NAME abi COMMAND test_abi)
set_tests_properties(abi PROPERTIES TIMEOUT 30)

add_executable(test_backpressure tests/test_backpressure.c)
target_include_directories(test_backpressure
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_backpressure PRIVATE gptps)
add_test(NAME backpressure COMMAND test_backpressure)
set_tests_properties(backpressure PROPERTIES TIMEOUT 30)

add_executable(test_budget_shrink tests/test_budget_shrink.c)
target_include_directories(test_budget_shrink
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_budget_shrink PRIVATE gptps)
add_test(NAME budget_shrink COMMAND test_budget_shrink)
set_tests_properties(budget_shrink PROPERTIES TIMEOUT 30)

add_executable(test_submit_ex tests/test_submit_ex.c)
target_include_directories(test_submit_ex
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_submit_ex PRIVATE gptps)
add_test(NAME submit_ex COMMAND test_submit_ex)
set_tests_properties(submit_ex PROPERTIES TIMEOUT 30)

add_executable(test_resource tests/test_resource.c)
target_include_directories(test_resource
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_resource PRIVATE gptps)
add_test(NAME resource COMMAND test_resource)
set_tests_properties(resource PROPERTIES TIMEOUT 30)

add_executable(test_foundation tests/test_foundation.c)
target_include_directories(test_foundation
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_foundation PRIVATE gptps)
add_test(NAME foundation COMMAND test_foundation)

# Does the HAL keep its contract (include/gptps_hal.h, docs/HAL.md)? Built against
# whichever HAL this build uses, so a -DGPTPS_HAL_SOURCE port is held to the same
# checks. The dynamic-loading checks are a test of their own, so the s390x job can
# leave them out with the other dlopen tests and still run the rest.
add_executable(test_hal_conformance tests/test_hal_conformance.c)
target_include_directories(test_hal_conformance
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_hal_conformance PRIVATE gptps)
add_dependencies(test_hal_conformance addon_demo)
add_test(NAME hal_conformance COMMAND test_hal_conformance)
add_test(NAME hal_conformance_dl COMMAND test_hal_conformance --dl-only $<TARGET_FILE:addon_demo>)
set_tests_properties(hal_conformance hal_conformance_dl PROPERTIES TIMEOUT 120)
# What the bundled POSIX HAL does beyond the contract: the cgroup clamp auto-tune
# sizes by, and a settings save's replace (permissions with no window, durable).
if(NOT WIN32 AND NOT GPTPS_HAL_SOURCE)
    add_executable(test_hal_posix tests/test_hal_posix.c)
    target_include_directories(test_hal_posix PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_hal_posix PRIVATE gptps)
    add_test(NAME hal_posix COMMAND test_hal_posix)
endif()

add_executable(test_engine tests/test_engine.c)
target_include_directories(test_engine
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_engine PRIVATE gptps)
add_test(NAME engine COMMAND test_engine)

add_executable(test_version tests/test_version.c)
target_link_libraries(test_version PRIVATE gptps)
target_include_directories(test_version PRIVATE include)
add_test(NAME version COMMAND test_version)
set_tests_properties(engine version PROPERTIES TIMEOUT 30)

add_executable(test_failure tests/test_failure.c)
target_include_directories(test_failure
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_failure PRIVATE gptps)
add_test(NAME failure COMMAND test_failure)
set_tests_properties(failure PROPERTIES TIMEOUT 30)

add_executable(test_toml tests/test_toml.c) # config-file parsing + overrides
target_include_directories(test_toml
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_toml PRIVATE gptps)
target_compile_definitions(test_toml PRIVATE ADDON_DEMO_PATH="$<TARGET_FILE:addon_demo>"
    EXAMPLE_TOML_PATH="${CMAKE_CURRENT_SOURCE_DIR}/gptps.example.toml")
add_test(NAME toml COMMAND test_toml)
set_tests_properties(toml PROPERTIES TIMEOUT 30)

# the config file: strict checks, deferred keys, gptps_config_check, reload, and
# gptps_settings_save editing a file in place

add_executable(test_deadline tests/test_deadline.c)   # due time (ABI 2.6) on the scheduler / constraint seams
target_include_directories(test_deadline PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_deadline PRIVATE gptps)
add_test(NAME deadline COMMAND test_deadline)
set_tests_properties(deadline PROPERTIES TIMEOUT 30)

add_executable(test_scheduler tests/test_scheduler.c) # priority + skip-to-fit + reservation
target_include_directories(test_scheduler
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_scheduler PRIVATE gptps)
add_test(NAME scheduler COMMAND test_scheduler)
set_tests_properties(scheduler PROPERTIES TIMEOUT 30)

add_executable(test_admission_order tests/test_admission_order.c) # admission ORDER contract
target_include_directories(test_admission_order
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_admission_order PRIVATE gptps)
add_test(NAME admission_order COMMAND test_admission_order)
set_tests_properties(admission_order PROPERTIES TIMEOUT 60)

# Complexity gate, not a benchmark: asserts admission stays LINEAR in queue depth.
# It compares two runs on the same machine, so it carries over to a loaded runner in
# a way an absolute throughput number would not.
add_executable(test_admission_perf tests/test_admission_perf.c)
target_include_directories(test_admission_perf
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_admission_perf PRIVATE gptps)
add_test(NAME admission_perf COMMAND test_admission_perf)
set_tests_properties(admission_perf PROPERTIES TIMEOUT 120)

# Complexity gate, like admission_perf: registering, listing, saving and unregistering
# task types' settings, and parsing a config file, stay LINEAR in their count. Each was
# quadratic - 1,600 task types took 8 s to register.
add_executable(test_settings_perf tests/test_settings_perf.c)
target_include_directories(test_settings_perf
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_settings_perf PRIVATE gptps)
add_test(NAME settings_perf COMMAND test_settings_perf)
set_tests_properties(settings_perf PROPERTIES TIMEOUT 180)

# Invariant oracle for the settings registry's indexes (by key, by owner, by
# position): every answer equals the plain list's, also while index memory is refused.
add_executable(test_settings_index tests/test_settings_index.c)
target_include_directories(test_settings_index
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_settings_index PRIVATE gptps)
add_test(NAME settings_index COMMAND test_settings_index)
set_tests_properties(settings_index PROPERTIES TIMEOUT 60)

# And where memory, not slots, binds: a queue saturated by memory, and a constraint
# DEFERring a run of items behind ones that do not fit (the admission memo, and the
# walk resuming where it stood).
add_executable(test_saturation_perf tests/test_saturation_perf.c)
target_include_directories(test_saturation_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_saturation_perf PRIVATE gptps)
add_test(NAME saturation_perf COMMAND test_saturation_perf)
set_tests_properties(saturation_perf PROPERTIES TIMEOUT 120)

# Bounded mode (docs/BOUNDED.md): once the first submit has sealed the engine, the
# work path neither allocates nor frees - a counting allocator holds it to that, in
# MANUAL and THREADED mode.
add_executable(test_bounded tests/test_bounded.c)
target_include_directories(test_bounded
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_bounded PRIVATE gptps)
add_test(NAME bounded COMMAND test_bounded)
set_tests_properties(bounded PROPERTIES TIMEOUT 120)

# White-box: the handle index's open addressing, against a reference model. It
# includes engine.c (the index is static), so it links the rest of the core beside it.
set(_gptps_src_but_engine ${GPTPS_SRC})
list(REMOVE_ITEM _gptps_src_but_engine src/engine.c)
add_executable(test_hidx tests/test_hidx.c ${_gptps_src_but_engine})
target_include_directories(test_hidx
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_hidx PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
add_test(NAME hidx COMMAND test_hidx)
set_tests_properties(hidx PROPERTIES TIMEOUT 120)

# White-box too: the per-type queue counts behind gptps_task_get_info (ABI 2.9),
# re-counted by the old walk after every step of random runs - three seeds, and on
# the simulation HAL its THREADED legs run on the seeded schedule.
add_executable(test_counts tests/test_counts.c ${_gptps_src_but_engine})
target_include_directories(test_counts
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_counts PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(GPTPS_HAL_SOURCE MATCHES "hal_sim\\.c$")
    target_compile_definitions(test_counts PRIVATE GPTPS_TEST_HAL_SIM=1)
endif()
add_test(NAME counts COMMAND test_counts)
add_test(NAME counts_seed2 COMMAND test_counts 2)
add_test(NAME counts_seed3 COMMAND test_counts 3)
set_tests_properties(counts counts_seed2 counts_seed3 PROPERTIES TIMEOUT 300)

# White-box as well: the admission memo. Every change on its list, made to an engine
# it declared blocked, must be acted on at the next step; nothing that fits may hide
# behind it (re-proved by the walk after every step); and a saturated THREADED engine
# is not woken once per submit, nor misses the wake that ends the saturation.
add_executable(test_admission_memo tests/test_admission_memo.c ${_gptps_src_but_engine})
target_include_directories(test_admission_memo
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_admission_memo PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(GPTPS_HAL_SOURCE MATCHES "hal_sim\\.c$")
    target_compile_definitions(test_admission_memo PRIVATE GPTPS_TEST_HAL_SIM=1)
endif()
add_test(NAME admission_memo COMMAND test_admission_memo)
add_test(NAME admission_memo_seed2 COMMAND test_admission_memo 2)
set_tests_properties(admission_memo admission_memo_seed2 PROPERTIES TIMEOUT 120)

# gptps_task_get_info and gptps_engine_counts stay O(1) in queue depth: 64 types and
# 100k queued against one type and a short queue, as a ratio.
add_executable(test_counts_perf tests/test_counts_perf.c)
target_include_directories(test_counts_perf
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_counts_perf PRIVATE gptps)
add_test(NAME counts_perf COMMAND test_counts_perf)
set_tests_properties(counts_perf PROPERTIES TIMEOUT 120)

# The same kind of gate for gptps_cancel: finding and unlinking an item stays O(1) in
# queue depth, in intake and in `delayed`, and a cancel never costs the next submit.
add_executable(test_cancel_perf tests/test_cancel_perf.c)
target_include_directories(test_cancel_perf
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_cancel_perf PRIVATE gptps)
add_test(NAME cancel_perf COMMAND test_cancel_perf)
set_tests_properties(cancel_perf PROPERTIES TIMEOUT 120)

# And for `delayed`: a dispatcher pass costs nothing per parked item (retries in
# backoff, DEFERs, NOT_BEFORE starts), and parking stays O(log d).
add_executable(test_delayed_perf tests/test_delayed_perf.c)
target_include_directories(test_delayed_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_delayed_perf PRIVATE gptps)
add_test(NAME delayed_perf COMMAND test_delayed_perf)
set_tests_properties(delayed_perf PROPERTIES TIMEOUT 120)

# GPTPS_SUBMIT_NOT_BEFORE (ABI 2.12): a start time; due-order promotion, cancel,
# shutdown hand-back, MANUAL and THREADED.
add_executable(test_not_before tests/test_not_before.c)
target_include_directories(test_not_before PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_not_before PRIVATE gptps)
add_test(NAME not_before COMMAND test_not_before)
set_tests_properties(not_before PROPERTIES TIMEOUT 60)

# The per-item tag (ABI 2.12, GPTPS_SUBMIT_TAG): on every event, both seams, the dead
# letter and the ctx, through retries, REQUEUE, re-drive, shutdown_ex and a service's
# restarts; gptps_ctx_handle.
add_executable(test_tag tests/test_tag.c)
target_include_directories(test_tag PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_tag PRIVATE gptps)
add_test(NAME tag COMMAND test_tag)
set_tests_properties(tag PROPERTIES TIMEOUT 60)

# The 2.12 control plane: a per-type dispatch pause, the per-type intake cap, cancelling
# a type's items, and gptps_item_state's phase and wait reason; MANUAL and THREADED.
add_executable(test_control_plane tests/test_control_plane.c)
target_include_directories(test_control_plane PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_control_plane PRIVATE gptps)
add_test(NAME control_plane COMMAND test_control_plane)
set_tests_properties(control_plane PROPERTIES TIMEOUT 60)

# A dispatch pause costs admission nothing per held item, and a resume is O(k log n):
# a complexity gate on the shape of the curve, like delayed_perf.
add_executable(test_pause_perf tests/test_pause_perf.c)
target_include_directories(test_pause_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_pause_perf PRIVATE gptps)
add_test(NAME pause_perf COMMAND test_pause_perf)
set_tests_properties(pause_perf PROPERTIES TIMEOUT 120)

add_executable(test_deadletter tests/test_deadletter.c) # dead-letter drain API
target_include_directories(test_deadletter
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_deadletter PRIVATE gptps)
add_test(NAME deadletter COMMAND test_deadletter)
set_tests_properties(deadletter PROPERTIES TIMEOUT 30)

# gptps_config.max_dead_letters and .shutdown_grace_ms: 0 = not set, GPTPS_LIMIT_NONE =
# no limit, an older caller's struct, and the config file's precedence (#15).
add_executable(test_open_limits tests/test_open_limits.c)
target_include_directories(test_open_limits
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_open_limits PRIVATE gptps)
add_test(NAME open_limits COMMAND test_open_limits)
set_tests_properties(open_limits PROPERTIES TIMEOUT 60)

add_executable(test_settings tests/test_settings.c) # unified settings registry
target_include_directories(test_settings
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_settings PRIVATE gptps)
add_test(NAME settings COMMAND test_settings)
set_tests_properties(settings PROPERTIES TIMEOUT 30)

add_executable(test_settings_length tests/test_settings_length.c)
target_link_libraries(test_settings_length PRIVATE gptps)
add_test(NAME settings_length COMMAND test_settings_length)
set_tests_properties(settings_length PROPERTIES TIMEOUT 30)

add_executable(test_taskmgmt tests/test_taskmgmt.c) # runtime task management + generic settings
target_include_directories(test_taskmgmt
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_taskmgmt PRIVATE gptps)
add_test(NAME taskmgmt COMMAND test_taskmgmt)
set_tests_properties(taskmgmt PROPERTIES TIMEOUT 30)

add_executable(test_unregister_reentry tests/test_unregister_reentry.c) # unregister from the engine's own threads refuses, not hangs
target_include_directories(test_unregister_reentry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_unregister_reentry PRIVATE gptps)
add_test(NAME unregister_reentry COMMAND test_unregister_reentry)
set_tests_properties(unregister_reentry PROPERTIES TIMEOUT 30)

add_executable(test_step tests/test_step.c) # MANUAL single-threaded pump (gptps_step)
target_include_directories(test_step
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_step PRIVATE gptps)
add_test(NAME step COMMAND test_step)
set_tests_properties(step PROPERTIES TIMEOUT 30)

add_executable(test_alloc tests/test_alloc.c) # process-wide allocator hook
target_include_directories(test_alloc
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_alloc PRIVATE gptps)
add_test(NAME alloc COMMAND test_alloc)
set_tests_properties(alloc PROPERTIES TIMEOUT 30)

# every allocation fails in turn, and the engine copes (the add-ons it loads are
# defined below; a cross build runs it without them, as it runs no dlopen test). The
# s390x job runs it under QEMU: it forks nothing, and there loads nothing; its
# two-thread race checks what holds however far the other thread got; and under
# valgrind, which serialises its threads, it took 22 s of its 120.
add_executable(test_oom tests/test_oom.c)
target_include_directories(test_oom PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_oom PRIVATE gptps)
if(TARGET gptps_durable_queue)
    target_link_libraries(test_oom PRIVATE gptps_durable_queue)
    target_compile_definitions(test_oom PRIVATE OOM_WITH_DQ=1)
endif()
if(NOT CMAKE_CROSSCOMPILING)
    target_compile_definitions(test_oom PRIVATE
        ADDON_DEMO_PATH="$<TARGET_FILE:addon_demo>"
        ADDON_NS_PATH="$<TARGET_FILE:addon_ns>")
    add_dependencies(test_oom addon_demo addon_ns)
endif()
add_test(NAME oom COMMAND test_oom)
set_tests_properties(oom PROPERTIES TIMEOUT 120)

# add-on shared libraries (compiled against the frozen header; no core link)
add_library(addon_demo MODULE tests/addon_demo.c)
target_include_directories(addon_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_demo PROPERTIES PREFIX "")
add_library(addon_bad MODULE tests/addon_bad.c)
target_include_directories(addon_bad PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_bad PROPERTIES PREFIX "")
# A plugin whose task LOOPS, so cancellation has to cross the host table to stop it.
# addon_demo returns immediately, which is why the missing is_cancelled routine went
# unnoticed until ABI 2.1 - this is the regression guard for that.
add_library(addon_cancel MODULE tests/addon_cancel.c)
target_include_directories(addon_cancel PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_cancel PROPERTIES PREFIX "")
# ABI 2.1 identity: a well-behaved namespaced plug-in, and one that violates its own
# namespace (which must fail the load AND unwind what it already registered).
add_library(addon_ns MODULE tests/addon_ns.c)
target_include_directories(addon_ns PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_ns PROPERTIES PREFIX "")
add_library(addon_ns_bad MODULE tests/addon_ns_bad.c)
target_include_directories(addon_ns_bad PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_ns_bad PROPERTIES PREFIX "")
# Add-ons for test_config_strict: one that submits work as it loads, inside
# gptps_open; one whose setup fails after it registered a watcher and a setting
# (namespaced, and not); one whose setup waits for the host.
add_library(addon_submit MODULE tests/addon_submit.c)
target_include_directories(addon_submit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_submit PROPERTIES PREFIX "")
add_library(addon_failwatch MODULE tests/addon_failwatch.c)
target_include_directories(addon_failwatch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_failwatch PROPERTIES PREFIX "")
add_library(addon_failwatch_plain MODULE tests/addon_failwatch.c)
target_include_directories(addon_failwatch_plain PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(addon_failwatch_plain PRIVATE FW_PLAIN=1)
set_target_properties(addon_failwatch_plain PROPERTIES PREFIX "")
add_library(addon_waiter MODULE tests/addon_waiter.c)
target_include_directories(addon_waiter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_waiter PROPERTIES PREFIX "")

# the config file: strict checks, deferred keys, gptps_config_check, reload, and
# gptps_settings_save editing a file in place
add_executable(test_config_strict tests/test_config_strict.c)
target_include_directories(test_config_strict PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_config_strict PRIVATE gptps)
add_dependencies(test_config_strict addon_ns addon_submit addon_failwatch addon_failwatch_plain addon_waiter)
target_compile_definitions(test_config_strict PRIVATE
    ADDON_NS_PATH="$<TARGET_FILE:addon_ns>"
    ADDON_SUBMIT_PATH="$<TARGET_FILE:addon_submit>"
    ADDON_FAILWATCH_PATH="$<TARGET_FILE:addon_failwatch>"
    ADDON_FAILWATCH_PLAIN_PATH="$<TARGET_FILE:addon_failwatch_plain>"
    ADDON_WAITER_PATH="$<TARGET_FILE:addon_waiter>")
add_test(NAME config_strict COMMAND test_config_strict)
set_tests_properties(config_strict PROPERTIES TIMEOUT 60)

# A settings file's outcome does not hang on the order of its keys (ABI 2.10): host
# settings checked against each other, at definition (gptps_settings_hold) and at
# reloads, and a binary plug-in whose accessors ask settings_provisional.
add_library(addon_order MODULE tests/addon_order.c)
target_include_directories(addon_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_order PROPERTIES PREFIX "")
add_executable(test_settings_order tests/test_settings_order.c)
target_include_directories(test_settings_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_settings_order PRIVATE gptps)
add_dependencies(test_settings_order addon_order)
target_compile_definitions(test_settings_order PRIVATE ADDON_ORDER_PATH="$<TARGET_FILE:addon_order>")
add_test(NAME settings_order COMMAND test_settings_order)
set_tests_properties(settings_order PROPERTIES TIMEOUT 60)

# The SAME policy as addons/gpu_quota.c, shipped as a binary plug-in. Built as a
# MODULE precisely because that is its tier: the host never calls into it.
add_library(gpu_quota_plugin MODULE addons/gptps_gpu_quota_plugin.c)
target_include_directories(gpu_quota_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(gpu_quota_plugin PROPERTIES PREFIX "")

add_executable(test_plugin_tier tests/test_plugin_tier.c)
target_include_directories(test_plugin_tier PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_plugin_tier PRIVATE gptps)
target_compile_definitions(test_plugin_tier PRIVATE
    ADDON_GPUQ_PATH="$<TARGET_FILE:gpu_quota_plugin>")
add_dependencies(test_plugin_tier gpu_quota_plugin)
add_test(NAME plugin_tier COMMAND test_plugin_tier)
set_tests_properties(plugin_tier PROPERTIES TIMEOUT 30)

# --- plug-in conformance harness: the fixtures it must accept and reject ----
# (the harness itself is built above, outside this block - it ships to bin/)
if(NOT GPTPS_BUILD_CONFORMANCE)
    message(FATAL_ERROR
        "GPTPS_BUILD_TESTS needs GPTPS_BUILD_CONFORMANCE=ON: the conformance tests "
        "run the harness against fixture plug-ins.")
endif()

# A plug-in that calls a v1.4 routine while declaring a v1.0 floor. It exists so the
# harness has something it MUST reject: a conformance harness that cannot fail
# certifies nothing.
add_library(addon_greedy MODULE tests/addon_greedy.c)
target_include_directories(addon_greedy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_greedy PROPERTIES PREFIX "")

# setup() is impeccable, run() reads past the table - the likelier real mistake, and
# the one the harness missed entirely until it started executing tasks per rung.
add_library(addon_greedy_run MODULE tests/addon_greedy_run.c)
target_include_directories(addon_greedy_run PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_greedy_run PROPERTIES PREFIX "")

add_test(NAME conformance_demo COMMAND gptps_conformance $<TARGET_FILE:addon_demo>)
add_test(NAME conformance_greedy_run COMMAND gptps_conformance $<TARGET_FILE:addon_greedy_run>)
add_test(NAME conformance_bad  COMMAND gptps_conformance $<TARGET_FILE:addon_bad>)
add_test(NAME conformance_greedy COMMAND gptps_conformance $<TARGET_FILE:addon_greedy>)
set_tests_properties(conformance_demo PROPERTIES TIMEOUT 60)
# addon_bad has the wrong magic; addon_greedy reads past its declared floor. Both MUST
# be rejected - so if the harness ever goes soft, these turn red rather than green.
set_tests_properties(conformance_bad conformance_greedy conformance_greedy_run
                     PROPERTIES WILL_FAIL TRUE TIMEOUT 60)
add_dependencies(gptps_conformance addon_demo addon_bad addon_greedy addon_greedy_run)

add_executable(test_addon_ns tests/test_addon_ns.c)
target_include_directories(test_addon_ns PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_addon_ns PRIVATE gptps)
target_compile_definitions(test_addon_ns PRIVATE
    ADDON_NS_PATH="$<TARGET_FILE:addon_ns>"
    ADDON_NS_BAD_PATH="$<TARGET_FILE:addon_ns_bad>"
    ADDON_DEMO_PATH="$<TARGET_FILE:addon_demo>"
)
add_dependencies(test_addon_ns addon_ns addon_ns_bad addon_demo)
add_test(NAME addon_ns COMMAND test_addon_ns)
set_tests_properties(addon_ns PROPERTIES TIMEOUT 30)

add_executable(test_addon tests/test_addon.c)
target_include_directories(test_addon
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_addon PRIVATE gptps)
# Registers 20 task types and THEN fails, so the unwind is exercised past the
# 16-name buffer it used to be limited to.
add_library(addon_unwind MODULE tests/addon_unwind.c)
target_include_directories(addon_unwind PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_unwind PROPERTIES PREFIX "")
# Emits an event from setup(), teardown() and its exported addon_emit_now(), all on
# the host's thread.
add_library(addon_emit MODULE tests/addon_emit.c)
target_include_directories(addon_emit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_emit PROPERTIES PREFIX "")

target_compile_definitions(test_addon PRIVATE
    ADDON_DEMO_PATH="$<TARGET_FILE:addon_demo>"
    ADDON_BAD_PATH="$<TARGET_FILE:addon_bad>"
    ADDON_CANCEL_PATH="$<TARGET_FILE:addon_cancel>"
    ADDON_UNWIND_PATH="$<TARGET_FILE:addon_unwind>"
    ADDON_EMIT_PATH="$<TARGET_FILE:addon_emit>"
)
add_dependencies(test_addon addon_demo addon_bad addon_cancel addon_unwind addon_emit)
add_test(NAME addon COMMAND test_addon)
set_tests_properties(addon PROPERTIES TIMEOUT 30)

add_dependencies(test_toml addon_demo) # test_toml writes the addon path into its config file

if(UNIX)
    # an engine inherited across fork() must refuse on every entry point (POSIX only)
    add_executable(test_fork tests/test_fork.c)
    target_include_directories(test_fork
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_fork PRIVATE gptps)
    add_test(NAME fork COMMAND test_fork)
    set_tests_properties(fork PROPERTIES TIMEOUT 30)

    # gptps_ctx_handle / gptps_ctx_tag in a forked OOP child and through the host table
    add_library(addon_tag MODULE tests/addon_tag.c)
    target_include_directories(addon_tag PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(addon_tag PROPERTIES PREFIX "")
    add_executable(test_tag_proc tests/test_tag_proc.c)
    target_include_directories(test_tag_proc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_tag_proc PRIVATE gptps)
    target_compile_definitions(test_tag_proc PRIVATE ADDON_TAG_PATH="$<TARGET_FILE:addon_tag>")
    add_dependencies(test_tag_proc addon_tag)
    add_test(NAME tag_proc COMMAND test_tag_proc)
    set_tests_properties(tag_proc PROPERTIES TIMEOUT 60)
    add_test(NAME conformance_tag COMMAND gptps_conformance $<TARGET_FILE:addon_tag>)
    set_tests_properties(conformance_tag PROPERTIES TIMEOUT 60)

    add_executable(test_oop tests/test_oop.c)
    target_include_directories(test_oop
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_oop PRIVATE gptps)
    add_test(NAME oop COMMAND test_oop)
    set_tests_properties(oop PROPERTIES TIMEOUT 30)

    add_executable(test_caps tests/test_caps.c)     # CPU / I/O caps where nothing can hold them: warned once
    target_include_directories(test_caps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_caps PRIVATE gptps)
    add_test(NAME caps COMMAND test_caps)
    set_tests_properties(caps PROPERTIES TIMEOUT 30)

    if(TARGET gptps_adapt)
    add_executable(test_adapt tests/test_adapt.c)   # declarations from measured peaks (OOP jobs)
    target_include_directories(test_adapt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_adapt PRIVATE gptps_adapt)
    add_test(NAME adapt COMMAND test_adapt)
    set_tests_properties(adapt PROPERTIES TIMEOUT 60)
    endif()

    add_executable(test_result tests/test_result.c) # exercises the OOP executor too
    target_include_directories(test_result
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_result PRIVATE gptps)
    add_test(NAME result COMMAND test_result)
    set_tests_properties(result PROPERTIES TIMEOUT 30)

    add_executable(test_program tests/test_program.c) # external-program executor
    target_include_directories(test_program
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_program PRIVATE gptps)
    add_test(NAME program COMMAND test_program)
    set_tests_properties(program PROPERTIES TIMEOUT 30)

    # ABI 2.12: preempting process jobs (GPTPS_CANCEL_REQUEUE), and snooze / external
    # completion refused in an OOP child
    add_executable(test_preempt_proc tests/test_preempt_proc.c)
    target_include_directories(test_preempt_proc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_preempt_proc PRIVATE gptps)
    add_test(NAME preempt_proc COMMAND test_preempt_proc)
    set_tests_properties(preempt_proc PROPERTIES TIMEOUT 60)

    add_executable(test_cgroup tests/test_cgroup.c) # cgroup v2 memory enforcement (self-skips w/o delegation)
    target_include_directories(test_cgroup
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(test_cgroup PRIVATE gptps)
    add_test(NAME cgroup COMMAND test_cgroup)
    set_tests_properties(cgroup PROPERTIES TIMEOUT 30)

    if(TARGET gptps_xport)
    add_executable(test_xport tests/test_xport.c) # scale-out: worker-process transport (fork+socketpair)
    target_include_directories(test_xport PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_xport PRIVATE gptps_xport)
    add_test(NAME xport COMMAND test_xport)
    set_tests_properties(xport PROPERTIES TIMEOUT 30)
    add_executable(test_xport_engine tests/test_xport_engine.c) # scale-out, ENGINE MODE: an engine per worker process
    target_include_directories(test_xport_engine PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_xport_engine PRIVATE gptps_xport)
    add_test(NAME xport_engine COMMAND test_xport_engine)
    set_tests_properties(xport_engine PROPERTIES TIMEOUT 60)
    add_executable(test_xport_opts tests/test_xport_opts.c)   # submit options cross the link to the worker's engine
    target_include_directories(test_xport_opts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_xport_opts PRIVATE gptps_xport)
    add_test(NAME xport_opts COMMAND test_xport_opts)
    set_tests_properties(xport_opts PROPERTIES TIMEOUT 30)
    add_executable(test_xport_respawn tests/test_xport_respawn.c) # opt-in respawn of crashed workers
    target_include_directories(test_xport_respawn PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_xport_respawn PRIVATE gptps_xport)
    add_test(NAME xport_respawn COMMAND test_xport_respawn)
    set_tests_properties(xport_respawn PROPERTIES TIMEOUT 60)
    if(TARGET gptps_stats)
    add_executable(test_xport_measure tests/test_xport_measure.c) # measurements carried back from worker processes
    target_include_directories(test_xport_measure PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_xport_measure PRIVATE gptps_xport gptps_stats)
    target_compile_definitions(test_xport_measure PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
    add_dependencies(test_xport_measure prog_helper)
    add_test(NAME xport_measure COMMAND test_xport_measure)
    set_tests_properties(xport_measure PROPERTIES TIMEOUT 60)
    endif()
    endif()

    add_executable(test_stress tests/test_stress.c) # concurrent-producer submit stress (off-lock copy under contention)
    target_include_directories(test_stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_stress PRIVATE gptps)
    add_test(NAME stress COMMAND test_stress)
    set_tests_properties(stress PROPERTIES TIMEOUT 60)

    if(TARGET gptps_pool AND TARGET gptps_await)
    add_executable(gptps_bench_pool examples/bench_pool.c) # empirical scale-up proof (throughput vs shards)
    target_include_directories(gptps_bench_pool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(gptps_bench_pool PRIVATE gptps_pool gptps_await)
    add_test(NAME gptps_bench_pool COMMAND gptps_bench_pool)   # runs the CI-quick default; prints the scaling table
    set_tests_properties(gptps_bench_pool PROPERTIES TIMEOUT 60)
    endif()

    if(TARGET gptps_balance AND TARGET gptps_await)
    add_executable(gptps_bench_balance examples/bench_balance.c) # round-robin vs late binding on a heavy-tailed workload
    target_include_directories(gptps_bench_balance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(gptps_bench_balance PRIVATE gptps_balance gptps_await)
    add_test(NAME gptps_bench_balance COMMAND gptps_bench_balance)   # CI-quick default; prints both makespans
    set_tests_properties(gptps_bench_balance PROPERTIES TIMEOUT 120)
    endif()
endif()

# Portable add-on tests (all platforms): the add-on sources are portable
# (addon_compat shim); any fork-based PHASE inside a test is guarded for Windows.
if(TARGET gptps_gpu_quota)
add_executable(test_gpu_quota tests/test_gpu_quota.c)  # constraint + observer
target_include_directories(test_gpu_quota PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_gpu_quota PRIVATE gptps_gpu_quota)
add_test(NAME gpu_quota COMMAND test_gpu_quota)
set_tests_properties(gpu_quota PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_durable_queue)
add_executable(test_durable tests/test_durable.c) # journal happy-path everywhere; recovery forks on POSIX
target_include_directories(test_durable PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable PRIVATE gptps_durable_queue)
add_test(NAME durable COMMAND test_durable)
set_tests_properties(durable PROPERTIES TIMEOUT 30)
add_executable(test_durable_opts tests/test_durable_opts.c) # submit options survive a restart (no fork: portable)
target_include_directories(test_durable_opts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_opts PRIVATE gptps_durable_queue)
add_test(NAME durable_opts COMMAND test_durable_opts)
set_tests_properties(durable_opts PROPERTIES TIMEOUT 30)
# compiles the add-on in with realloc redirected, so it links the core only
add_executable(test_durable_oom tests/test_durable_oom.c)
target_include_directories(test_durable_oom PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_oom PRIVATE gptps)
add_test(NAME durable_oom COMMAND test_durable_oom)
set_tests_properties(durable_oom PROPERTIES TIMEOUT 30)
# 64-bit journal offsets: the helpers on a sparse 5 GiB file, and the group commit when
# an offset cannot be read (the add-on compiled in, its offset reads redirected)
add_executable(test_durable_offset tests/test_durable_offset.c)
target_include_directories(test_durable_offset PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_offset PRIVATE gptps)
add_test(NAME durable_offset COMMAND test_durable_offset)
set_tests_properties(durable_offset PROPERTIES TIMEOUT 30)
# Closed records free their buffers and are squeezed out of memory; the observer's
# markers allocate nothing; the tracked journal end matches the file (the add-on
# compiled in, its allocator counted)
add_executable(test_durable_mem tests/test_durable_mem.c)
target_include_directories(test_durable_mem PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_mem PRIVATE gptps)
add_test(NAME durable_mem COMMAND test_durable_mem)
set_tests_properties(durable_mem PROPERTIES TIMEOUT 30)
# Crashed at every I/O call it makes, and recovered after each: compiles the add-on in
# with its file calls wrapped (GNU ld's --wrap, so Linux only) and forks a child per run.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
add_executable(test_durable_crash tests/test_durable_crash.c)
target_include_directories(test_durable_crash PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_crash PRIVATE gptps)
target_link_options(test_durable_crash PRIVATE
    "LINKER:--wrap=fopen,--wrap=fread,--wrap=fwrite,--wrap=fflush,--wrap=fclose"
    "LINKER:--wrap=fsync,--wrap=ftruncate,--wrap=rename,--wrap=remove")
add_test(NAME durable_crash COMMAND test_durable_crash)
# A sanitized run takes 60-80 s; each child is stopped after 20 s by SIGALRM, so a hang
# is reported as a verdict - this limit only has to outlast a slow runner.
set_tests_properties(durable_crash PROPERTIES TIMEOUT 300)
endif()
# Complexity gate, like admission_perf: draining a recovered backlog stays LINEAR in
# its size (the observer's lookup used to walk every record, per event).
add_executable(test_durable_perf tests/test_durable_perf.c)
target_include_directories(test_durable_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_durable_perf PRIVATE gptps_durable_queue)
add_test(NAME durable_perf COMMAND test_durable_perf)
set_tests_properties(durable_perf PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_orch)
add_executable(test_orch tests/test_orch.c)           # run-after / fan-in orchestration built on the public seams
target_include_directories(test_orch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_orch PRIVATE gptps_orch)
add_test(NAME orch COMMAND test_orch)
# a submitted gate is freed (the add-on compiled in, so its gate table can be read)
add_executable(test_orch_gc tests/test_orch_gc.c)
target_include_directories(test_orch_gc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_orch_gc PRIVATE gptps)
add_test(NAME orch_gc COMMAND test_orch_gc)
set_tests_properties(orch orch_gc PROPERTIES TIMEOUT 30)
# graphs: gate ids as deps, trigger rules, data passing, propagation, cancel (MANUAL)
add_executable(test_orch_dag tests/test_orch_dag.c)
target_include_directories(test_orch_dag PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_orch_dag PRIVATE gptps_orch)
add_test(NAME orch_dag COMMAND test_orch_dag)
# complexity gate: a terminal event costs O(1 + gates it touches), not O(gates held)
add_executable(test_orch_perf tests/test_orch_perf.c)
target_include_directories(test_orch_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_orch_perf PRIVATE gptps)
add_test(NAME orch_perf COMMAND test_orch_perf)
set_tests_properties(orch_dag PROPERTIES TIMEOUT 30)
set_tests_properties(orch_perf PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_remote)
add_executable(test_remote_codec tests/test_remote_codec.c)          # the wire protocol, before any socket exists
target_include_directories(test_remote_codec PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_remote_codec PRIVATE gptps_remote)
add_test(NAME remote_codec COMMAND test_remote_codec)
set_tests_properties(remote_codec PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_keyed)
add_executable(test_keyed tests/test_keyed.c)          # per-key limits and strands (MANUAL + THREADED)
target_include_directories(test_keyed PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_keyed PRIVATE gptps_keyed)
add_test(NAME keyed COMMAND test_keyed)
set_tests_properties(keyed PROPERTIES TIMEOUT 60)
endif()
if(TARGET gptps_retry)
add_executable(test_retry_addon tests/test_retry_addon.c)   # retry rules by exit code (POSIX + Windows)
target_include_directories(test_retry_addon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_retry_addon PRIVATE gptps_retry)
target_compile_definitions(test_retry_addon PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_retry_addon prog_helper)
add_test(NAME retry_addon COMMAND test_retry_addon)
set_tests_properties(retry_addon PROPERTIES TIMEOUT 60)
add_executable(test_retry_forget tests/test_retry_forget.c)   # its bound, never silent (includes the source)
target_include_directories(test_retry_forget PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_retry_forget PRIVATE gptps)
add_test(NAME retry_forget COMMAND test_retry_forget)
set_tests_properties(retry_forget PROPERTIES TIMEOUT 60)
add_executable(test_retry_backoff tests/test_retry_backoff.c)   # status/attempt rules, backoff, jitter, hash (includes the source)
target_include_directories(test_retry_backoff PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_retry_backoff PRIVATE gptps)
add_test(NAME retry_backoff COMMAND test_retry_backoff)
set_tests_properties(retry_backoff PROPERTIES TIMEOUT 60)
add_executable(test_retry_perf tests/test_retry_perf.c)   # complexity gate: verdict lookup O(1) in pending verdicts
target_include_directories(test_retry_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_retry_perf PRIVATE gptps)
add_test(NAME retry_perf COMMAND test_retry_perf)
set_tests_properties(retry_perf PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_ratelimit)
add_executable(test_ratelimit tests/test_ratelimit.c)   # token buckets in an engine: MANUAL, THREADED, settings
target_include_directories(test_ratelimit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_ratelimit PRIVATE gptps_ratelimit)
add_test(NAME ratelimit COMMAND test_ratelimit)
set_tests_properties(ratelimit PROPERTIES TIMEOUT 60)
add_executable(test_ratelimit_unit tests/test_ratelimit_unit.c)   # its arithmetic on a hand-set clock (includes the source)
target_include_directories(test_ratelimit_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_ratelimit_unit PRIVATE gptps)
add_test(NAME ratelimit_unit COMMAND test_ratelimit_unit)
set_tests_properties(ratelimit_unit PROPERTIES TIMEOUT 60)
endif()

if(TARGET gptps_sched)
add_executable(test_sched_perf tests/test_sched_perf.c)     # complexity gate: linear drain with a scheduler installed
target_include_directories(test_sched_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_sched_perf PRIVATE gptps_sched)
add_test(NAME sched_perf COMMAND test_sched_perf)
set_tests_properties(sched_perf PROPERTIES TIMEOUT 300)
add_executable(test_sched_addon tests/test_sched_addon.c)   # EDF / aging / fair share / shed late
target_include_directories(test_sched_addon PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_sched_addon PRIVATE gptps_sched)
add_test(NAME sched_addon COMMAND test_sched_addon)
set_tests_properties(sched_addon PROPERTIES TIMEOUT 30)
add_executable(test_sched_fair_unit tests/test_sched_fair_unit.c)   # fair share out of memory / at max_tenants (includes the source)
target_include_directories(test_sched_fair_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_sched_fair_unit PRIVATE gptps)
add_test(NAME sched_fair_unit COMMAND test_sched_fair_unit)
set_tests_properties(sched_fair_unit PROPERTIES TIMEOUT 30)
add_executable(test_sched_tenant_perf tests/test_sched_tenant_perf.c)   # complexity gate: a full tenant table is O(1) per lookup
target_include_directories(test_sched_tenant_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_sched_tenant_perf PRIVATE gptps)
add_test(NAME sched_tenant_perf COMMAND test_sched_tenant_perf)
set_tests_properties(sched_tenant_perf PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_await)
add_executable(test_await tests/test_await.c)       # blocking wait(handle) on the observer seam
target_include_directories(test_await PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_await PRIVATE gptps_await)
add_test(NAME await COMMAND test_await)
set_tests_properties(await PROPERTIES TIMEOUT 30)
if(UNIX)   # pthreads in the test itself
add_executable(test_await_unit tests/test_await_unit.c)   # one wake-up per answer, not one per waiter (includes the source)
target_include_directories(test_await_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_await_unit PRIVATE gptps Threads::Threads)
add_test(NAME await_unit COMMAND test_await_unit)
set_tests_properties(await_unit PROPERTIES TIMEOUT 60)
endif()
endif()
if(TARGET gptps_ledger)
add_executable(test_ledger tests/test_ledger.c)     # bounded handle -> state table on the observer seam
target_include_directories(test_ledger PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_ledger PRIVATE gptps_ledger)
add_test(NAME ledger COMMAND test_ledger)
set_tests_properties(ledger PROPERTIES TIMEOUT 60)
endif()
if(TARGET gptps_watchdog)
add_executable(test_watchdog tests/test_watchdog.c) # heartbeat watchdog: stale runs cancelled / requeued
target_include_directories(test_watchdog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_watchdog PRIVATE gptps_watchdog)
add_test(NAME watchdog COMMAND test_watchdog)
set_tests_properties(watchdog PROPERTIES TIMEOUT 60)
endif()

if(TARGET gptps_failsafe)
add_executable(test_failsafe tests/test_failsafe.c) # hardware watchdog kicks and the safe state; compiles the add-on in
target_include_directories(test_failsafe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_failsafe PRIVATE gptps)
add_test(NAME failsafe COMMAND test_failsafe)
set_tests_properties(failsafe PROPERTIES TIMEOUT 60)
endif()

# gptps_timer: interval and cron schedules. timer is deterministic (MANUAL engine, the
# timer's injectable clocks); timer_perf is its complexity gate (an idle tick is O(1)
# in the number of schedules); timer_threaded drives it with its own thread on the
# real clock.
if(TARGET gptps_timer)
add_executable(test_timer tests/test_timer.c)
target_include_directories(test_timer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_timer PRIVATE gptps_timer)
add_test(NAME timer COMMAND test_timer)
add_test(NAME timer_perf COMMAND test_timer --perf)
add_executable(test_timer_threaded tests/test_timer_threaded.c)
target_include_directories(test_timer_threaded PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_timer_threaded PRIVATE gptps_timer)
add_test(NAME timer_threaded COMMAND test_timer_threaded)
set_tests_properties(timer timer_perf timer_threaded PROPERTIES TIMEOUT 60)
add_executable(fuzz_replay_cron tests/fuzz/fuzz_cron.c tests/fuzz/replay.c)
target_include_directories(fuzz_replay_cron PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(fuzz_replay_cron PRIVATE gptps_timer)
add_test(NAME fuzz_corpus_cron COMMAND fuzz_replay_cron ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/cron)
set_tests_properties(fuzz_corpus_cron PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_dedup)
add_executable(test_dedup tests/test_dedup.c)       # coalescing submit by key; recent window
target_include_directories(test_dedup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_dedup PRIVATE gptps_dedup)
add_test(NAME dedup COMMAND test_dedup)
set_tests_properties(dedup PROPERTIES TIMEOUT 60)
endif()

if(TARGET gptps_wasm_exec)
add_executable(test_wasm tests/test_wasm.c)            # module-as-task; OOP case POSIX-only
target_include_directories(test_wasm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_wasm PRIVATE gptps_wasm_exec)
add_test(NAME wasm COMMAND test_wasm)
set_tests_properties(wasm PROPERTIES TIMEOUT 30)
endif()

add_executable(test_sched_seam tests/test_sched_seam.c)                   # pluggable scheduler seam: swap the admission order
target_include_directories(test_sched_seam PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_sched_seam PRIVATE gptps)
add_test(NAME sched_seam COMMAND test_sched_seam)
set_tests_properties(sched_seam PROPERTIES TIMEOUT 30)

if(TARGET gptps_pool)
add_executable(test_pool tests/test_pool.c)           # N-shard router: scale-up by composition
target_include_directories(test_pool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_pool PRIVATE gptps_pool)
add_test(NAME pool COMMAND test_pool)
set_tests_properties(pool PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_stats)
add_executable(test_stats_order tests/test_stats_order.c) # stats vs every order one handle's events can arrive in (compiles the add-on in)
target_include_directories(test_stats_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_stats_order PRIVATE gptps)
add_test(NAME stats_order COMMAND test_stats_order)
set_tests_properties(stats_order PROPERTIES TIMEOUT 30)
# 1.12 hardening: the switch, hashed rows + '(other)', bounded orphans, no allocation on
# the event path, struct_size, the bulk snapshot, counted OOM (compiles the add-on in,
# its allocator, lock and strcmp interposed)
add_executable(test_stats_unit tests/test_stats_unit.c)
target_include_directories(test_stats_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_stats_unit PRIVATE gptps)
add_test(NAME stats_unit COMMAND test_stats_unit)
set_tests_properties(stats_unit PROPERTIES TIMEOUT 60)
endif()

# gptps_stats' latency histograms, percentiles and oldest wait (ABI 2.12): the add-on
# compiled in, its clock set by hand, so every figure is deterministic. MANUAL engine only.
if(TARGET gptps_stats)
add_executable(test_stats_hist tests/test_stats_hist.c)
target_include_directories(test_stats_hist PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_stats_hist PRIVATE gptps)
add_test(NAME stats_hist COMMAND test_stats_hist)
set_tests_properties(stats_hist PROPERTIES TIMEOUT 60)
endif()

# gptps_statslog (1.15): statistics history on disk - the add-on compiled in, with its
# clocks, local time, allocator and fwrite driven by the test; files under the build dir.
if(TARGET gptps_statslog)
add_executable(test_statslog tests/test_statslog.c)
target_include_directories(test_statslog PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_statslog PRIVATE gptps_stats)
target_compile_definitions(test_statslog PRIVATE STATSLOG_TMP="${CMAKE_CURRENT_BINARY_DIR}")
if(NOT WIN32)
    target_link_libraries(test_statslog PRIVATE Threads::Threads)
endif()
add_test(NAME statslog COMMAND test_statslog)
set_tests_properties(statslog PROPERTIES TIMEOUT 120)
endif()

if(TARGET gptps_stats AND TARGET gptps_pool)
add_executable(test_stats tests/test_stats.c)         # observer-seam counters; merged across pool shards
target_include_directories(test_stats PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_stats PRIVATE gptps_stats gptps_pool)
add_test(NAME stats COMMAND test_stats)
set_tests_properties(stats PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_stats)
add_executable(test_retry_order tests/test_retry_order.c)
target_link_libraries(test_retry_order PRIVATE gptps_stats)
add_test(NAME retry_order COMMAND test_retry_order)
set_tests_properties(retry_order PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_balance AND TARGET gptps_orch)
add_executable(test_route_opts tests/test_route_opts.c) # submit options through pool, orch and balance
target_include_directories(test_route_opts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_route_opts PRIVATE gptps_balance gptps_orch)
add_test(NAME route_opts COMMAND test_route_opts)
set_tests_properties(route_opts PROPERTIES TIMEOUT 30)
endif()

if(TARGET gptps_balance AND TARGET gptps_stats)
add_executable(test_balance tests/test_balance.c)     # late-binding router above pool; distribution checked with stats
target_include_directories(test_balance PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_balance PRIVATE gptps_balance gptps_stats)
add_test(NAME balance COMMAND test_balance)
set_tests_properties(balance PROPERTIES TIMEOUT 60)
add_executable(test_balance_unit tests/test_balance_unit.c)   # the router heap: cancel removes, tables shrink (includes the source)
target_include_directories(test_balance_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_balance_unit PRIVATE gptps_pool)
add_test(NAME balance_unit COMMAND test_balance_unit)
set_tests_properties(balance_unit PROPERTIES TIMEOUT 60)
endif()

if(TARGET gptps_durable_queue)
add_executable(test_fuzz tests/test_fuzz.c)        # TOML + journal parser robustness
target_include_directories(test_fuzz PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_fuzz PRIVATE gptps_durable_queue)
add_test(NAME fuzz COMMAND test_fuzz)
set_tests_properties(fuzz PROPERTIES TIMEOUT 60)
endif()

# The coverage-guided harnesses (tests/fuzz, built to fuzz with GPTPS_FUZZ below),
# replaying the corpus kept in tests/fuzz/corpus: inputs the fuzzers kept because
# they reached new code, and reproducers of the bugs fuzzing found (regress-*) - each
# fails without its fix but the stray marker, whose bug only tests/test_durable.c
# reaches. No fuzzing here, and every platform runs it, so a fixed bug stays fixed.
# The three that read config files replay each other's inputs too, and need only the
# core.
set(_fz_corpus ${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus)
foreach(_fz toml config save)
    add_executable(fuzz_replay_${_fz} tests/fuzz/fuzz_${_fz}.c tests/fuzz/replay.c)
    target_include_directories(fuzz_replay_${_fz} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                               ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(fuzz_replay_${_fz} PRIVATE gptps)
endforeach()
add_test(NAME fuzz_corpus_toml    COMMAND fuzz_replay_toml    ${_fz_corpus}/toml ${_fz_corpus}/config ${_fz_corpus}/save)
add_test(NAME fuzz_corpus_config  COMMAND fuzz_replay_config  ${_fz_corpus}/config ${_fz_corpus}/toml ${_fz_corpus}/save)
add_test(NAME fuzz_corpus_save    COMMAND fuzz_replay_save    ${_fz_corpus}/save ${_fz_corpus}/toml ${_fz_corpus}/config)
set_tests_properties(fuzz_corpus_toml fuzz_corpus_config fuzz_corpus_save PROPERTIES TIMEOUT 120)
if(TARGET gptps_durable_queue)
add_executable(fuzz_replay_journal tests/fuzz/fuzz_journal.c tests/fuzz/replay.c)
target_include_directories(fuzz_replay_journal PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                           ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(fuzz_replay_journal PRIVATE gptps_durable_queue)
add_test(NAME fuzz_corpus_journal COMMAND fuzz_replay_journal ${_fz_corpus}/journal)
set_tests_properties(fuzz_corpus_journal PROPERTIES TIMEOUT 120)
endif()

# --- cross-platform external-program executor test (POSIX + Windows) -------
add_executable(prog_helper tests/prog_helper.c)         # tiny portable test binary
if(WIN32)
    target_link_libraries(prog_helper PRIVATE shell32)   # CommandLineToArgvW ("arg" mode)
endif()
add_executable(test_program_helper tests/test_program_helper.c)
target_include_directories(test_program_helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_program_helper PRIVATE gptps)
target_compile_definitions(test_program_helper PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_program_helper prog_helper)
add_test(NAME program_helper COMMAND test_program_helper)
set_tests_properties(program_helper PROPERTIES TIMEOUT 30)
# How a program is started and how it ended (ABI 2.7): work_dir, env, UTF-8 argv,
# exit.code / exit.signal - on POSIX and on Windows (CreateProcessW).
add_executable(test_program_launch tests/test_program_launch.c)
target_include_directories(test_program_launch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_program_launch PRIVATE gptps)
target_compile_definitions(test_program_launch PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_program_launch prog_helper)
add_test(NAME program_launch COMMAND test_program_launch)
set_tests_properties(program_launch PROPERTIES TIMEOUT 30)
# How a job is stopped (grace on timeout / cancel / shutdown, the whole job, noisy
# clean-ups, with and without a console on Windows), dead letters' measurements, and
# GPTPS_TASK_DIE_WITH_HOST (ABI 2.7 / 2.8).
add_executable(test_program_stop tests/test_program_stop.c)
target_include_directories(test_program_stop PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_program_stop PRIVATE gptps)
target_compile_definitions(test_program_stop PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_program_stop prog_helper)
add_test(NAME program_stop COMMAND test_program_stop)
set_tests_properties(program_stop PROPERTIES TIMEOUT 120)

# The core's fixes before 1.10.0: the starvation guard beside services, MANUAL
# deadlines, TIMEOUT_MS on PROGRAM jobs, a dead letter's own stderr tail, every
# per-task key from the file, distinct task flags, clone of an older def, the host
# table's 2.8 routines, and why an add-on did not load.
add_library(addon_hostapi MODULE tests/addon_hostapi.c)
target_include_directories(addon_hostapi PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(addon_hostapi PROPERTIES PREFIX "")
add_executable(test_shutdown_dl tests/test_shutdown_dl.c)
target_include_directories(test_shutdown_dl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_shutdown_dl PRIVATE gptps)
add_test(NAME shutdown_dl COMMAND test_shutdown_dl)
set_tests_properties(shutdown_dl PROPERTIES TIMEOUT 60)

# A pilot user's night-window harnesses (nightops00dev, MIT; Fikoko/GPTPS#12), folded
# in as regression tests - see tests/pilot/README.md. The helpers are the ERP's batch
# executables; each test finds them by the absolute path CMake passes, and the licence
# marker lives in a directory of the test's own (PILOT_WORK_DIR), so parallel ctest
# runs never share it. pilot_pass3 is Windows-only (Ctrl+Break, CreateThread). The
# helpers are the JOBS, run under RLIMIT_AS (their declared 64 MB), which a
# sanitizer's shadow-memory reservation never fits: built without one, as fake_infer.
add_executable(pilot_erp_job tests/pilot/erp_job.c)
add_executable(pilot_erp_redrive_job tests/pilot/erp_redrive_job.c)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    foreach(_pilot_helper pilot_erp_job pilot_erp_redrive_job)
        target_compile_options(${_pilot_helper} PRIVATE -fno-sanitize=all)
        target_link_options(${_pilot_helper} PRIVATE -fno-sanitize=all)
    endforeach()
endif()
if(TARGET gptps_sched)
add_executable(pilot_pass1_edf tests/pilot/pilot_pass1_edf.c)              # EDF + shed_late
target_include_directories(pilot_pass1_edf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(pilot_pass1_edf PRIVATE gptps_sched)
add_test(NAME pilot_pass1 COMMAND pilot_pass1_edf)
set_tests_properties(pilot_pass1 PROPERTIES TIMEOUT 60)
endif()
if(TARGET gptps_retry)
add_executable(pilot_pass2_retry tests/pilot/pilot_pass2_retry.c)          # gptps_retry + stderr tails
target_include_directories(pilot_pass2_retry PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(pilot_pass2_retry PRIVATE gptps_retry)
target_compile_definitions(pilot_pass2_retry PRIVATE ERP_JOB_PATH="$<TARGET_FILE:pilot_erp_job>")
add_dependencies(pilot_pass2_retry pilot_erp_job)
add_test(NAME pilot_pass2 COMMAND pilot_pass2_retry)
set_tests_properties(pilot_pass2 PROPERTIES TIMEOUT 60)
endif()
if(WIN32)
add_executable(pilot_erp_stop_job tests/pilot/erp_stop_job.c)
add_executable(pilot_pass3_grace_win tests/pilot/pilot_pass3_grace_win.c)  # stop_grace_ms rollback + re-drive
target_include_directories(pilot_pass3_grace_win PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pilot_pass3_grace_win PRIVATE gptps)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/pilot_pass3.d)
target_compile_definitions(pilot_pass3_grace_win PRIVATE
    ERP_STOP_JOB_PATH="$<TARGET_FILE:pilot_erp_stop_job>"
    ERP_REDRIVE_JOB_PATH="$<TARGET_FILE:pilot_erp_redrive_job>"
    PILOT_WORK_DIR="${CMAKE_CURRENT_BINARY_DIR}/pilot_pass3.d")
add_dependencies(pilot_pass3_grace_win pilot_erp_stop_job pilot_erp_redrive_job)
add_test(NAME pilot_pass3 COMMAND pilot_pass3_grace_win)
set_tests_properties(pilot_pass3 PROPERTIES TIMEOUT 60)
endif()
add_executable(pilot_pass4_shutdown tests/pilot/pilot_pass4_shutdown.c)    # shutdown_ex hand-over, morning re-drive
target_include_directories(pilot_pass4_shutdown PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(pilot_pass4_shutdown PRIVATE gptps)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/pilot_pass4.d)
target_compile_definitions(pilot_pass4_shutdown PRIVATE
    ERP_JOB_PATH="$<TARGET_FILE:pilot_erp_job>"
    ERP_REDRIVE_JOB_PATH="$<TARGET_FILE:pilot_erp_redrive_job>"
    PILOT_WORK_DIR="${CMAKE_CURRENT_BINARY_DIR}/pilot_pass4.d")
add_dependencies(pilot_pass4_shutdown pilot_erp_job pilot_erp_redrive_job)
add_test(NAME pilot_pass4 COMMAND pilot_pass4_shutdown)
set_tests_properties(pilot_pass4 PROPERTIES TIMEOUT 60)
add_executable(test_engine_fixes tests/test_engine_fixes.c)
target_include_directories(test_engine_fixes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_engine_fixes PRIVATE gptps)
target_compile_definitions(test_engine_fixes PRIVATE
    HELPER_PATH="$<TARGET_FILE:prog_helper>"
    ADDON_HOSTAPI_PATH="$<TARGET_FILE:addon_hostapi>"
    ADDON_BAD_PATH="$<TARGET_FILE:addon_bad>")
add_dependencies(test_engine_fixes prog_helper addon_hostapi addon_bad)
add_test(NAME engine_fixes COMMAND test_engine_fixes)
set_tests_properties(engine_fixes PROPERTIES TIMEOUT 120)

# The CPU cap on Windows: a job object throttles a capped PROGRAM job (ABI 2.6). Linux's
# is a cgroup's and is tested in test_cgroup; nothing else could vouch for this one.
if(WIN32)
add_executable(test_cpu_cap_win tests/test_cpu_cap_win.c)
target_include_directories(test_cpu_cap_win PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_cpu_cap_win PRIVATE gptps)
target_compile_definitions(test_cpu_cap_win PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_cpu_cap_win prog_helper)
add_test(NAME cpu_cap_win COMMAND test_cpu_cap_win)
set_tests_properties(cpu_cap_win PROPERTIES TIMEOUT 120)
# ...and the I/O caps, through the job object's I/O rate control (ABI 2.8)
add_executable(test_io_cap_win tests/test_io_cap_win.c)
target_include_directories(test_io_cap_win PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_io_cap_win PRIVATE gptps)
target_compile_definitions(test_io_cap_win PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_io_cap_win prog_helper)
add_test(NAME io_cap_win COMMAND test_io_cap_win)
set_tests_properties(io_cap_win PROPERTIES TIMEOUT 120)
# The Windows executor and HAL where the system misbehaves or races: the test compiles
# src/exec_win.c and src/hal_win.c itself, with Win32 calls it can fail or delay -
# pipe ends kept to their job, the console probe against a stop, die-with-host only
# when it holds, thread failures, processor groups, argv quoting, UTF-8 and durable
# save paths.
add_executable(test_exec_win_faults tests/test_exec_win_faults.c)
target_include_directories(test_exec_win_faults PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                           ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(test_exec_win_faults PRIVATE gptps)
target_compile_definitions(test_exec_win_faults PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>"
                           ADDON_PATH="$<TARGET_FILE:addon_demo>")
add_dependencies(test_exec_win_faults prog_helper addon_demo)
add_test(NAME exec_win_faults COMMAND test_exec_win_faults)
set_tests_properties(exec_win_faults PROPERTIES TIMEOUT 120)
endif()

# gptps_adapt with PROGRAM jobs - every platform, Windows included. It includes the
# add-on's source to reach its observer, so it links the core only.
if(TARGET gptps_adapt)
add_executable(test_adapt_program tests/test_adapt_program.c)
target_include_directories(test_adapt_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_adapt_program PRIVATE gptps)
target_compile_definitions(test_adapt_program PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_adapt_program prog_helper)
add_test(NAME adapt_program COMMAND test_adapt_program)
set_tests_properties(adapt_program PROPERTIES TIMEOUT 60)
endif()

# --- what a process job actually used (docs/MEASUREMENTS.md) ----------------
# prog_helper jobs of known size, on every platform; in cgroup mode too, where CI's
# cgroup step points GPTPS_CGROUP_PARENT at a delegated cgroup. It folds them into
# gptps_stats as well, so a subset build without that add-on skips it.
if(TARGET gptps_stats)
add_executable(test_measure tests/test_measure.c)
target_include_directories(test_measure PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_measure PRIVATE gptps_stats)
target_compile_definitions(test_measure PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_measure prog_helper)
add_test(NAME measure COMMAND test_measure)
set_tests_properties(measure PROPERTIES TIMEOUT 60)
endif()

# --- teardown always terminates -------------------------------------------
# The failure mode of every check in here is a HANG, so the TIMEOUT is part of
# the assertion, not just a safety net. It uses prog_helper for the stuck-child
# cases, so it lives next to program_helper.
add_executable(test_hang tests/test_hang.c)
target_include_directories(test_hang PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_hang PRIVATE gptps)
target_compile_definitions(test_hang PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
add_dependencies(test_hang prog_helper)
add_test(NAME hang COMMAND test_hang)
set_tests_properties(hang PROPERTIES TIMEOUT 60)

# --- the out-of-process executors when system calls fail -------------------
# The linker's --wrap (GNU ld and lld both have it) puts a wrapper in front of the
# system calls the POSIX executors make, so the test can fail each one in turn; the
# HAL clock is wrapped too, so a timeout need not take a second of wall clock. It
# wraps the static library's calls, so the core must not come from the amalgamation.
# Linux only: the test reads /proc/self/fd for leaked descriptors and makes itself a
# subreaper (PR_SET_CHILD_SUBREAPER) to find the processes left behind.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(CheckFunctionExists)
    add_executable(test_exec_faults tests/test_exec_faults.c)
    target_include_directories(test_exec_faults PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_exec_faults PRIVATE gptps)
    set(_wrapped fork pipe pipe2 dup2 poll read write close wait4 kill setrlimit execvp
                 fcntl gptps_hal_monotonic_ms)
    # The names glibc gives two of those calls in some builds: setrlimit64 and fcntl64
    # with -D_FILE_OFFSET_BITS=64, __fcntl_time64 with a 32-bit -D_TIME_BITS=64. The
    # core calls whichever its flags pick, so each one the C library has is wrapped.
    foreach(_alt setrlimit64 fcntl64 __fcntl_time64)
        string(TOUPPER "${_alt}" _ALT)
        string(REGEX REPLACE "^_+" "" _ALT "${_ALT}")
        check_function_exists(${_alt} GPTPS_HAVE_${_ALT})
        if(GPTPS_HAVE_${_ALT})
            list(APPEND _wrapped ${_alt})
            target_compile_definitions(test_exec_faults PRIVATE GPTPS_WRAP_${_ALT})
        endif()
    endforeach()
    foreach(_w ${_wrapped})
        target_link_options(test_exec_faults PRIVATE "LINKER:--wrap=${_w}")
    endforeach()
    target_compile_definitions(test_exec_faults PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")
    add_dependencies(test_exec_faults prog_helper)
    add_test(NAME exec_faults COMMAND test_exec_faults)
    set_tests_properties(exec_faults PROPERTIES TIMEOUT 120)
endif()

# --- a reload cannot swap the loaded file out from under a save --------------
# The window is between two locks, so --wrap puts a wrapper in front of the static
# library's gptps_mutex_lock and runs a reload inside it; Linux, as above. A build where
# the wrap does not take (a shared libgptps) fails the test's count of reloads run.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(test_save_window tests/test_save_window.c)
    target_include_directories(test_save_window PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(test_save_window PRIVATE gptps)
    target_link_options(test_save_window PRIVATE "LINKER:--wrap=gptps_mutex_lock")
    add_test(NAME save_window COMMAND test_save_window)
    set_tests_properties(save_window PROPERTIES TIMEOUT 60)
endif()

if(UNIX)
    # The core again, with a pass's event buffer cut to one entry (GPTPS_PENDING_CAP, the
    # knob a small-stack port turns; docs/HAL.md, Porting): every pass that owes more
    # than one event must stop and run again, and the terminal-event and per-handle
    # order guarantees must hold all the same.
    foreach(_cap1 reconcile step)
        add_executable(test_${_cap1}_cap1 tests/test_${_cap1}.c ${GPTPS_SRC})
        target_include_directories(test_${_cap1}_cap1 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(test_${_cap1}_cap1 PRIVATE GPTPS_PENDING_CAP=1)
        target_link_libraries(test_${_cap1}_cap1 PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
        add_test(NAME ${_cap1}_cap1 COMMAND test_${_cap1}_cap1)
        set_tests_properties(${_cap1}_cap1 PROPERTIES TIMEOUT 120)
    endforeach()
    # The core again, with the callback-record cap cut to 4 so a test can pass it.
    add_executable(test_cb_cap tests/test_cb_cap.c ${GPTPS_SRC})
    target_include_directories(test_cb_cap PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_cb_cap PRIVATE GPTPS_CB_THREADS_MAX=4)
    target_link_libraries(test_cb_cap PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME cb_cap COMMAND test_cb_cap)
    set_tests_properties(cb_cap PROPERTIES TIMEOUT 30)
endif()

# --- every submitted handle reaches exactly one terminal event -------------
add_executable(test_reconcile tests/test_reconcile.c)
target_include_directories(test_reconcile PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_reconcile PRIVATE gptps)
add_test(NAME reconcile COMMAND test_reconcile)
set_tests_properties(reconcile PROPERTIES TIMEOUT 60)

# --- ABI 2.12: gptps_next_wake_ms, the wake a tickless MANUAL host sleeps until -----
add_executable(test_next_wake tests/test_next_wake.c)
target_include_directories(test_next_wake PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_next_wake PRIVATE gptps)
add_test(NAME next_wake COMMAND test_next_wake)
set_tests_properties(next_wake PROPERTIES TIMEOUT 60)

# --- ABI 2.12: gptps_config.worker_start / worker_stop on the engine's own threads ---
add_executable(test_worker_hooks tests/test_worker_hooks.c)
target_include_directories(test_worker_hooks PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_worker_hooks PRIVATE gptps)
add_test(NAME worker_hooks COMMAND test_worker_hooks)
set_tests_properties(worker_hooks PROPERTIES TIMEOUT 60)

# --- ABI 2.12: gptps_progress, a body's rate-limited GPTPS_EV_PROGRESS ----------
add_executable(test_progress tests/test_progress.c)
target_include_directories(test_progress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_progress PRIVATE gptps)
add_test(NAME progress COMMAND test_progress)
set_tests_properties(progress PROPERTIES TIMEOUT 60)

# --- ABI 2.12: measure.inproc_cpu, an in-process body's thread CPU time ---------
add_executable(test_inproc_cpu tests/test_inproc_cpu.c)
target_include_directories(test_inproc_cpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_inproc_cpu PRIVATE gptps)
add_test(NAME inproc_cpu COMMAND test_inproc_cpu)
set_tests_properties(inproc_cpu PROPERTIES TIMEOUT 60)

# --- ABI 2.12: snooze, external completion, preemption back to intake --------
add_executable(test_snooze tests/test_snooze.c)
target_include_directories(test_snooze PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_snooze PRIVATE gptps)
add_test(NAME snooze COMMAND test_snooze)
set_tests_properties(snooze PROPERTIES TIMEOUT 60)
add_executable(test_complete tests/test_complete.c)
target_include_directories(test_complete PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_complete PRIVATE gptps)
add_test(NAME complete COMMAND test_complete)
set_tests_properties(complete PROPERTIES TIMEOUT 90)
add_executable(test_preempt tests/test_preempt.c)
target_include_directories(test_preempt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_preempt PRIVATE gptps)
add_test(NAME preempt COMMAND test_preempt)
set_tests_properties(preempt PROPERTIES TIMEOUT 60)
# White-box: a stop made in the window between a body's GPTPS_PENDING return and the
# park in `pending`, made deterministic by a hook on the engine's lock (it includes
# engine.c, as test_hidx does).
add_executable(test_pend_stop tests/test_pend_stop.c ${_gptps_src_but_engine})
target_include_directories(test_pend_stop
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(test_pend_stop PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
add_test(NAME pend_stop COMMAND test_pend_stop)
set_tests_properties(pend_stop PROPERTIES TIMEOUT 60)

# --- the public API at random, from many threads, against its invariants ---
# A logged seed drives every operation; the file says how to replay one. About 10 s
# here; GPTPS_STRESS_MS (or --ms) makes it a long local run, and GPTPS_STRESS_SEED (or
# --seed) pins the seed, which is otherwise taken from the clock.
add_executable(test_stress_api tests/test_stress_api.c)
target_include_directories(test_stress_api PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_stress_api PRIVATE gptps)
target_compile_definitions(test_stress_api PRIVATE ADDON_UNWIND_PATH="$<TARGET_FILE:addon_unwind>")
add_dependencies(test_stress_api addon_unwind)
add_test(NAME stress_api COMMAND test_stress_api)
set_tests_properties(stress_api PROPERTIES TIMEOUT 120)

# real-time terminal dashboard add-on (portable; headless-tested)
if(TARGET gptps_tui)
add_executable(test_redrive_opts tests/test_redrive_opts.c)   # dead letters keep their options; the dashboard uses them
target_include_directories(test_redrive_opts PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_redrive_opts PRIVATE gptps_tui)
add_test(NAME redrive_opts COMMAND test_redrive_opts)
set_tests_properties(redrive_opts PROPERTIES TIMEOUT 30)
add_executable(test_tui tests/test_tui.c)
target_include_directories(test_tui
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons
)
target_link_libraries(test_tui PRIVATE gptps_tui)
target_compile_definitions(test_tui PRIVATE HELPER_PATH="$<TARGET_FILE:prog_helper>")   # why a job failed
add_dependencies(test_tui prog_helper)
add_test(NAME tui COMMAND test_tui)
# the dashboard's text sanitiser, line fitting, editors and dead-letter actions, with
# the add-on compiled in (its static helpers and observer in reach)
add_executable(test_tui_unit tests/test_tui_unit.c)
target_include_directories(test_tui_unit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_unit PRIVATE gptps)
# On the simulation HAL (tests/hal_sim.c) the live-loop check on a pseudo-terminal is
# skipped, saying so: the loop waits in poll(), a real block the simulation does not
# see, holding its baton (docs/HAL.md). Every other check runs, and replays by seed.
if(GPTPS_HAL_SOURCE MATCHES "hal_sim\\.c$")
    target_compile_definitions(test_tui_unit PRIVATE GPTPS_TEST_HAL_SIM=1)
endif()
add_test(NAME tui_unit COMMAND test_tui_unit)
set_tests_properties(tui_unit PROPERTIES TIMEOUT 60)
# 1.15.1: every pane's frame fits the terminal - widths (a reference wcwidth of its own),
# rows, whole escapes, the legend kept, "too small" below the minimum - on a grid of sizes
# with heavy wide / emoji / long data; the final fit pass itself, fuzzed. Pure: no terminal.
add_executable(test_tui_fit tests/test_tui_fit.c)
target_include_directories(test_tui_fit PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_fit PRIVATE gptps)
add_test(NAME tui_fit COMMAND test_tui_fit)
set_tests_properties(tui_fit PROPERTIES TIMEOUT 120)
# 1.16.0: the live dashboard on a real pty - the alternate screen entered and left, the
# terminal given back on 'q', Ctrl-C, SIGTERM, a host's SIGINT handler and Ctrl-Z (under
# job control), repainted at fg; RECENT growing on a tall terminal. POSIX: no pty on Windows.
if(UNIX)
    add_executable(test_tui_term tests/test_tui_term.c)
    target_include_directories(test_tui_term PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(test_tui_term PRIVATE gptps)
    add_test(NAME tui_term COMMAND test_tui_term)
    set_tests_properties(tui_term PROPERTIES TIMEOUT 120)
endif()
# 1.17: progress and why work waits on the frame, the tasks pane's hold, a hotkey's tag and
# start, RECENT's age limit
add_executable(test_tui_waits tests/test_tui_waits.c)
target_include_directories(test_tui_waits PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_waits PRIVATE gptps)
add_test(NAME tui_waits COMMAND test_tui_waits)
set_tests_properties(tui_waits PROPERTIES TIMEOUT 120)
# gptps_tui_source (1.12): the dashboard showing a host's numbers, read only at a frame
add_executable(test_tui_source tests/test_tui_source.c)
target_include_directories(test_tui_source PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_source PRIVATE gptps)
add_test(NAME tui_source COMMAND test_tui_source)
set_tests_properties(tui_source PROPERTIES TIMEOUT 60)
# tui.budget_kb (1.13): the footprint formula held to the allocator, byte for byte, and
# every refusal and buffer stop
add_executable(test_tui_budget tests/test_tui_budget.c)
target_include_directories(test_tui_budget PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_budget PRIVATE gptps)
if(GPTPS_HAL_SOURCE MATCHES "hal_sim\\.c$")
    target_compile_definitions(test_tui_budget PRIVATE GPTPS_TEST_HAL_SIM=1)   # its live loop waits in poll()
endif()
if(NOT WIN32)
    target_link_libraries(test_tui_budget PRIVATE Threads::Threads)
endif()
add_test(NAME tui_budget COMMAND test_tui_budget)
add_executable(test_tui_arm tests/test_tui_arm.c)
target_include_directories(test_tui_arm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_arm PRIVATE gptps)
if(GPTPS_HAL_SOURCE MATCHES "hal_sim\\.c$")
    target_compile_definitions(test_tui_arm PRIVATE GPTPS_TEST_HAL_SIM=1)   # its live loop waits in poll()
endif()
if(NOT WIN32)
    target_link_libraries(test_tui_arm PRIVATE Threads::Threads)
endif()
add_test(NAME tui_arm COMMAND test_tui_arm)
set_tests_properties(tui_budget tui_arm PROPERTIES TIMEOUT 60)
set_tests_properties(tui PROPERTIES TIMEOUT 30)
# the handle table's exact gauges and latency vs every order one handle's events can
# arrive in - tests/test_stats_order.c's scenarios, with gptps_stats fed beside it
add_executable(test_tui_order tests/test_tui_order.c)
target_include_directories(test_tui_order PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_order PRIVATE gptps)
add_test(NAME tui_order COMMAND test_tui_order)
set_tests_properties(tui_order PROPERTIES TIMEOUT 60)
# complexity gate on the dashboard's event path: ratios, never absolute ns (like cancel_perf)
add_executable(test_tui_perf tests/test_tui_perf.c)
target_include_directories(test_tui_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_tui_perf PRIVATE gptps)
add_test(NAME tui_perf COMMAND test_tui_perf)
set_tests_properties(tui_perf PROPERTIES TIMEOUT 300 LABELS perf)
# 1.12: the measurement behind "no lock stripes" (docs/MEASUREMENTS.md). Not built by
# default and not a test: cmake --build . --target gptps_bench_tui_stripes
if(UNIX AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_executable(gptps_bench_tui_stripes EXCLUDE_FROM_ALL tools/bench_tui_stripes.c)
    target_include_directories(gptps_bench_tui_stripes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_link_libraries(gptps_bench_tui_stripes PRIVATE gptps Threads::Threads)
endif()
endif()

# tools/gptps_config_header: a config file as a C header, for a device with no file
# system. test_config_header compiles tests/config_header_gen.h, which the tool made from
# tests/config_header.toml, and holds the engine it sets up to the one gptps_open makes
# from the file. The header is checked in, and config_header_current fails while it is not
# what the tool writes: the build itself never runs the tool, so a cross build needs no
# emulator. To renew it: gptps_config_header --name dev tests/config_header.toml
# tests/config_header_gen.h
add_executable(gptps_config_header tools/gptps_config_header.c)
target_include_directories(gptps_config_header
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(gptps_config_header PRIVATE gptps)
set(GPTPS_CFGH_DIR ${CMAKE_CURRENT_BINARY_DIR}/config_header)
file(MAKE_DIRECTORY ${GPTPS_CFGH_DIR})
add_test(NAME config_header_write COMMAND gptps_config_header --name dev
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/config_header.toml ${GPTPS_CFGH_DIR}/now.h)
add_test(NAME config_header_current COMMAND ${CMAKE_COMMAND} -E compare_files
         ${CMAKE_CURRENT_SOURCE_DIR}/tests/config_header_gen.h ${GPTPS_CFGH_DIR}/now.h)
set_tests_properties(config_header_write PROPERTIES TIMEOUT 30 FIXTURES_SETUP config_header_now)
set_tests_properties(config_header_current PROPERTIES TIMEOUT 30 FIXTURES_REQUIRED config_header_now)
add_executable(test_config_header tests/test_config_header.c)
target_include_directories(test_config_header PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(test_config_header PRIVATE gptps)
target_compile_definitions(test_config_header PRIVATE
    CONFIG_HEADER_TOML="${CMAKE_CURRENT_SOURCE_DIR}/tests/config_header.toml")
add_test(NAME config_header COMMAND test_config_header)
set_tests_properties(config_header PROPERTIES TIMEOUT 30)
# the sample file goes through too; a file gptps_open refuses, or one with add-ons to
# load, makes no header
add_test(NAME config_header_sample COMMAND gptps_config_header ${CMAKE_CURRENT_SOURCE_DIR}/gptps.example.toml)
file(WRITE ${GPTPS_CFGH_DIR}/bad.toml "[limits]\nmax_intake_dept = 4\n")
file(WRITE ${GPTPS_CFGH_DIR}/addons.toml "addons = [\"./x.so\"]\n")
add_test(NAME config_header_refuses_bad COMMAND gptps_config_header ${GPTPS_CFGH_DIR}/bad.toml)
add_test(NAME config_header_refuses_addons COMMAND gptps_config_header ${GPTPS_CFGH_DIR}/addons.toml)
set_tests_properties(config_header_sample PROPERTIES TIMEOUT 30 PASS_REGULAR_EXPRESSION "gptps_tuned_apply")
set_tests_properties(config_header_refuses_bad PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "did you mean limits.max_intake_depth.*no header written")
set_tests_properties(config_header_refuses_addons PROPERTIES TIMEOUT 30
    PASS_REGULAR_EXPRESSION "Empty the list first")

# docs/CONFIG.md is generated from the settings registry (tools/gptps_config_reference.c);
# this fails while the two disagree. It reads the shipped add-ons' keys too, so it
# needs them built.
if(TARGET gptps_tui AND TARGET gptps_gpu_quota AND TARGET gptps_statslog AND TARGET gptps_ratelimit AND TARGET gptps_keyed
   AND TARGET gptps_watchdog AND TARGET gptps_timer AND TARGET gptps_dedup AND TARGET gptps_retry AND TARGET gptps_adapt)
add_executable(gptps_config_reference tools/gptps_config_reference.c)
target_include_directories(gptps_config_reference
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(gptps_config_reference PRIVATE gptps_tui gptps_gpu_quota gptps_statslog gptps_ratelimit gptps_keyed
    gptps_watchdog gptps_timer gptps_dedup gptps_retry gptps_adapt)
add_test(NAME config_reference
         COMMAND gptps_config_reference --check ${CMAKE_CURRENT_SOURCE_DIR}/docs/CONFIG.md)
set_tests_properties(config_reference PROPERTIES TIMEOUT 30)
# the settings of watchdog, timer, dedup, retry and adapt, together on one engine: each is
# in the dashboard's settings pane, and is changed there by typing (includes the tui source)
add_executable(test_addon_settings tests/test_addon_settings.c)
target_include_directories(test_addon_settings
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_addon_settings PRIVATE gptps gptps_watchdog gptps_timer gptps_dedup gptps_retry gptps_adapt)
add_test(NAME addon_settings COMMAND test_addon_settings)
set_tests_properties(addon_settings PROPERTIES TIMEOUT 60)
endif()

# wait-free intake (addons/gptps_ring): deterministic single-thread checks (the test
# includes the source to reach the 32-bit wrap), and a producer/consumer stress run
# with real threads, written for TSan (POSIX: pthreads).
if(TARGET gptps_ring)
add_executable(test_ring tests/test_ring.c)
target_include_directories(test_ring PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_ring PRIVATE gptps)
add_test(NAME ring COMMAND test_ring)
set_tests_properties(ring PROPERTIES TIMEOUT 30)
if(UNIX)
add_executable(test_ring_stress tests/test_ring_stress.c)
target_include_directories(test_ring_stress PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(test_ring_stress PRIVATE gptps_ring Threads::Threads)
add_test(NAME ring_stress COMMAND test_ring_stress)
set_tests_properties(ring_stress PROPERTIES TIMEOUT 120)
endif()
endif()

endif() # GPTPS_BUILD_TESTS

# --- fuzzing (tests/fuzz) ---------------------------------------------------
# GPTPS_FUZZ=ON builds fuzz_toml, fuzz_config, fuzz_save, fuzz_journal and fuzz_cron:
# the harnesses, over the core, the durable queue and the timer's cron parser
# compiled again for them - traced
# for coverage, under ASan and UBSan by default. The engine is tests/fuzz/driver.c,
# which needs only -fsanitize-coverage=trace-pc,trace-cmp, so it works with GCC as
# well as Clang; with Clang, GPTPS_FUZZ_ENGINE=libfuzzer builds the same harnesses
# against libFuzzer. Both read the same command line - the first directory is where
# new inputs go, which libFuzzer needs made first and the driver makes itself:
#     cmake -S . -B build-fuzz -DGPTPS_FUZZ=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
#     cmake --build build-fuzz -j
#     mkdir -p work/toml
#     build-fuzz/fuzz_toml -max_total_time=600 -dict=tests/fuzz/toml.dict work/toml tests/fuzz/corpus/toml
# The environment variable GPTPS_FUZZ_TMPDIR names where the harnesses keep their
# scratch files; a tmpfs makes the journal's fsyncs free. CI's asan job builds the
# four with the driver and runs each for a fixed number of inputs.
option(GPTPS_FUZZ "Build the coverage-guided fuzz targets (tests/fuzz)" OFF)
set(GPTPS_FUZZ_ENGINE "driver" CACHE STRING
    "The fuzzing engine: driver (tests/fuzz/driver.c; GCC or Clang) or libfuzzer (Clang)")
# float-cast-overflow is named because GCC's `undefined` leaves it out, and a double
# converted to an integer it does not fit is exactly what a config value can cause.
set(GPTPS_FUZZ_SANITIZE "address,undefined,float-cast-overflow" CACHE STRING
    "The -fsanitize= list for the fuzz targets; empty for none")
if(GPTPS_FUZZ)
    if(WIN32 OR NOT CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        message(FATAL_ERROR "GPTPS_FUZZ needs GCC or Clang on a POSIX system")
    endif()
    set(_fz_san "")
    if(GPTPS_FUZZ_SANITIZE)
        set(_fz_san -fsanitize=${GPTPS_FUZZ_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
    endif()
    if(GPTPS_FUZZ_ENGINE STREQUAL "libfuzzer")
        if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
            message(FATAL_ERROR "GPTPS_FUZZ_ENGINE=libfuzzer needs Clang (the driver engine works with GCC)")
        endif()
        set(_fz_cov  -fsanitize=fuzzer-no-link)
        set(_fz_link -fsanitize=fuzzer)
    elseif(GPTPS_FUZZ_ENGINE STREQUAL "driver")
        set(_fz_cov  -fsanitize-coverage=trace-pc,trace-cmp)
        set(_fz_link "")
    else()
        message(FATAL_ERROR "GPTPS_FUZZ_ENGINE is driver or libfuzzer, not '${GPTPS_FUZZ_ENGINE}'")
    endif()
    # The code under test, traced: a library of its own, since the default one is not.
    add_library(gptps_fuzzcov STATIC ${GPTPS_SRC} addons/gptps_durable_queue.c addons/gptps_timer.c)
    target_include_directories(gptps_fuzzcov PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
                               ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/addons)
    target_compile_options(gptps_fuzzcov PRIVATE ${_fz_cov} ${_fz_san} -g)
    target_link_libraries(gptps_fuzzcov PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
    if(GPTPS_FUZZ_ENGINE STREQUAL "driver")
        # The driver is never traced: it would count its own work as the target's coverage.
        add_library(gptps_fuzz_driver OBJECT tests/fuzz/driver.c)
        target_compile_options(gptps_fuzz_driver PRIVATE ${_fz_san} -g)
    endif()
    foreach(_fz toml config save journal cron)
        if(GPTPS_FUZZ_ENGINE STREQUAL "driver")
            add_executable(fuzz_${_fz} tests/fuzz/fuzz_${_fz}.c $<TARGET_OBJECTS:gptps_fuzz_driver>)
        else()
            add_executable(fuzz_${_fz} tests/fuzz/fuzz_${_fz}.c)
        endif()
        target_compile_options(fuzz_${_fz} PRIVATE ${_fz_cov} ${_fz_san} -g)
        target_link_options(fuzz_${_fz} PRIVATE ${_fz_san} ${_fz_link})
        target_link_libraries(fuzz_${_fz} PRIVATE gptps_fuzzcov)
    endforeach()
endif()

if(GPTPS_BUILD_EXAMPLES)
# --- examples (runnable usage; double as smoke tests) ----------------------
add_executable(gptps_demo examples/demo.c)
target_include_directories(gptps_demo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(gptps_demo PRIVATE gptps)
add_test(NAME gptps_demo COMMAND gptps_demo)
set_tests_properties(gptps_demo PROPERTIES TIMEOUT 20)

add_executable(example_config examples/config_file.c)
target_include_directories(example_config PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_config PRIVATE gptps)
add_test(NAME example_config COMMAND example_config)
set_tests_properties(example_config PROPERTIES TIMEOUT 20)

# runtime control plane: enumerate / generic settings / clone / unregister
add_executable(example_task_control examples/task_control.c)
target_include_directories(example_task_control PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_task_control PRIVATE gptps)
add_test(NAME example_task_control COMMAND example_task_control)
set_tests_properties(example_task_control PROPERTIES TIMEOUT 20)

# Host-owned success-only dependency; core only (no orch or durable queue).
add_executable(example_success_gate examples/success_gate.c)
target_include_directories(example_success_gate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_success_gate PRIVATE gptps)
add_test(NAME example_success_gate COMMAND example_success_gate)
set_tests_properties(example_success_gate PROPERTIES TIMEOUT 20)

# The dead-letter ledger: one row per business id, closed by a single
# close_row() both the observer and the drain call (first fact closes, later
# ones confirm), a re-drive bounded per row that moves the row to its new
# handle, and a host-side outage switch cleared before the morning drain.
add_executable(example_item_ledger examples/item_ledger.c)
target_include_directories(example_item_ledger PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_item_ledger PRIVATE gptps)
add_test(NAME example_item_ledger COMMAND example_item_ledger)
set_tests_properties(example_item_ledger PROPERTIES TIMEOUT 20)

# single-thread + static memory pool (no worker threads, no libc heap)
add_executable(example_embedded examples/embedded.c)
target_include_directories(example_embedded PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_embedded PRIVATE gptps)
add_test(NAME example_embedded COMMAND example_embedded)
set_tests_properties(example_embedded PROPERTIES TIMEOUT 20)

# live terminal dashboard demo (self-skips the live loop without a TTY)
if(TARGET gptps_tui AND TARGET gptps_stats AND TARGET gptps_statslog)
add_executable(example_dashboard examples/dashboard.c)
target_include_directories(example_dashboard
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_dashboard PRIVATE gptps_tui gptps_stats gptps_statslog)
add_test(NAME example_dashboard COMMAND example_dashboard)
set_tests_properties(example_dashboard PROPERTIES TIMEOUT 20)
endif()

# the dashboard showing a host's gptps_stats through gptps_tui_source (1.12): the adapter
# lives in the example, so gptps_tui does not link gptps_stats. Headless it checks a frame.
if(TARGET gptps_tui AND TARGET gptps_stats)
add_executable(example_dashboard_stats examples/dashboard_stats.c)
target_include_directories(example_dashboard_stats
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_dashboard_stats PRIVATE gptps_tui gptps_stats)
add_test(NAME example_dashboard_stats COMMAND example_dashboard_stats)
set_tests_properties(example_dashboard_stats PROPERTIES TIMEOUT 20)
endif()

# statistics history on disk (1.15): gptps_stats snapshots appended by gptps_statslog,
# rotated daily and kept 30 days. Headless: it writes into a directory of its own under
# the build tree, checks what it wrote and removes it.
if(TARGET gptps_statslog)
add_executable(example_stats_log examples/stats_log.c)
target_include_directories(example_stats_log
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_stats_log PRIVATE gptps_statslog)
add_test(NAME example_stats_log COMMAND example_stats_log ${CMAKE_CURRENT_BINARY_DIR}/example_stats_log.d)
set_tests_properties(example_stats_log PROPERTIES TIMEOUT 20)
endif()

# a gptps_stats snapshot as Prometheus text (ABI 2.12 histograms): host code, no sockets;
# it prints one exposition and checks it.
if(TARGET gptps_stats)
add_executable(example_stats_prometheus examples/stats_prometheus.c)
target_include_directories(example_stats_prometheus
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_stats_prometheus PRIVATE gptps_stats)
add_test(NAME example_stats_prometheus COMMAND example_stats_prometheus)
set_tests_properties(example_stats_prometheus PROPERTIES TIMEOUT 20)
endif()

if(UNIX)
    # external-program executor (forks + execs /bin/cat)
    add_executable(example_program examples/external_program.c)
    target_include_directories(example_program PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(example_program PRIVATE gptps)
    add_test(NAME example_program COMMAND example_program)
    set_tests_properties(example_program PROPERTIES TIMEOUT 20)

    # run a .wasm module via a wasm runtime CLI through EXEC_PROGRAM
    # (self-skips, exit 0, when no `wasmtime` is on PATH)
    add_executable(example_wasm examples/wasm_program.c)
    target_include_directories(example_wasm PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(example_wasm PRIVATE gptps)
    add_test(NAME example_wasm COMMAND example_wasm)
    set_tests_properties(example_wasm PROPERTIES TIMEOUT 20)

    # edge AI: jobs admitted against a board's shared memory (examples/edge_ai/).
    # fake_infer is the JOB, not the host, and GPTPS runs it under RLIMIT_AS - which a
    # sanitizer's start-up reservation of address space (terabytes, for ASan's and
    # TSan's shadow memory) can never fit. So it is built without one, whatever
    # CMAKE_C_FLAGS asks for; edge_admission, the host, keeps them.
    add_executable(fake_infer examples/edge_ai/fake_infer.c)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(fake_infer PRIVATE -fno-sanitize=all)
        target_link_options(fake_infer PRIVATE -fno-sanitize=all)
    endif()
    add_executable(edge_admission examples/edge_ai/edge_admission.c)
    target_include_directories(edge_admission PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(edge_admission PRIVATE gptps)
    add_dependencies(edge_admission fake_infer)
    # The smoke test checks that the runaway job is stopped by its cap: Linux only,
    # since macOS does not enforce RLIMIT_AS (test_oop's case C is Linux-only too).
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME example_edge_ai
                 COMMAND ${CMAKE_COMMAND}
                         -DEDGE_ADMISSION=$<TARGET_FILE:edge_admission>
                         -DFAKE_INFER_DIR=$<TARGET_FILE_DIR:fake_infer>
                         -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}
                         -P ${CMAKE_CURRENT_SOURCE_DIR}/examples/edge_ai/smoke_test.cmake)
        set_tests_properties(example_edge_ai PROPERTIES TIMEOUT 30)
    endif()
endif()

# an interrupt handler feeding a MANUAL loop through addons/gptps_ring
if(TARGET gptps_ring)
add_executable(example_ring_isr examples/ring_isr.c)
target_include_directories(example_ring_isr
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_ring_isr PRIVATE gptps_ring)
add_test(NAME example_ring_isr COMMAND example_ring_isr)
set_tests_properties(example_ring_isr PROPERTIES TIMEOUT 20)
endif()

# tasks that wait without a thread (ABI 2.12): external completion and snooze; core only
add_executable(example_async_reply examples/async_reply.c)
target_include_directories(example_async_reply PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(example_async_reply PRIVATE gptps)
add_test(NAME example_async_reply COMMAND example_async_reply)
set_tests_properties(example_async_reply PROPERTIES TIMEOUT 20)

# one sync at a time per customer, and no change missed: resubmit from FINISHED
if(TARGET gptps_dedup)
add_executable(example_coalesced_sync examples/coalesced_sync.c)
target_include_directories(example_coalesced_sync
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_coalesced_sync PRIVATE gptps_dedup)
add_test(NAME example_coalesced_sync COMMAND example_coalesced_sync)
set_tests_properties(example_coalesced_sync PROPERTIES TIMEOUT 20)
endif()

# at most two jobs at once per tenant, and each device's commands in order
if(TARGET gptps_keyed)
add_executable(example_tenant_limits examples/tenant_limits.c)
target_include_directories(example_tenant_limits
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_tenant_limits PRIVATE gptps_keyed)
add_test(NAME example_tenant_limits COMMAND example_tenant_limits)
set_tests_properties(example_tenant_limits PROPERTIES TIMEOUT 20)
endif()

# a job table with progress, and one call that cancels a batch by its tag
if(TARGET gptps_ledger)
add_executable(example_cancel_batch examples/cancel_batch.c)
target_include_directories(example_cancel_batch
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_cancel_batch PRIVATE gptps_ledger)
add_test(NAME example_cancel_batch COMMAND example_cancel_batch)
set_tests_properties(example_cancel_batch PROPERTIES TIMEOUT 20)
endif()

# a rate limit in the code that the operator's TOML file overrides
if(TARGET gptps_ratelimit)
add_executable(example_api_rate_limit examples/api_rate_limit.c)
target_include_directories(example_api_rate_limit
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_api_rate_limit PRIVATE gptps_ratelimit)
add_test(NAME example_api_rate_limit COMMAND example_api_rate_limit)
set_tests_properties(example_api_rate_limit PROPERTIES TIMEOUT 20)
endif()

# an interval schedule that skips a release its last run is still in, and a cron one
if(TARGET gptps_timer)
add_executable(example_recurring_jobs examples/recurring_jobs.c)
target_include_directories(example_recurring_jobs
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_recurring_jobs PRIVATE gptps_timer)
add_test(NAME example_recurring_jobs COMMAND example_recurring_jobs)
set_tests_properties(example_recurring_jobs PROPERTIES TIMEOUT 20)
endif()

# a silent job is stopped, a slow one that reports progress is not
if(TARGET gptps_watchdog)
add_executable(example_stuck_job examples/stuck_job.c)
target_include_directories(example_stuck_job
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_stuck_job PRIVATE gptps_watchdog)
add_test(NAME example_stuck_job COMMAND example_stuck_job)
set_tests_properties(example_stuck_job PROPERTIES TIMEOUT 20)
endif()

# a (simulated) hardware watchdog kicked only while the control job finishes
if(TARGET gptps_failsafe)
add_executable(example_safe_state examples/safe_state.c)
target_include_directories(example_safe_state
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/addons)
target_link_libraries(example_safe_state PRIVATE gptps_failsafe)
add_test(NAME example_safe_state COMMAND example_safe_state)
set_tests_properties(example_safe_state PROPERTIES TIMEOUT 20)
endif()

endif() # GPTPS_BUILD_EXAMPLES

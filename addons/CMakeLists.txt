# GPTPS add-ons - one library per module.
#
# WHY A LIBRARY AT ALL: until now every add-on was compiled as an extra SOURCE into
# a specific test binary - add_executable(test_pool tests/test_pool.c
# addons/gptps_pool.c) - so there was nothing for install() to ship and nothing a
# downstream project could link. The only documented way to obtain one was to clone
# the repo and vendor the raw .c at whatever commit you happened to have. An add-on
# you cannot obtain is not a module, it is a sample.
#
# WHY STATIC, unconditionally, and NOT BUILD_SHARED_LIBS: a compiled-in module calls
# core symbols DIRECTLY - that is what defines its tier. A shared add-on linked
# against a static core would carry its own copy of the core's file-statics, i.e.
# two engines in one process. The dlopen tier is the supported way to get a binary
# boundary, and it works precisely BECAUSE a plug-in links no core symbols at all.

set(GPTPS_ADDON_ALL adapt await balance dedup durable_queue failsafe gpu_quota keyed ledger orch pool ratelimit remote retry ring sched stats statslog timer tui wasm_exec watchdog xport)

# GPTPS_ADDONS is the human knob; the per-add-on GPTPS_ADDON_<NAME> booleans are what
# a distro packager scripts against. The list only sets their DEFAULTS.
#
# Guarded on NOT DEFINED, and that guard is load-bearing. A FetchContent consumer opts
# in with a plain `set(GPTPS_ADDONS "pool")` before add_subdirectory - but under
# CMP0126's default (OLD) behaviour, which this project inherits by supporting CMake
# 3.13, an unguarded `set(... CACHE ...)` here REMOVES that normal variable and the
# cache default wins. The consumer asked for one add-on and silently got them all.
if(NOT DEFINED GPTPS_ADDONS)
    set(GPTPS_ADDONS "all" CACHE STRING
        "Add-ons to build: all | none | a ;-list from: ${GPTPS_ADDON_ALL}")
endif()

if(GPTPS_ADDONS STREQUAL "all")
    set(_want ${GPTPS_ADDON_ALL})
elseif(GPTPS_ADDONS STREQUAL "none")
    set(_want "")
elseif(GPTPS_ADDONS STREQUAL "")
    # Empty is almost certainly a mistake - a variable that did not expand - and it
    # would otherwise behave exactly like "none" while looking like a selection. Say
    # "none" if you mean none; the same fail-closed rule as an unknown name below.
    message(FATAL_ERROR "GPTPS_ADDONS is empty. Use \"none\" to build no add-ons, or name them explicitly.")
else()
    set(_want ${GPTPS_ADDONS})
    # A typo must not silently give you nothing. This repo has twice rejected exactly
    # that failure mode in CI (the fail-closed TSan allowlist, the s390x include
    # list): a selector that quietly selects nothing reports success for work it
    # never did.
    foreach(a IN LISTS _want)
        list(FIND GPTPS_ADDON_ALL "${a}" _idx)
        if(_idx EQUAL -1)
            message(FATAL_ERROR "GPTPS_ADDONS: unknown add-on '${a}'. Known: ${GPTPS_ADDON_ALL}")
        endif()
    endforeach()
endif()

set(_built "")
function(gptps_addon name)
    cmake_parse_arguments(A "POSIX_ONLY" "SOURCE;HEADER;DESC;REQUIRES" "" ${ARGN})
    string(TOUPPER "${name}" UC)
    list(FIND _want "${name}" _idx)
    if(_idx EQUAL -1)
        set(_def OFF)
    else()
        set(_def ON)
    endif()
    option(GPTPS_ADDON_${UC} "Build the ${name} add-on (${A_DESC})" ${_def})
    if(NOT GPTPS_ADDON_${UC})
        return()
    endif()

    if(A_POSIX_ONLY AND WIN32)
        # gptps_xport.c is fork() + socketpair(); on Windows the whole file is guarded
        # down to an EMPTY translation unit. Building it anyway would put a target in
        # the export set that links nothing, satisfy find_package(COMPONENTS xport)
        # with a lie, and trip MSVC's LNK4221 on the empty object. Not offering the
        # target is the honest answer; gptps-config.cmake turns a request for it into
        # a clear "this install has no xport".
        message(STATUS "gptps: skipping POSIX-only add-on '${name}' on this platform")
        return()
    endif()

    add_library(gptps_${name} STATIC ${A_SOURCE})
    add_library(gptps::${name} ALIAS gptps_${name})
    set_target_properties(gptps_${name} PROPERTIES
        EXPORT_NAME ${name}
        POSITION_INDEPENDENT_CODE ON)      # a host may link this into its OWN .so
    target_link_libraries(gptps_${name} PUBLIC gptps)
    target_include_directories(gptps_${name}
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
               $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/gptps>)
    if(NOT MSVC)
        target_compile_options(gptps_${name} PRIVATE -Wall -Wextra)
    endif()

    install(TARGETS gptps_${name} EXPORT gptps-targets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    # Under include/gptps/, not include/. `gptps_tui.h` is polite; dropping headers
    # straight into a shared /usr/local/include next to everyone else's is not.
    install(FILES ${A_HEADER} DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/gptps)

    set(GPTPS_ADDON_NAME ${name})
    set(GPTPS_ADDON_DESC "${A_DESC}")
    # The add-on this one is built on, ahead of the core: a static link needs
    # -lgptps_<this> -lgptps_<it> -lgptps, in that order.
    if(A_REQUIRES)
        set(GPTPS_ADDON_REQUIRES "gptps-${A_REQUIRES} ")
    else()
        set(GPTPS_ADDON_REQUIRES "")
    endif()
    configure_file(${PROJECT_SOURCE_DIR}/cmake/gptps-addon.pc.in
                   ${PROJECT_BINARY_DIR}/gptps-${name}.pc @ONLY)
    install(FILES ${PROJECT_BINARY_DIR}/gptps-${name}.pc
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

    set(_built ${_built} ${name} PARENT_SCOPE)
endfunction()

gptps_addon(adapt         SOURCE gptps_adapt.c         HEADER gptps_adapt.h         DESC "memory declarations from measured peaks")
gptps_addon(await         SOURCE gptps_await.c         HEADER gptps_await.h         DESC "blocking wait(handle) on the observer seam")
gptps_addon(dedup         SOURCE gptps_dedup.c         HEADER gptps_dedup.h         DESC "coalescing submit: one item per key, plus a recent window")
gptps_addon(durable_queue SOURCE gptps_durable_queue.c HEADER gptps_durable_queue.h DESC "crash-durable submission journal")
gptps_addon(gpu_quota     SOURCE gptps_gpu_quota.c     HEADER gptps_gpu_quota.h     DESC "named-resource admission quota")
gptps_addon(keyed         SOURCE gptps_keyed.c         HEADER gptps_keyed.h         DESC "per-key concurrency limits and per-key ordered strands")
gptps_addon(orch          SOURCE gptps_orch.c          HEADER gptps_orch.h          DESC "run-after / fan-in orchestration")
gptps_addon(pool          SOURCE gptps_pool.c          HEADER gptps_pool.h          DESC "N-shard engine router (scale-up)")
gptps_addon(balance       SOURCE gptps_balance.c       HEADER gptps_balance.h       DESC "late-binding load balancer above pool" REQUIRES pool)
if(TARGET gptps_balance)
    if(NOT TARGET gptps_pool)
        message(FATAL_ERROR "gptps: add-on 'balance' needs 'pool' (it routes above a gptps_pool); add pool to GPTPS_ADDONS")
    endif()
    target_link_libraries(gptps_balance PUBLIC gptps_pool)
endif()
# remote is the wire CODEC only - pure byte transformations, no sockets and no
# platform calls, so it builds everywhere including Windows and the s390x leg that
# actually exercises its byte order.
gptps_addon(remote        SOURCE gptps_remote.c        HEADER gptps_remote.h        DESC "remote wire codec (cross-host transport)")
# tui is TTY-dependent at RUNTIME only - gptps_tui_run self-skips without a TTY, and
# render/press are headless and unit-tested. It compiles everywhere (POSIX termios and
# the Windows console are both handled inside the add-on), so there is nothing to gate.
gptps_addon(ratelimit     SOURCE gptps_ratelimit.c     HEADER gptps_ratelimit.h     DESC "token-bucket rate limits per task, tag, key or engine")
gptps_addon(retry         SOURCE gptps_retry.c         HEADER gptps_retry.h         DESC "retry rules by exit code: never, or after a wait")
gptps_addon(sched         SOURCE gptps_sched.c         HEADER gptps_sched.h         DESC "EDF, aging and fair-share orderings; shed late work")
gptps_addon(stats         SOURCE gptps_stats.c         HEADER gptps_stats.h         DESC "counters, gauges and latency on the observer seam")
# statslog appends gptps_stats snapshots to files: it reads a gptps_stats object, so it
# links that add-on (and needs it built).
gptps_addon(statslog      SOURCE gptps_statslog.c      HEADER gptps_statslog.h      DESC "statistics history on disk: stats snapshots as JSON lines, rotated and retained" REQUIRES stats)
if(TARGET gptps_statslog)
    if(NOT TARGET gptps_stats)
        message(FATAL_ERROR "gptps: add-on 'statslog' needs 'stats' (it writes gptps_stats snapshots); add stats to GPTPS_ADDONS")
    endif()
    target_link_libraries(gptps_statslog PUBLIC gptps_stats)
endif()
# timer runs one thread of its own when the host asks (gptps_timer_start): pthreads on
# POSIX, _beginthreadex on Windows, so it builds everywhere the core does.
gptps_addon(timer         SOURCE gptps_timer.c         HEADER gptps_timer.h         DESC "interval and cron schedules, submitted ahead with a start time")
gptps_addon(tui           SOURCE gptps_tui.c           HEADER gptps_tui.h           DESC "real-time terminal dashboard")
gptps_addon(wasm_exec     SOURCE gptps_wasm_exec.c     HEADER gptps_wasm_exec.h     DESC "module-as-task, pluggable runtime")
gptps_addon(xport         SOURCE gptps_xport.c         HEADER gptps_xport.h         DESC "worker processes, each with its own engine (scale-out; POSIX)" POSIX_ONLY)
gptps_addon(ledger        SOURCE gptps_ledger.c        HEADER gptps_ledger.h        DESC "bounded handle -> state table: lookup, predicate search, bulk cancel")
gptps_addon(failsafe      SOURCE gptps_failsafe.c      HEADER gptps_failsafe.h      DESC "kick a hardware watchdog only while critical work finishes; safe state once when not")
gptps_addon(watchdog      SOURCE gptps_watchdog.c      HEADER gptps_watchdog.h      DESC "cancel or requeue runs that stopped beating (heartbeats, ABI 2.12 progress)")

# ring is plain C99 with no lock, thread or platform call: an interrupt handler or a
# real-time thread pushes into it, so it builds everywhere, the freestanding port too.
gptps_addon(ring          SOURCE gptps_ring.c          HEADER gptps_ring.h          DESC "wait-free intake: ISR / real-time producers into lock-free lanes")

set(GPTPS_BUILT_ADDONS "${_built}" PARENT_SCOPE)

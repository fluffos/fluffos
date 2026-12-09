# the current build target is ubuntu 22.04 LTS, it ships with cmake 3.22
cmake_minimum_required(VERSION 3.22)

if (POLICY CMP0074)
  cmake_policy(SET CMP0074 NEW)
endif()

project(fluffos
        DESCRIPTION "FluffOS LPC Driver"
        LANGUAGES C CXX)

set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake" ${CMAKE_MODULE_PATH})

# Default Build Type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Export compile_commands.json for clangd / language servers (Makefile + Ninja only)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Target: symlink compile_commands.json from the build dir to the project root
# so that editors and tools find it without extra configuration.
if(NOT WIN32)
  add_custom_target(compile_commands
    COMMAND "${CMAKE_COMMAND}" -E create_symlink
            "${CMAKE_BINARY_DIR}/compile_commands.json"
            "${CMAKE_SOURCE_DIR}/compile_commands.json"
    COMMENT "Symlinking compile_commands.json to project root"
    VERBATIM
  )
endif()

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_BINARY_DIR}" CACHE PATH "..." FORCE)
endif()

if(WIN32)
  # minimal support version is Windows 7
  add_compile_options("-DWINVER=0x0601")
  add_compile_options("-D_WIN32_WINNT=0x0601")
  add_compile_options("-D_UNICODE")
  add_compile_options("-DUNICODE")
endif()

#
# Try to find the current Git hash
#

find_program (BASH_EXECUTABLE bash REQUIRED)
if(NOT WIN32)
  find_package(Git)
else()
  execute_process(
          COMMAND ${BASH_EXECUTABLE} -c "git status"
          RESULT_VARIABLE STATUS
          OUTPUT_VARIABLE OUTPUT2
          ERROR_QUIET )
  if(STATUS AND NOT STATUS EQUAL 0)
  else()
    set(GIT_EXECUTABLE "git")
  endif()
endif()
if(GIT_EXECUTABLE)
  execute_process(
          WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
          COMMAND ${BASH_EXECUTABLE} -c "${GIT_EXECUTABLE} log --committer='Yucong Sun' -1 --date=format:%Y%m%d --format=%cd-%h"
          OUTPUT_VARIABLE GIT_TIMESTAMP
          OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(
          WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
          COMMAND ${BASH_EXECUTABLE} -c "if [[ $(${GIT_EXECUTABLE} log --committer='Yucong Sun' -1 --format=%h) != $( ${GIT_EXECUTABLE} log -1 --format=%h ) ]]; then echo -$(${GIT_EXECUTABLE} log -1 --format=%h); fi"
          OUTPUT_VARIABLE GIT_LOCAL_COMMIT
          OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(
          WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
          COMMAND ${BASH_EXECUTABLE} -c "${GIT_EXECUTABLE} diff-index --quiet HEAD -- || echo -uncommited"
          OUTPUT_VARIABLE GIT_DIRTY
          OUTPUT_STRIP_TRAILING_WHITESPACE)
  set(PROJECT_VERSION "${GIT_TIMESTAMP}${GIT_LOCAL_COMMIT}${GIT_DIRTY}")
else()
  set(PROJECT_VERSION "unknown")
endif()

message("FluffOS ${PROJECT_VERSION} (${CMAKE_BUILD_TYPE})")
foreach(lang C CXX)
message("  ${lang}: '${CMAKE_${lang}_COMPILER}' (${CMAKE_${lang}_COMPILER_ID} ${CMAKE_${lang}_COMPILER_VERSION})")
endforeach()
message("Building on: '${CMAKE_HOST_SYSTEM}' for '${CMAKE_SYSTEM}'")
message("Installing to ${CMAKE_INSTALL_PREFIX}")

find_package(GTest)
if(${GTEST_FOUND})
  include(GoogleTest)
  enable_testing()
endif()

add_subdirectory(src)

if (CMAKE_CROSSCOMPILING)
  # No native driver binary to run the LPC testsuite with (the WASM
  # driver runs it in the page / under node instead).
  return()
endif ()

add_custom_target(driver-testsuite
        COMMAND $<TARGET_FILE:driver> etc/config.test
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite"
        COMMENT "Running driver with testsuite"
)

add_custom_target(driver-autotest
        COMMAND $<TARGET_FILE:driver> etc/config.test -ftest
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite"
        COMMENT "Running driver automated tests"
)

# The LPC testsuite as a first-class ctest test: `ctest -R testsuite`
# (equivalently `ctest -L testsuite`; plain `ctest` includes it) runs the
# whole mudlib suite alongside the GTest binaries. The runner prints gtest-style [ RUN ]/[ OK ]/[ FAILED ]
# blocks; "Checks succeeded." plus a clean exit is the pass signal, and
# any recorded failure prints a [  FAILED  ] recap and exits nonzero.
enable_testing()
add_test(NAME testsuite
        COMMAND $<TARGET_FILE:driver> etc/config.test -ftest
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(testsuite PROPERTIES
        PASS_REGULAR_EXPRESSION "Checks succeeded\\."
        FAIL_REGULAR_EXPRESSION "\\[  FAILED  \\];DRIVER_TOOL_PREDEFINED"
        TIMEOUT 600
        LABELS "testsuite"
        RESOURCE_LOCK "fluffos_external_ports")

# The same suite with the source debugger enabled (no client attached): the
# only path that exercises the compiler's local-name capture, and the Debug
# build's check_memory() sweep of the debugger's tables, across every test
# file. The config is config.test plus one line, regenerated only when the
# result would change so reconfigures don't rewrite the file unnecessarily.
file(READ "${CMAKE_SOURCE_DIR}/testsuite/etc/config.test" _fluffos_dbg_config)
string(APPEND _fluffos_dbg_config
       "\n# testsuite-debugger (CMakeLists.txt): the suite with the debugger enabled.\n"
       "debugger port : 47118\n")
set(_fluffos_dbg_config_path "${CMAKE_BINARY_DIR}/config.debugger.test")
set(_fluffos_dbg_config_old "")
if (EXISTS "${_fluffos_dbg_config_path}")
  file(READ "${_fluffos_dbg_config_path}" _fluffos_dbg_config_old)
endif ()
if (NOT _fluffos_dbg_config STREQUAL _fluffos_dbg_config_old)
  file(WRITE "${_fluffos_dbg_config_path}" "${_fluffos_dbg_config}")
endif ()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_SOURCE_DIR}/testsuite/etc/config.test")
add_test(NAME testsuite-debugger
        COMMAND $<TARGET_FILE:driver> "${_fluffos_dbg_config_path}" -ftest
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(testsuite-debugger PROPERTIES
        PASS_REGULAR_EXPRESSION "Checks succeeded\\."
        FAIL_REGULAR_EXPRESSION "\\[  FAILED  \\];DRIVER_TOOL_PREDEFINED"
        TIMEOUT 600
        LABELS "testsuite"
        RESOURCE_LOCK "fluffos_external_ports")

# do_move()'s cross-filesystem rename() fallback (copy_file() + unlink(),
# src/packages/core/file.cc) only runs on EXDEV, which a single-filesystem
# CI checkout never produces -- so nothing above exercises it. Force it via
# an LD_PRELOAD stub that always fails rename(2) with EXDEV, and run just
# the one LPC test that checks the fallback actually moves (not just
# copies) the file. POSIX-only: EXDEV/LD_PRELOAD have no Windows equivalent
# and do_move()'s fallback is reached differently there.
if (NOT WIN32)
  add_library(force_exdev_rename MODULE testsuite/tools/force_exdev_rename.c)
  set_target_properties(force_exdev_rename PROPERTIES PREFIX "" OUTPUT_NAME "force_exdev_rename")

  add_test(NAME testsuite-rename-exdev-fallback
          COMMAND $<TARGET_FILE:driver> etc/config.test -ftest:single/tests/efuns/rename_exdev.lpc
          WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(testsuite-rename-exdev-fallback PROPERTIES
          ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:force_exdev_rename>"
          PASS_REGULAR_EXPRESSION "Checks succeeded\\."
          FAIL_REGULAR_EXPRESSION "\\[  FAILED  \\]"
          TIMEOUT 120
          LABELS "testsuite")
endif()

# lpcc's pre-parse stages (-E, --tokens) open the source file themselves
# instead of going through find_object(), and used to hand the argument
# straight to open(): a mudlib-absolute path ("/single/void.lpc"), which
# plain lpcc accepts, was looked up at the filesystem root and rejected with
# "cannot open". Both spellings must reach the same file.
add_test(NAME lpcc-stage-absolute-path
        COMMAND $<TARGET_FILE:lpcc> -E etc/config.test /single/void.lpc
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
add_test(NAME lpcc-stage-relative-path
        COMMAND $<TARGET_FILE:lpcc> -E etc/config.test single/void.lpc
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcc-stage-absolute-path lpcc-stage-relative-path PROPERTIES
        PASS_REGULAR_EXPRESSION "void virtual_start"
        FAIL_REGULAR_EXPRESSION "cannot open"
        TIMEOUT 120
        LABELS "tools")

# lpcshell drives the REPL binary itself in script mode against the same
# mudlib: the wrapping it is being tested for (deciding whether typed text
# is an expression or a statement, and reporting what happened) lives in
# C++ in main_lpcshell.cc, so the LPC testsuite above cannot reach it.
# `ctest -L lpcshell` runs just these.
#
# Both assert on OUTPUT rather than exit status -- lpcshell-errors evaluates
# deliberately-failing statements and so exits nonzero by design, and CMake
# ignores the exit code once PASS_REGULAR_EXPRESSION is set.
add_test(NAME lpcshell-eval
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/eval.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-eval PROPERTIES
        PASS_REGULAR_EXPRESSION "EVAL_OK"
        FAIL_REGULAR_EXPRESSION "EVAL_BAD;syntax error"
        TIMEOUT 120
        LABELS "lpcshell")

# The regression guard. A bare expression that error()s must report the
# real message and must NOT be retried in statement form: the retry would
# re-run whatever side effects the expression already had (asserted via
# n=1 -- n=2 means it ran twice) and report a bogus "syntax error,
# unexpected '}'" against the generated wrapper's closing brace, burying
# the real error entirely.
add_test(NAME lpcshell-errors
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/errors.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-errors PROPERTIES
        PASS_REGULAR_EXPRESSION "error: boom"
        FAIL_REGULAR_EXPRESSION "syntax error;n=0;n=2"
        TIMEOUT 120
        LABELS "lpcshell")

# lpcshell predefines __LPCSHELL__ so a mudlib can tell it is being compiled
# for the shell rather than a live driver. It has to be visible by the time
# the MASTER compiles -- early enough to branch on in epilog() -- which is
# why it cannot be a master::flag() call; see single/master.lpc's epilog(),
# which prints this marker under the guard.
add_test(NAME lpcshell-predefine
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/eval.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-predefine PROPERTIES
        PASS_REGULAR_EXPRESSION "LPCSHELL_PREDEFINED"
        TIMEOUT 120
        LABELS "lpcshell")

# Each input is compiled as an object named lpcshell#N. main_lpcshell.cc used
# to hand load_object_from_source() the name WITH a leading slash, which it
# stores verbatim, while object names carry none: file_name(this_object())
# came back as "//lpcshell#N" and find_object() of that found nothing.
add_test(NAME lpcshell-object-name
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/object_name.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-object-name PROPERTIES
        PASS_REGULAR_EXPRESSION "LOOKUP_OK.*SLASH_OK"
        FAIL_REGULAR_EXPRESSION "_BAD"
        TIMEOUT 120
        LABELS "lpcshell")

# Which inputs lpcshell takes for a session-variable declaration
# (MatchSingleDeclaration, main_lpcshell.cc). An assignment to a variable
# whose name begins with a type keyword used to read as a declaration of the
# rest of the name: `interval = 5;` declared and assigned `erval`, leaving
# `interval` at its old value. And `int a = 1, b2 = 2;` used to fail with
# "Undefined variable 'b2'" while still registering `a`; it now runs as a
# statement, so `a` is a local and the last input does not know it. A comma
# inside the initializer's brackets, literals (template literals included)
# or comments is not a separator.
add_test(NAME lpcshell-declarations
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/declarations.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-declarations PROPERTIES
        PASS_REGULAR_EXPRESSION "PREFIX_OK.*POINTER_OK.*NESTED_COMMA_OK.*LITERAL_COMMA_OK.*Undefined variable 'a'"
        FAIL_REGULAR_EXPRESSION "_BAD;Undefined variable 'b2'"
        TIMEOUT 120
        LABELS "lpcshell")

# The eval-cost budget is a one-shot OS timer that only the Linux build has
# (eval_limit.cc), and lpcshell never re-armed it, so the one armed at boot
# kept counting for the whole session:
#   - eval-budget: four inputs of 0.4s each under a 1s limit. They used to
#     share one budget, so the third and fourth failed with "Eval
#     interrupted". Each input now gets a whole budget.
#   - idle-wait: the timer used to expire while the shell was only waiting
#     for input; its signal interrupted the read, which read as end of
#     input, and the shell exited 0 without running what came next.
#   - eval-runaway: the budget is still ENFORCED -- an endless loop is
#     stopped at the limit and the following input still runs.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_test(NAME lpcshell-eval-budget
          COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/eval_budget.lpcs
          WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(lpcshell-eval-budget PROPERTIES
          PASS_REGULAR_EXPRESSION "ONE.*TWO.*THREE.*FOUR"
          FAIL_REGULAR_EXPRESSION "Eval interrupted"
          TIMEOUT 120
          LABELS "lpcshell")

  add_test(NAME lpcshell-idle-wait
          COMMAND sh lpcshell/idle_wait.sh $<TARGET_FILE:lpcshell>
          WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(lpcshell-idle-wait PROPERTIES
          PASS_REGULAR_EXPRESSION "AFTER_WAIT"
          TIMEOUT 120
          LABELS "lpcshell")

  add_test(NAME lpcshell-eval-runaway
          COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/eval_runaway.lpcs
          WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(lpcshell-eval-runaway PROPERTIES
          PASS_REGULAR_EXPRESSION "cost limit reached.*STILL_ALIVE"
          TIMEOUT 120
          LABELS "lpcshell")
endif ()

# Every tool binary that boots the mudlib also predefines __DRIVER_TOOL__,
# the one name a mudlib tests for "not a live driver" whichever tool it is.
# single/master.lpc's epilog() prints this marker under the guard; the
# `testsuite` run above fails on the same marker, which pins that the live
# driver does NOT define it.
add_test(NAME driver-tool-predefine-lpcshell
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/eval.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
add_test(NAME driver-tool-predefine-lpcc
        COMMAND $<TARGET_FILE:lpcc> etc/config.test single/void.lpc
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
add_test(NAME driver-tool-predefine-symbol
        COMMAND $<TARGET_FILE:symbol> etc/config.test single/void.lpc
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(driver-tool-predefine-lpcshell
                     driver-tool-predefine-lpcc
                     driver-tool-predefine-symbol PROPERTIES
        PASS_REGULAR_EXPRESSION "DRIVER_TOOL_PREDEFINED"
        TIMEOUT 120
        LABELS "tools")

# Regression guard for a heap-use-after-free at clean process exit: a
# statement that compiles successfully but produces a warning WITH an
# attached fix-it (compiler_pending_fixits -> Diagnostic::fixits, a
# ScratchVector), and nothing evaluated afterward. compiler_diags (holding
# that Diagnostic) is only ever dropped at the TOP of the next Eval() --
# there is no next call here, so it is still holding it, backed by
# Session::arena, when main() returns and destroys `session`. Without
# Session::~Session() calling compiler_drop_arena_state() first,
# ~ScratchArena() frees the arena's chunks while compiler_diags' elements
# still reference them, and destroying compiler_diags at static-teardown
# (g_compile's) reads freed memory -- confirmed under ASan as a
# heap-use-after-free in Diagnostic::FixIt::~FixIt().
#
# (A warning with only plain ScratchString fields -- no populated
# ScratchVector member such as notes/expansions/fixits/ranges/included_from
# -- would NOT reproduce this: destroying a ScratchString never dereferences
# its own buffer, only a non-empty ScratchVector's destructor walks its
# arena-allocated backing array to destroy each element.)
add_test(NAME lpcshell-warning-at-exit
        COMMAND $<TARGET_FILE:lpcshell> etc/config.test lpcshell/warning_at_exit.lpcs
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/testsuite")
set_tests_properties(lpcshell-warning-at-exit PROPERTIES
        PASS_REGULAR_EXPRESSION "Unknown escape sequence"
        TIMEOUT 120
        LABELS "lpcshell")

# Issue #1395: sys_reload_tls() on a websocket TLS port must present a
# newly written on-disk cert to the next handshake. GTest and the LPC
# suite cannot inspect the peer certificate; this Node+openssl client
# is the gate. Label `websocket` so `ctest -LE testsuite` (CI unit tests)
# still runs it. RESOURCE_LOCK shares the config.test ports with the LPC
# suite. Skipped when node or openssl is missing (Windows CI).
find_program(NODE_EXECUTABLE node)
find_program(OPENSSL_EXECUTABLE openssl)

# End-to-end checks that need a LIVE event loop (the LPC suite runs inside
# master::flag(), where no network event or async completion is serviced):
# UTF-8 split across TCP reads (#1422) and nested async_read callbacks (#1421).
# Label `e2e` so `ctest -LE testsuite` (CI unit tests) still runs it.
if (NODE_EXECUTABLE)
  add_test(NAME e2e-live
          COMMAND "${NODE_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/e2e-live.js"
                  $<TARGET_FILE:driver> "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(e2e-live PROPERTIES
          TIMEOUT 200
          LABELS "e2e"
          RESOURCE_LOCK "fluffos_external_ports")

  if (PACKAGE_DEBUGGER)
    add_test(NAME lpcdbg-live
            COMMAND "${NODE_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/lpcdbg-smoke.js"
                    $<TARGET_FILE:driver> $<TARGET_FILE:lpcdbg> "${CMAKE_SOURCE_DIR}/testsuite")
    set_tests_properties(lpcdbg-live PROPERTIES
            TIMEOUT 120
            LABELS "debugger"
            RESOURCE_LOCK "fluffos_external_ports")
  endif ()
endif ()

if (NODE_EXECUTABLE AND OPENSSL_EXECUTABLE)
  add_test(NAME ws-tls-reload
          COMMAND "${NODE_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/ws-tls-reload.js"
                  $<TARGET_FILE:driver> "${CMAKE_SOURCE_DIR}/testsuite")
  set_tests_properties(ws-tls-reload PROPERTIES
          TIMEOUT 90
          LABELS "websocket"
          RESOURCE_LOCK "fluffos_external_ports")
endif ()

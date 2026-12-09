cmake_minimum_required(VERSION 3.25)
project(kova_sqlite_sanitizers LANGUAGES C CXX)

if(NOT UNIX OR NOT CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$"
            OR NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
  message(FATAL_ERROR "SQLite sanitizer jobs require Unix and GCC or Clang for both C and C++")
endif()

set(SQLITE_SANITIZER "" CACHE STRING "Required sanitizer job: asan-ubsan or tsan")
set_property(CACHE SQLITE_SANITIZER PROPERTY STRINGS asan-ubsan tsan)
if(SQLITE_SANITIZER STREQUAL "asan-ubsan")
  set(sanitizer_flag -fsanitize=address,undefined)
  set(sanitizer_environment
      "ASAN_OPTIONS=halt_on_error=1:abort_on_error=1"
      "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
elseif(SQLITE_SANITIZER STREQUAL "tsan")
  set(sanitizer_flag -fsanitize=thread)
  set(sanitizer_environment "TSAN_OPTIONS=halt_on_error=1:exitcode=66")
else()
  message(FATAL_ERROR "Select exactly one SQLITE_SANITIZER: asan-ubsan or tsan")
endif()

# Use the actual installed runtime, including through a symlinked keelc.
# The bridge below is rebuilt from C; no cached Keel native archive is used.
set(KEEL_RT_LIB "$ENV{KEEL_RT_LIB}" CACHE FILEPATH "Installed libkeel_rt.a")
if(KEEL_RT_LIB)
  # Match scripts/test.sh: resolve relative overrides from the caller's
  # directory before validation or linking from a private build directory.
  file(REAL_PATH "${KEEL_RT_LIB}" runtime_real BASE_DIRECTORY "$ENV{PWD}")
  set(KEEL_RT_LIB "${runtime_real}" CACHE FILEPATH "Installed libkeel_rt.a" FORCE)
else()
  if(DEFINED ENV{KOVA_BIN} AND NOT "$ENV{KOVA_BIN}" STREQUAL "")
    find_program(keelc_path NAMES "$ENV{KOVA_BIN}" REQUIRED)
  elseif(DEFINED ENV{KEELC} AND NOT "$ENV{KEELC}" STREQUAL "")
    find_program(keelc_path NAMES "$ENV{KEELC}" REQUIRED)
  else()
    find_program(keelc_path NAMES kova keelc REQUIRED)
  endif()
  file(REAL_PATH "${keelc_path}" keelc_real)
  get_filename_component(keelc_dir "${keelc_real}" DIRECTORY)
  foreach(candidate "${keelc_dir}/../lib/libkova_rt.a" "${keelc_dir}/libkova_rt.a" "${keelc_dir}/../lib/libkeel_rt.a" "${keelc_dir}/libkeel_rt.a")
    if(EXISTS "${candidate}")
      file(REAL_PATH "${candidate}" runtime_real)
      set(KEEL_RT_LIB "${runtime_real}" CACHE FILEPATH "Installed libkeel_rt.a" FORCE)
      break()
    endif()
  endforeach()
endif()
if(NOT EXISTS "${KEEL_RT_LIB}" OR IS_DIRECTORY "${KEEL_RT_LIB}")
  message(FATAL_ERROR "Cannot find libkeel_rt.a; set KEEL_RT_LIB to the installed runtime archive")
endif()

include(CheckCSourceCompiles)
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "${sanitizer_flag}")
check_c_source_compiles("int main(void) { return 0; }" sanitizer_c_links)
check_cxx_source_compiles("int main() { return 0; }" sanitizer_cxx_links)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT sanitizer_c_links OR NOT sanitizer_cxx_links)
  message(FATAL_ERROR "Both compilers must support linking ${sanitizer_flag}")
endif()

get_filename_component(repo "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
find_package(Threads REQUIRED)
add_library(sqlite_sanitizer_flags INTERFACE)
target_compile_options(sqlite_sanitizer_flags INTERFACE
    ${sanitizer_flag} -fno-sanitize-recover=all -O1 -g
    -fno-omit-frame-pointer -fno-optimize-sibling-calls)
target_link_options(sqlite_sanitizer_flags INTERFACE ${sanitizer_flag})

add_library(sqlite_bridge STATIC "${repo}/x/sqlite/native/rt_sqlite_dyn.c")
set_target_properties(sqlite_bridge PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
target_link_libraries(sqlite_bridge PUBLIC sqlite_sanitizer_flags)
add_library(keel_runtime STATIC IMPORTED)
set_target_properties(keel_runtime PROPERTIES IMPORTED_LOCATION "${KEEL_RT_LIB}")

add_executable(test_rt_sqlite "${repo}/tests/test_rt_sqlite.cpp")
target_compile_features(test_rt_sqlite PRIVATE cxx_std_17)
target_link_libraries(test_rt_sqlite PRIVATE
    sqlite_bridge keel_runtime Threads::Threads ${CMAKE_DL_LIBS})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_libraries(test_rt_sqlite PRIVATE m)
endif()

enable_testing()
add_test(NAME sqlite.${SQLITE_SANITIZER} COMMAND test_rt_sqlite)
# Exit 77 (missing SQLite) must fail this gate, just like any other nonzero exit.
set_tests_properties(sqlite.${SQLITE_SANITIZER} PROPERTIES
    ENVIRONMENT "${sanitizer_environment}" TIMEOUT 180 LABELS "sqlite;${SQLITE_SANITIZER}")

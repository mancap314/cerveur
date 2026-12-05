# CMake build: the cerveur library (static and shared), the demo server, a
# pkg-config file and a CMake package (find_package(cerveur)).
#
#   deploy/fetch_deps.sh                       # llhttp and STC, pinned
#   cmake -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build && cmake --install build --prefix /usr/local
#
# Then, in your project:  find_package(cerveur) + target_link_libraries(app cerveur::cerveur)
# or:                     cc app.c $(pkg-config --cflags --libs cerveur)
# and in the code:        #include <cerveur/server.h>
#
# The whole server is one translation unit (server.c includes src/*.c), built
# once as a library (-DSERVER_NO_MAIN) and once as the demo program.
cmake_minimum_required(VERSION 3.16)
project(cerveur VERSION 0.3.0 LANGUAGES C)

option(CERVEUR_BUILD_SHARED "Build the shared library" ON)
option(CERVEUR_BUILD_STATIC "Build the static library" ON)
option(CERVEUR_BUILD_DEMO "Build the demo server (cerveur-demo)" ON)
option(CERVEUR_TESTS "Build the C tests (ctest)" ON)
option(CERVEUR_YYJSON "The JSON reader, http_json_body() (yyjson, compiled in)" ON)
option(CERVEUR_HARDENING "Hardened compiler and linker flags (release builds; see README)" ON)
option(CERVEUR_DEBUG "Handler debug mode (-DHTTP_DEBUG): poisons the stack before each resume, so a local read after cco_await shows (development only; best with -DCMAKE_BUILD_TYPE=Debug)" OFF)

include(GNUInstallDirs)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)                 # gnu11
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)            # (-O3, which measured best: see server.c)
endif()

foreach(dep llhttp/include/llhttp.h llhttp/src/llhttp.c stc/coroutine.h)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${dep})
    message(FATAL_ERROR "${dep} is missing: run deploy/fetch_deps.sh first")
  endif()
endforeach()

set(LLHTTP_SOURCES llhttp/src/api.c llhttp/src/http.c llhttp/src/llhttp.c)
if(CERVEUR_YYJSON)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/yyjson/yyjson.c)
    message(FATAL_ERROR "yyjson/yyjson.c is missing: run deploy/fetch_deps.sh first (or -DCERVEUR_YYJSON=OFF)")
  endif()
  list(APPEND LLHTTP_SOURCES yyjson/yyjson.c)       # (third-party sources: built without our warnings)
endif()
find_package(Threads REQUIRED)

# Flags every target gets: warnings, and the hardening flags (CI checks the
# binary has them: job "Linux (hardened build, seccomp, systemd)").
set(CERVEUR_WARNINGS -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)
set(CERVEUR_HARDEN_C "")
set(CERVEUR_HARDEN_LD "")
if(CERVEUR_HARDENING AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  list(APPEND CERVEUR_HARDEN_C -fstack-protector-strong)
  if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    list(APPEND CERVEUR_HARDEN_C -D_FORTIFY_SOURCE=3)
  endif()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64")
    list(APPEND CERVEUR_HARDEN_C -fcf-protection)
  endif()
  if(WIN32)
    list(APPEND CERVEUR_HARDEN_LD -Wl,--dynamicbase,--nxcompat,--high-entropy-va)
  else()
    list(APPEND CERVEUR_HARDEN_C -fstack-clash-protection)
    list(APPEND CERVEUR_HARDEN_LD -Wl,-z,relro,-z,now,-z,noexecstack)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)   # (PIE for the demo, PIC for the libraries)
    include(CheckPIESupported)
    check_pie_supported()
  endif()
endif()

function(cerveur_target_setup t)
  target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/llhttp/include)
  target_compile_options(${t} PRIVATE ${CERVEUR_HARDEN_C})
  target_link_options(${t} PRIVATE ${CERVEUR_HARDEN_LD})
  target_link_libraries(${t} PUBLIC Threads::Threads)
  if(CERVEUR_YYJSON)
    target_compile_definitions(${t} PRIVATE HTTP_YYJSON)
  endif()
  if(CERVEUR_DEBUG)
    target_compile_definitions(${t} PRIVATE HTTP_DEBUG)
  endif()
  if(WIN32)
    target_link_libraries(${t} PUBLIC ws2_32)
  endif()
endfunction()
# warnings for cerveur's own code, not llhttp's
set_source_files_properties(server.c PROPERTIES COMPILE_OPTIONS "${CERVEUR_WARNINGS}")

set(CERVEUR_LIB_TARGETS "")
foreach(kind STATIC SHARED)
  if(NOT CERVEUR_BUILD_${kind})
    continue()
  endif()
  string(TOLOWER ${kind} k)
  set(t cerveur_${k})
  add_library(${t} ${kind} server.c ${LLHTTP_SOURCES})
  cerveur_target_setup(${t})
  target_compile_definitions(${t} PRIVATE SERVER_NO_MAIN)
  target_include_directories(${t} INTERFACE $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
  set_target_properties(${t} PROPERTIES OUTPUT_NAME cerveur EXPORT_NAME ${k})
  if(kind STREQUAL "SHARED")
    # before 1.0, a minor version may change the API: the soname follows it
    set_target_properties(${t} PROPERTIES VERSION ${PROJECT_VERSION}
                          SOVERSION ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR})
    if(WIN32)
      # llhttp marks its functions dllexport, which turns off MinGW's export
      # of everything else: ask for all of them
      target_link_options(${t} PRIVATE -Wl,--export-all-symbols)
    endif()
  endif()
  list(APPEND CERVEUR_LIB_TARGETS ${t})
endforeach()
if(NOT CERVEUR_LIB_TARGETS)
  message(FATAL_ERROR "nothing to build: turn on CERVEUR_BUILD_SHARED or CERVEUR_BUILD_STATIC")
endif()
# cerveur::cerveur: the shared library if built, else the static one
list(GET CERVEUR_LIB_TARGETS -1 CERVEUR_DEFAULT_LIB)
add_library(cerveur INTERFACE)
target_link_libraries(cerveur INTERFACE ${CERVEUR_DEFAULT_LIB})
add_library(cerveur::cerveur ALIAS cerveur)

if(CERVEUR_BUILD_DEMO)
  add_executable(cerveur-demo server.c ${LLHTTP_SOURCES})
  cerveur_target_setup(cerveur-demo)
  install(TARGETS cerveur-demo RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# The C tests (in-process test client): ctest
if(CERVEUR_TESTS)
  enable_testing()
  add_executable(cerveur-test-unit tests/test_unit.c)
  target_link_libraries(cerveur-test-unit PRIVATE ${CERVEUR_DEFAULT_LIB})
  target_compile_options(cerveur-test-unit PRIVATE ${CERVEUR_WARNINGS})
  if(CERVEUR_YYJSON)
    target_compile_definitions(cerveur-test-unit PRIVATE HTTP_YYJSON)
  endif()
  add_test(NAME unit COMMAND cerveur-test-unit)
endif()

# ---- install: libraries, headers, CMake package, pkg-config ----
install(TARGETS ${CERVEUR_LIB_TARGETS} cerveur EXPORT cerveurTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES server.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cerveur)
install(FILES stc/coroutine.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cerveur/stc)
if(CERVEUR_YYJSON)
  install(FILES yyjson/yyjson.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/cerveur)   # <cerveur/yyjson.h>
endif()
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/cerveur)

include(CMakePackageConfigHelpers)
install(EXPORT cerveurTargets NAMESPACE cerveur:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cerveur)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/cerveurConfig.cmake.in
"@PACKAGE_INIT@
include(CMakeFindDependencyMacro)
find_dependency(Threads)
include(\"\${CMAKE_CURRENT_LIST_DIR}/cerveurTargets.cmake\")
")
configure_package_config_file(${CMAKE_CURRENT_BINARY_DIR}/cerveurConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/cerveurConfig.cmake INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cerveur)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/cerveurConfigVersion.cmake
  COMPATIBILITY SameMinorVersion)          # (before 1.0: minor versions may break the API)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cerveurConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/cerveurConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cerveur)

if(WIN32)
  set(CERVEUR_PC_LIBS_PRIVATE "-pthread -lws2_32")
else()
  set(CERVEUR_PC_LIBS_PRIVATE "-pthread")
endif()
# The .pc file finds the prefix from its own place (${pcfiledir}), so it stays
# right with `cmake --install --prefix` and when the tree is moved
file(RELATIVE_PATH CERVEUR_PC_PREFIX "/root/${CMAKE_INSTALL_LIBDIR}/pkgconfig" "/root")
string(REGEX REPLACE "/$" "" CERVEUR_PC_PREFIX "${CERVEUR_PC_PREFIX}")
configure_file(deploy/cerveur.pc.in ${CMAKE_CURRENT_BINARY_DIR}/cerveur.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cerveur.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)

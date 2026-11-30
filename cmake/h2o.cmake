# h2o (https://github.com/h2o/h2o), crocket's wire engine: HTTP/1.1, HTTP/2 and
# TLS, built from h2o's own CMake as the static library libh2o-evloop.
#
# h2o has had no release tag since 2.2.6 (2019); Fastly ships its master branch,
# so crocket pins a master commit. To move to the newest h2o:
#
#   ./dev h2o-update            # latest master
#   ./dev h2o-update <ref>      # a branch, tag or commit
#
# rewrites the two lines below, then builds and runs the full test suite. To
# build offline, point FETCHCONTENT_SOURCE_DIR_H2O at an h2o checkout.
set(CROCKET_H2O_COMMIT 8c95f0682c3ff573c8ab6451ed3587b82eb15a4d)  # 2026-10-24
set(CROCKET_H2O_SHA256 2a30ed60b7d1a32572da188eef11570c7e402383ae2969fd9bec5ccb5aee4c4c)

include(FetchContent)

# h2o's options are plain variables inside this block, so they reach h2o's
# option() calls without becoming cache entries in crocket's (or a consumer's)
# build. Everything crocket does not use is off: mruby, QUIC/HTTP/3 extras,
# compression codecs, io_uring, dtrace and the shared library.
block(SCOPE_FOR VARIABLES)
  set(BUILD_SHARED_LIBS OFF)
  set(WITHOUT_LIBS OFF)
  set(DISABLE_LIBUV ON)
  set(WITH_MRUBY OFF)
  set(WITH_CCACHE OFF)  # crocket's own compiler launcher applies instead
  set(WITH_DTRACE OFF)
  set(WITH_FUSION OFF)
  set(WITH_KTLS OFF)
  set(WITH_AEGIS OFF)
  set(WITH_IO_URING OFF)
  set(WITH_BROTLI OFF)
  set(WITH_ZSTD OFF)
  set(WITH_MPTCP OFF)
  # Optional packages h2o would pick up if installed; crocket uses none of them.
  set(CMAKE_DISABLE_FIND_PACKAGE_LIBUV TRUE)
  set(CMAKE_DISABLE_FIND_PACKAGE_WSLAY TRUE)
  set(CMAKE_DISABLE_FIND_PACKAGE_aegis TRUE)
  # h2o puts -g3 (debug info with every macro) first in its C flags; a later -g
  # wins and keeps libh2o-evloop's debug info to the normal size. Its warnings
  # (mostly variables used only by asserts in release builds) are not ours to fix.
  # Per-function sections let an application linking with -Wl,--gc-sections drop
  # the parts of h2o crocket never calls (HTTP/3, proxying, h2o's file handler).
  string(APPEND CMAKE_C_FLAGS " -g -w -ffunction-sections -fdata-sections")
  # h2o answers a request with more headers than this itself (400, connection
  # closed). Above crocket's Config::limits.max_header_count, so crocket sends
  # the 431 instead. Code including h2o.h gets the same value (below).
  string(APPEND CMAKE_C_FLAGS " -DH2O_MAX_HEADERS=128")
  # h2o's HTTP/1 close is immediate (`/* TODO use lingering close */` in
  # lib/http1.c). Unread request bytes still in the kernel turn that close into
  # a TCP reset. cmake/h2o-lingering-close.patch half-closes and discards them
  # for http1.lingering_timeout, which crocket sets from timeouts.linger.
  # The apply step uses git apply, or CMake itself when git is not installed.
  # It does not call patch(1). Re-applying (a reconfigure, or a source dir that
  # already has the patch) is success. A pin that moves the surrounding lines
  # will fail here; refresh the patch in the same commit as the new
  # CROCKET_H2O_COMMIT.
  FetchContent_Declare(h2o
    URL https://github.com/h2o/h2o/archive/${CROCKET_H2O_COMMIT}.tar.gz
    URL_HASH SHA256=${CROCKET_H2O_SHA256}
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH=${CMAKE_CURRENT_SOURCE_DIR}/cmake/h2o-lingering-close.patch
                  -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply-h2o-patch.cmake
    EXCLUDE_FROM_ALL
    SYSTEM)
  # h2o installs a standalone server, headers, man pages and pkg-config files.
  # None of that belongs in a crocket prefix. The variable is scoped to this
  # block, so crocket's own install() rules still run. The parent install
  # script still includes h2o's cmake_install.cmake, so a stub is written below.
  set(CMAKE_SKIP_INSTALL_RULES TRUE)
  FetchContent_MakeAvailable(h2o)
endblock()
FetchContent_GetProperties(h2o)
file(WRITE "${h2o_BINARY_DIR}/cmake_install.cmake"
  "# crocket installs libh2o-evloop itself. h2o's install rules are not used.\n")

# h2o declares its include directories per directory, not on libh2o-evloop, and
# compiles the library with H2O_USE_LIBUV=0. Code that includes h2o.h needs the
# same, or its structs would not match the library's.
set(CROCKET_H2O_INCLUDE_DIRS
  ${h2o_SOURCE_DIR}/include
  ${h2o_SOURCE_DIR}/deps/picotls/include
  ${h2o_SOURCE_DIR}/deps/quicly/include)
set(CROCKET_H2O_DEFINITIONS H2O_USE_LIBUV=0 H2O_MAX_HEADERS=128)

# picotls and quicly are compiled into libh2o-evloop. There is no upstream
# CMake package for this pin and these flags, so an installed crocket does not
# find_package(h2o): it ships this static library and links it privately.
# h2o records OpenSSL and zlib as absolute paths from the configure machine.
# This build keeps that link line. The installed package names imported targets
# instead, and crocketConfig.cmake finds OpenSSL, zlib and Threads.
get_target_property(_crocket_h2o_libs libh2o-evloop INTERFACE_LINK_LIBRARIES)
if(NOT _crocket_h2o_libs)
  get_target_property(_crocket_h2o_libs libh2o-evloop LINK_LIBRARIES)
endif()
if(NOT _crocket_h2o_libs)
  message(FATAL_ERROR
    "crocket: libh2o-evloop has no link libraries, so an install would drop OpenSSL and zlib")
endif()
# Those find_package calls create OpenSSL::SSL, ZLIB::ZLIB and Threads::Threads
# inside h2o's directory, so the names are not targets here. The installed
# interface names them anyway. crocketConfig.cmake finds the packages before
# it loads the exported targets, which is where the imported targets exist.
set(_crocket_h2o_install
  "$<INSTALL_INTERFACE:OpenSSL::SSL>"
  "$<INSTALL_INTERFACE:OpenSSL::Crypto>"
  "$<INSTALL_INTERFACE:ZLIB::ZLIB>"
  "$<INSTALL_INTERFACE:Threads::Threads>"
  "$<INSTALL_INTERFACE:m>")
if(CMAKE_DL_LIBS)
  list(APPEND _crocket_h2o_install "$<INSTALL_INTERFACE:${CMAKE_DL_LIBS}>")
endif()
set_property(TARGET libh2o-evloop PROPERTY INTERFACE_LINK_LIBRARIES
  "$<BUILD_INTERFACE:${_crocket_h2o_libs}>"
  ${_crocket_h2o_install})
# OpenSSL's include directory is how h2o.h finds its headers. Consumers never
# include h2o.h, so the installed target does not publish it.
get_target_property(_crocket_h2o_inc libh2o-evloop INTERFACE_INCLUDE_DIRECTORIES)
if(_crocket_h2o_inc)
  set_property(TARGET libh2o-evloop PROPERTY INTERFACE_INCLUDE_DIRECTORIES
    "$<BUILD_INTERFACE:${_crocket_h2o_inc}>")
endif()
# Exported as crocket::h2o-evloop. Not a public component: only the link
# interface of the static library needs it.
set_target_properties(libh2o-evloop PROPERTIES EXPORT_NAME h2o-evloop)

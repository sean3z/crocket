# A project that uses crocket the way an application would.
#
# tests/consumer.cmake configures it with FetchContent (CROCKET_SOURCE_DIR).
# .github/workflows/consumer.yml installs crocket and configures this same
# project with find_package (no CROCKET_SOURCE_DIR). Neither path sets a C++
# standard: linking crocket must be enough.
cmake_minimum_required(VERSION 3.28)
project(crocket_consumer CXX)

option(CROCKET_REQUIRE_PG "find_package the pg component and link crocket::pg" OFF)
option(CROCKET_REQUIRE_EXTRAS "find_package the client and auth components" OFF)

if(CROCKET_SOURCE_DIR)
  include(FetchContent)
  FetchContent_Declare(crocket SOURCE_DIR ${CROCKET_SOURCE_DIR})
  FetchContent_MakeAvailable(crocket)

  # crocket's own tests, examples and settings stay out of the consumer's build.
  foreach(t crocket_acceptance crocket_hello crocket_serve)
    if(TARGET ${t})
      message(FATAL_ERROR "crocket leaked target ${t} into the consumer")
    endif()
  endforeach()
  foreach(v WITH_MRUBY WITHOUT_LIBS DISABLE_LIBUV BUILD_SHARED_LIBS CROCKET_LINKER_lld_WORKS CROCKET_LINKER_mold_WORKS)
    if(DEFINED CACHE{${v}})
      message(FATAL_ERROR "crocket leaked cache entry ${v} into the consumer")
    endif()
  endforeach()
else()
  set(_crocket_components)
  if(CROCKET_REQUIRE_PG)
    list(APPEND _crocket_components pg)
  endif()
  if(CROCKET_REQUIRE_EXTRAS)
    list(APPEND _crocket_components client auth)
  endif()
  if(_crocket_components)
    find_package(crocket CONFIG REQUIRED COMPONENTS ${_crocket_components})
  else()
    find_package(crocket CONFIG REQUIRED)
  endif()
endif()

if(NOT TARGET crocket::crocket)
  message(FATAL_ERROR "crocket::crocket was not defined")
endif()

# The installed (and the in-tree) target publishes the compile requirements.
get_target_property(_crocket_features crocket::crocket INTERFACE_COMPILE_FEATURES)
if(NOT "cxx_std_26" IN_LIST _crocket_features)
  message(FATAL_ERROR
    "crocket::crocket INTERFACE_COMPILE_FEATURES is '${_crocket_features}', expected cxx_std_26")
endif()
get_target_property(_crocket_options crocket::crocket INTERFACE_COMPILE_OPTIONS)
if(NOT _crocket_options MATCHES "freflection")
  message(FATAL_ERROR
    "crocket::crocket does not publish -freflection (INTERFACE_COMPILE_OPTIONS: ${_crocket_options})")
endif()
if(_crocket_options MATCHES "fexpansion-statements|fannotation-attributes|fparameter-reflection")
  message(FATAL_ERROR
    "crocket::crocket publishes clang reflection flags (INTERFACE_COMPILE_OPTIONS: ${_crocket_options})")
endif()

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE crocket::crocket)

if(CROCKET_REQUIRE_PG)
  if(NOT TARGET crocket::pg)
    message(FATAL_ERROR "crocket::pg was required but is missing")
  endif()
  add_executable(consumer_pg pg.cpp)
  target_link_libraries(consumer_pg PRIVATE crocket::pg)
endif()
if(CROCKET_REQUIRE_EXTRAS)
  if(NOT TARGET crocket::client)
    message(FATAL_ERROR "crocket::client was required but is missing")
  endif()
  if(NOT TARGET crocket::auth)
    message(FATAL_ERROR "crocket::auth was required but is missing")
  endif()
endif()

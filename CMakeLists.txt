# Copyright (c) 2026 MariaDB Foundation
# Copyright (c) 2026 Frederic Descamps
# SPDX-License-Identifier: GPL-2.0-only

cmake_minimum_required(VERSION 3.16)

# Supports both MySQL's components/ tree and an independent development build.
if(NOT COMMAND MYSQL_ADD_COMPONENT)
  project(mysql_component_marina VERSION 0.2.1 LANGUAGES CXX)
  option(MARINA_BUILD_COMPONENT "Build the MySQL component" ON)
  set(MYSQL_SOURCE_DIR "" CACHE PATH "MySQL source tree (matching the target server)")
  set(MYSQL_BUILD_DIR "" CACHE PATH "Configured MySQL build tree, for generated headers")
  set(MYSQL_INCLUDE_DIR "" CACHE PATH "Installed MySQL server development headers")
else()
  set(MYSQL_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
  set(MARINA_BUILD_COMPONENT ON)
endif()

find_package(CURL 7.61 REQUIRED)
find_package(LibArchive REQUIRED)
find_package(OpenSSL 1.1.1 REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)
find_path(RAPIDJSON_INCLUDE_DIR rapidjson/document.h
  HINTS "${MYSQL_SOURCE_DIR}/extra/rapidjson/include")
if(NOT RAPIDJSON_INCLUDE_DIR)
  message(FATAL_ERROR "RapidJSON headers are required (or set MYSQL_SOURCE_DIR)")
endif()

set(MARINA_LIBS CURL::libcurl LibArchive::LibArchive OpenSSL::Crypto Threads::Threads)
# Only the traditional-plugin adapter uses the server API outside the component guard.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/marina_plugin_loader.cc
  PROPERTIES COMPILE_OPTIONS "-UMYSQL_COMPONENT")
if(MARINA_BUILD_COMPONENT)
  if(NOT EXISTS "${MYSQL_SOURCE_DIR}/sql/sql_plugin.h")
    message(FATAL_ERROR "MYSQL_SOURCE_DIR must contain matching MySQL sql/sql_plugin.h for traditional plugin support")
  endif()
  if(COMMAND MYSQL_ADD_COMPONENT)
    include_directories(SYSTEM "${RAPIDJSON_INCLUDE_DIR}")
    # Keep the private plugin adapter outside the MYSQL_COMPONENT header guard.
    MYSQL_ADD_COMPONENT(marina component_marina.cc marina_core.cc marina_plugin_loader.cc
      MODULE_ONLY LINK_LIBRARIES ${MARINA_LIBS})
  else()
    find_path(MARINA_MYSQL_INCLUDE mysql/components/component_implementation.h
      HINTS "${MYSQL_INCLUDE_DIR}" "${MYSQL_SOURCE_DIR}/include")
    find_path(MARINA_MYSQL_CONFIG my_config.h
      HINTS "${MYSQL_BUILD_DIR}/include" "${MYSQL_BUILD_DIR}" "${MYSQL_INCLUDE_DIR}")
    find_path(MARINA_MYSQL_ERRORS mysqld_error.h
      HINTS "${MYSQL_BUILD_DIR}/include" "${MYSQL_INCLUDE_DIR}" "${MYSQL_SOURCE_DIR}/include")
    if(NOT MARINA_MYSQL_INCLUDE OR NOT MARINA_MYSQL_CONFIG OR NOT MARINA_MYSQL_ERRORS)
      message(FATAL_ERROR "Set MYSQL_SOURCE_DIR and MYSQL_BUILD_DIR, or MYSQL_INCLUDE_DIR to server development headers")
    endif()
    add_library(component_marina MODULE component_marina.cc marina_core.cc marina_plugin_loader.cc)
    set_target_properties(component_marina PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    target_compile_definitions(component_marina PRIVATE MYSQL_COMPONENT)
    target_include_directories(component_marina SYSTEM PRIVATE
      "${MYSQL_SOURCE_DIR}" "${MARINA_MYSQL_INCLUDE}" "${MARINA_MYSQL_CONFIG}" "${MARINA_MYSQL_ERRORS}"
      "${RAPIDJSON_INCLUDE_DIR}")
    target_link_libraries(component_marina PRIVATE ${MARINA_LIBS})
    target_compile_features(component_marina PRIVATE cxx_std_17)
    target_compile_options(component_marina PRIVATE -Wall -Wextra)
    install(TARGETS component_marina LIBRARY DESTINATION lib/mysql/plugin)
  endif()
endif()

# GNU unique symbols pin a library in memory and prevent a clean unload/reload.
if(TARGET component_marina AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(component_marina PRIVATE -fno-gnu-unique)
endif()

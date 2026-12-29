# SPDX-License-Identifier: AGPL-3.0-only
# Bundled zim-search crate: ZIM archive reader with BM25 and vector search.

cmake_minimum_required(VERSION 3.20)

if(NOT TARGET marmel_lib)
    find_package(Threads REQUIRED)
    find_package(CURL REQUIRED)
    find_package(ZLIB REQUIRED)
    find_package(LibLZMA REQUIRED)
    if(NOT TARGET marmel::zstd)
        find_path(ZSTD_INCLUDE_DIR NAMES zstd.h REQUIRED)
        find_library(ZSTD_LIBRARY NAMES zstd REQUIRED)
        add_library(zim_search_zstd_iface INTERFACE)
        target_include_directories(zim_search_zstd_iface INTERFACE "${ZSTD_INCLUDE_DIR}")
        target_link_libraries(zim_search_zstd_iface INTERFACE "${ZSTD_LIBRARY}")
        add_library(marmel::zstd ALIAS zim_search_zstd_iface)
    endif()
endif()

set(ZIM_SEARCH_SOURCES
    src/archive.cpp
    src/extract.cpp
    src/index.cpp
    src/search_manager.cpp
    src/mcp_server.cpp
    src/http_server.cpp
)

add_library(zim_search_lib STATIC ${ZIM_SEARCH_SOURCES})

target_include_directories(zim_search_lib
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(zim_search_lib
    PUBLIC
        marmel_lib
        ZLIB::ZLIB
        LibLZMA::LibLZMA
        marmel::zstd
        CURL::libcurl
        Threads::Threads
)

add_executable(zim-search apps/zim_search_main.cpp)
target_link_libraries(zim-search PRIVATE zim_search_lib)

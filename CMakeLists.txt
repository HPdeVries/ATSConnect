# ATS Connect firmware -- see README.md.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# version.txt holds the version; the build time is appended so two builds of
# the same version can be told apart.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/version.txt" ATS_BASE_VER)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/version.txt")
string(TIMESTAMP ATS_BUILD_STAMP "%Y%m%d.%H%M")
set(PROJECT_VER "${ATS_BASE_VER}+${ATS_BUILD_STAMP}")

project(ats_connect)

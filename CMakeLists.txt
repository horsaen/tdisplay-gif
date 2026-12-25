cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Trim the build to the components main depends on (keeps build dir small).
idf_build_set_property(MINIMAL_BUILD ON)
project(tdisplay_gif)
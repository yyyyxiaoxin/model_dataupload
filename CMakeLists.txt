cmake_minimum_required(VERSION 3.16)
if(NOT DEFINED GLOVE_HAND)
    set(GLOVE_HAND "left" CACHE STRING "Glove role: left or right")
endif()
option(GLOVE_VALIDATE_CAPTURE "Stream captures to the recorder without running inference" OFF)

set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(glove_model_test)

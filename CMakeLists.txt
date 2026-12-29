# Copyright (c) 2017, Insomniac Games
#
# All rights reserved.
# 
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
# 
# Redistributions of source code must retain the above copyright notice, this
# list of conditions and the following disclaimer.
# 
# Redistributions in binary form must reproduce the above copyright notice, this
# list of conditions and the following disclaimer in the documentation and/or
# other materials provided with the distribution.
# 
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
# ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
# WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
# DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
# FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
# DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
# SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
# CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
# OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

cmake_minimum_required(VERSION 3.16)

project(CacheSim VERSION 2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

if (MSVC)
  # Release builds also get PDB files: the reports need symbols and source lines.
  add_compile_options($<$<CONFIG:Release>:/Zi>)
  add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
endif ()

option(CACHESIM_BUILD_UI "Build the Qt UI when Qt 5 is available" ON)
option(CACHESIM_BUILD_TESTS "Build the unit tests (needs the googletest submodule)" ON)
option(CACHESIM_BUILD_EXAMPLES "Build the example programs" ON)
set(CACHESIM_RAYLIB_DIR "" CACHE PATH "Root of a raylib source tree. When set, the raylib examples are built.")

add_subdirectory(udis86)
add_subdirectory(CacheSim)
add_subdirectory(Analysis)
add_subdirectory(Tools)

if (CACHESIM_BUILD_UI)
  find_package(Qt5 COMPONENTS Widgets QUIET)
  if (Qt5_FOUND)
    add_subdirectory(UI)
  else ()
    message(STATUS "Qt 5 not found: CacheSimUI is not built")
  endif ()
endif ()

enable_testing()

if (CACHESIM_BUILD_TESTS)
  if (EXISTS "${CMAKE_SOURCE_DIR}/googletest/googletest/src/gtest-all.cc")
    add_subdirectory(UnitTest)
    add_test(NAME UnitTests COMMAND CacheSimUnitTest)
  else ()
    message(STATUS "googletest submodule not found: unit tests are not built")
  endif ()
endif ()

if (CACHESIM_BUILD_EXAMPLES)
  add_subdirectory(Examples)

  # Golden tests: capture the layout patterns and compare the utilization with the expected ranges.
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if (Python3_FOUND)
    # The models are the names in the rows of kCacheProfiles, so each new profile gets the tests.
    set(CACHE_PROFILES_FILE "${CMAKE_SOURCE_DIR}/CacheSim/CacheProfiles.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CACHE_PROFILES_FILE}")
    file(STRINGS "${CACHE_PROFILES_FILE}" CACHE_PROFILE_ROWS REGEX "{ CachePreset::k[A-Za-z0-9_]+, \"")
    set(CACHE_MODELS "")
    foreach (row IN LISTS CACHE_PROFILE_ROWS)
      string(REGEX REPLACE "^[^\"]*\"([^\"]+)\".*$" "\\1" model "${row}")
      list(APPEND CACHE_MODELS "${model}")
    endforeach ()
    list(LENGTH CACHE_MODELS CACHE_MODEL_COUNT)
    if (CACHE_MODEL_COUNT EQUAL 0)
      message(FATAL_ERROR "No rows of kCacheProfiles found in ${CACHE_PROFILES_FILE}")
    endif ()
    message(STATUS "Golden tests for the CPU models: ${CACHE_MODELS}")

    foreach (model IN LISTS CACHE_MODELS)
      add_test(NAME LayoutPatterns_${model}
        COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/golden_test.py"
          $<TARGET_FILE:LayoutPatterns> $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden" ${model})
      add_test(NAME EdgeCases_${model}
        COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/golden_test.py"
          $<TARGET_FILE:EdgeCases> $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden" ${model})
      # Cache checks: exact counts of programs whose accesses are known.
      foreach (check CheckBasic CheckCacheModel CheckSharedArray)
        add_test(NAME ${check}_${model}
          COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/golden_test.py"
            $<TARGET_FILE:${check}> $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden" ${model})
      endforeach ()
    endforeach ()

    # Compare tests: capture one program two times, then check the compare report of the captures.
    add_test(NAME Compare_LayoutPatterns_repeat
      COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/compare_test.py"
        $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden/compare_repeat"
        "${CMAKE_SOURCE_DIR}/Tools/CompareChecks/LayoutPatterns_repeat.json" jaguar $<TARGET_FILE:LayoutPatterns>
        "--base=" "--current=")

    # The swarm example exists only when CACHESIM_RAYLIB_DIR is set. Each layout gets its own work
    # directory because the capture name comes from the program name and the model.
    if (TARGET RaylibSwarm)
      foreach (layout aos soa split)
        add_test(NAME RaylibSwarm_${layout}
          COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/golden_test.py"
            $<TARGET_FILE:RaylibSwarm> $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden/swarm_${layout}" jaguar
            --headless --layout ${layout} --frames 22 --capture-frame 20)
      endforeach ()
      add_test(NAME Compare_RaylibSwarm_aos_to_split
        COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/Tools/compare_test.py"
          $<TARGET_FILE:CacheSimReport> "${CMAKE_BINARY_DIR}/golden/compare_swarm"
          "${CMAKE_SOURCE_DIR}/Tools/CompareChecks/RaylibSwarm_aos_to_split.json" jaguar $<TARGET_FILE:RaylibSwarm>
          "--base=--headless --layout aos --frames 22 --capture-frame 20"
          "--current=--headless --layout split --frames 22 --capture-frame 20")
    endif ()
  endif ()
endif ()

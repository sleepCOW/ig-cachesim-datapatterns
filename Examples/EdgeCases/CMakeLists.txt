add_executable(EdgeCases
  EdgeCases.cpp)

target_include_directories(EdgeCases
  PRIVATE "${CMAKE_SOURCE_DIR}"
)

add_dependencies(EdgeCases CacheSim)

if (UNIX)
  target_compile_options(EdgeCases PRIVATE -g -pthread)
  target_link_libraries(EdgeCases LINK_PRIVATE dl pthread)
endif (UNIX)

set_target_properties(EdgeCases PROPERTIES FOLDER "Examples")

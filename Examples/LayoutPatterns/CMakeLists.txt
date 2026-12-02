add_executable(LayoutPatterns
  LayoutPatterns.cpp)

target_include_directories(LayoutPatterns
  PRIVATE "${CMAKE_SOURCE_DIR}"
)

add_dependencies(LayoutPatterns CacheSim)

if (UNIX)
  target_compile_options(LayoutPatterns PRIVATE -g -pthread)
  target_link_libraries(LayoutPatterns LINK_PRIVATE dl pthread)
endif (UNIX)

set_target_properties(LayoutPatterns PROPERTIES FOLDER "Examples")

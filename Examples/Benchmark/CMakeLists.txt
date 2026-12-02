add_executable(Benchmark
  Benchmark.cpp)

target_include_directories(Benchmark
  PRIVATE "${CMAKE_SOURCE_DIR}"
)

add_dependencies(Benchmark CacheSim)

if (UNIX)
  target_compile_options(Benchmark PRIVATE -g -pthread)
  target_link_libraries(Benchmark LINK_PRIVATE dl pthread)
endif (UNIX)

set_target_properties(Benchmark PROPERTIES FOLDER "Examples")

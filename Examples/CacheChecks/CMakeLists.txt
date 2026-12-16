# Cache checks: programs whose memory accesses are known exactly. Each program writes the expected
# values next to its capture, and CTest compares them (see Tools/check_expected.py).
foreach (check CheckBasic CheckCacheModel CheckSharedArray)
  add_executable(${check} ${check}.cpp CacheCheck.h)

  target_include_directories(${check}
    PRIVATE "${CMAKE_SOURCE_DIR}"
  )

  add_dependencies(${check} CacheSim)

  if (MSVC)
    # The checked functions must not read a security cookie, and the linker must not merge
    # functions with the same code: each function has its own counts.
    target_compile_options(${check} PRIVATE /GS-)
    target_compile_definitions(${check} PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_link_options(${check} PRIVATE /OPT:NOICF)
  endif ()

  if (UNIX)
    target_compile_options(${check} PRIVATE -g -pthread)
    target_link_libraries(${check} LINK_PRIVATE dl pthread)
  endif ()

  set_target_properties(${check} PROPERTIES FOLDER "Examples/CacheChecks")
endforeach ()

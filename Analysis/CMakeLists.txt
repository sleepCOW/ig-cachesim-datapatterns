# Qt-free analysis of capture files: reader, symbols, aggregation and reports.
set(ANALYSIS_SOURCES
  CaptureFile.cpp
  CaptureFile.h
  Format.h
  HtmlReport.cpp
  Json.h
  Model.cpp
  Model.h
  Report.cpp
  Report.h
  Symbols.h
)

if (WIN32)
  list(APPEND ANALYSIS_SOURCES SymbolsWindows.cpp)
else ()
  list(APPEND ANALYSIS_SOURCES SymbolsLinux.cpp)
endif ()

add_library(CacheSimAnalysis STATIC ${ANALYSIS_SOURCES})
target_include_directories(CacheSimAnalysis PUBLIC "${CMAKE_SOURCE_DIR}")

if (MSVC)
  target_compile_definitions(CacheSimAnalysis PUBLIC "_CRT_SECURE_NO_WARNINGS" "NOMINMAX")
  target_compile_options(CacheSimAnalysis PRIVATE "/W4" "/utf-8")
  target_link_libraries(CacheSimAnalysis PUBLIC dbghelp)
endif ()

set_target_properties(CacheSimAnalysis PROPERTIES FOLDER "Analysis")

# CacheSimVTune.dll needs the ITT API of Intel VTune Profiler: include/ittnotify.h and lib64/libittnotify.lib.
# Tools/Counters/Intel/README.md tells where to get VTune Profiler.
set(CACHESIM_VTUNE_DIR "C:/Program Files (x86)/Intel/oneAPI/vtune/latest" CACHE PATH "Install folder of Intel VTune Profiler")

if (WIN32 AND EXISTS "${CACHESIM_VTUNE_DIR}/include/ittnotify.h" AND EXISTS "${CACHESIM_VTUNE_DIR}/lib64/libittnotify.lib")
	add_library(CacheSimVTune SHARED CacheSimVTune.cpp)
	target_include_directories(CacheSimVTune PRIVATE "${CACHESIM_VTUNE_DIR}/include")
	target_link_libraries(CacheSimVTune PRIVATE "${CACHESIM_VTUNE_DIR}/lib64/libittnotify.lib")
else()
	message(STATUS "Intel VTune Profiler not found in ${CACHESIM_VTUNE_DIR}: CacheSimVTune.dll is not built. See Tools/Counters/Intel/README.md.")
endif()

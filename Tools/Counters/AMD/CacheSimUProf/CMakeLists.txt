# CacheSimUProf.dll needs the SDK of AMD uProf (Windows): include/AMDProfileController.h and
# lib/x64/AMDProfileController.lib. The SDK library uses the dynamic CRT (/MD).
# Tools/Counters/AMD/README.md tells where to get AMD uProf.
set(CACHESIM_UPROF_DIR "C:/Program Files/AMD/AMDuProf" CACHE PATH "Install folder of AMD uProf")

if (WIN32 AND EXISTS "${CACHESIM_UPROF_DIR}/include/AMDProfileController.h")
	add_library(CacheSimUProf SHARED CacheSimUProf.cpp)
	target_include_directories(CacheSimUProf PRIVATE "${CACHESIM_UPROF_DIR}/include")
	target_link_libraries(CacheSimUProf PRIVATE "${CACHESIM_UPROF_DIR}/lib/x64/AMDProfileController.lib")
	set_property(TARGET CacheSimUProf PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
else()
	message(STATUS "AMD uProf SDK not found in ${CACHESIM_UPROF_DIR}: CacheSimUProf.dll is not built. See Tools/Counters/AMD/README.md.")
endif()

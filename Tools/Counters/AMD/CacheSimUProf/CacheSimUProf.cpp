// CacheSimUProf.dll: resumes and pauses an AMD uProf CPU collection for a program that does not link the uProf SDK.
// The counter scopes of the Unreal hooks load it at run time (-CacheSimCountersUProf). The collection must start
// paused: AMDuProfCLI collect --start-paused ... <program>. The SDK finds the collection through the parent process,
// so AMDuProfCLI must start the program itself.

#include "AMDProfileController.h"

extern "C" __declspec(dllexport) int CacheSimUProf_Resume()
{
	return amdProfileResume() ? 1 : 0;
}

extern "C" __declspec(dllexport) int CacheSimUProf_Pause()
{
	return amdProfilePause() ? 1 : 0;
}

extern "C" __declspec(dllexport) int CacheSimUProf_LastError()
{
	return amdGetLastProfileError();
}

// CacheSim capture hooks for Unreal Engine. This file comes from Integrations/Unreal of the CacheSim
// repository. Docs/Unreal.md of that repository tells how to install and use it.

#pragma once

#include "CoreTypes.h"

/**
 * Export macro of the module that contains CacheSimCapture.cpp. The default is right for Core.
 * In a game module, set it to the export macro of that module, for example MYGAME_API.
 */
#ifndef CACHESIM_API
#define CACHESIM_API CORE_API
#endif

namespace UE::CacheSim
{
	/** True when -CacheSim is on the command line and CacheSim.dll is loaded. */
	CACHESIM_API bool IsEnabled();

	/**
	 * Starts a capture. CacheSim traces the threads of -CacheSimThreads and the calling thread.
	 * Name goes into the file name of the capture. The call blocks for about one second.
	 *
	 * @return false when CacheSim is not enabled, a capture runs, or a debugger is attached.
	 */
	CACHESIM_API bool BeginCapture(const TCHAR* Name);

	/** Ends the capture and writes the capture file. Does nothing when no capture runs. */
	CACHESIM_API void EndCapture();

	/** Captures the next NumFrames whole frames. The capture starts at the start of the next frame. */
	CACHESIM_API void CaptureFrames(int32 NumFrames);

	/** Arms the capture scope with this name. Its next execution is captured one time. */
	CACHESIM_API void ArmScope(const TCHAR* Name);

	/** Returns true one time after ArmScope(Name). FCaptureScope calls it. */
	CACHESIM_API bool ConsumeArmedScope(const TCHAR* Name);

	/**
	 * Gives a block of memory an owner for the memory view of the reports.
	 * Tag is a short name, for example "Particles". CacheSim copies the text.
	 */
	CACHESIM_API void TrackAllocation(const void* Address, uint64 Size, const ANSICHAR* Tag);

	/** Stops the tracking of a block. Call it before the memory goes back to the allocator. */
	CACHESIM_API void UntrackAllocation(const void* Address);

	/** Captures one execution of a scope when its name is armed. Use CACHESIM_CAPTURE_SCOPE. */
	class FCaptureScope
	{
	public:
		explicit FCaptureScope(const TCHAR* Name)
			: bActive(ConsumeArmedScope(Name) && BeginCapture(Name))
		{
		}

		~FCaptureScope()
		{
			if (bActive)
			{
				EndCapture();
			}
		}

		FCaptureScope(const FCaptureScope&) = delete;
		FCaptureScope& operator=(const FCaptureScope&) = delete;

	private:
		bool bActive;
	};
}

// Own join macro: PREPROCESSOR_JOIN is deprecated in 5.8, and UE_JOIN does not exist in older versions.
#define CACHESIM_JOIN_INNER(A, B) A##B
#define CACHESIM_JOIN(A, B) CACHESIM_JOIN_INNER(A, B)

/**
 * Captures the rest of the scope one time when Name is armed: -CacheSimArm=Name on the command line,
 * or the console command "CacheSim.Arm Name". When Name is not armed, the cost is one function call.
 */
#define CACHESIM_CAPTURE_SCOPE(Name) UE::CacheSim::FCaptureScope CACHESIM_JOIN(CacheSimCaptureScope_, __LINE__)(TEXT(#Name))

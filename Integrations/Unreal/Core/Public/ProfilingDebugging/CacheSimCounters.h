// Counter scopes for Unreal Engine: real-CPU measurements of the same scope as a CacheSim capture.
// This file comes from Integrations/Unreal of the CacheSim repository. See Docs/Counters.md there.

#pragma once

#include "ProfilingDebugging/CacheSimCapture.h"

#include "Containers/UnrealString.h"

namespace UE::CacheSim
{
	/** Options of a counter session. ParseCounterOptions reads them from the command line. */
	struct FCounterOptions
	{
		/** Number of scope executions to measure. */
		int32 Executions = 300;

		/**
		 * Resume an AMD uProf collection at each scope start and pause it at each scope end. Start the game with
		 * "AMDuProfCLI collect --start-paused ...". UProfDll is the path of CacheSimUProf.dll, which
		 * Tools/Counters/AMD of the CacheSim repository builds.
		 */
		bool bUProf = false;
		FString UProfDll = TEXT("CacheSimUProf.dll");

		/**
		 * Collect with Intel VTune from the start to the end of the session, and mark each scope execution as an ITT task.
		 * Start the game with Tools/Counters/Intel/run_vtune.ps1 of the CacheSim repository. VTuneDll is the path of
		 * CacheSimVTune.dll, which Tools/Counters/Intel builds. On a hybrid CPU, the thread of the session runs on the
		 * performance cores until the session ends.
		 */
		bool bVTune = false;
		FString VTuneDll = TEXT("CacheSimVTune.dll");

		/**
		 * Experimental: write an ETW event at each scope start and end. Each event is a system call, so a Windows PMC
		 * trace that reads the counters at system calls can bound the range exactly. The trace tools are not in
		 * the CacheSim repository yet.
		 */
		bool bEtw = false;
	};

	/**
	 * Reads -CacheSimCounters=<N>, -CacheSimCountersUProf[=<dll path>], -CacheSimCountersVTune[=<dll path>] and
	 * -CacheSimCountersEtw.
	 *
	 * @return false when -CacheSimCounters is not on the command line.
	 */
	CACHESIM_API bool ParseCounterOptions(const TCHAR* CommandLine, FCounterOptions& OutOptions);

	/**
	 * Starts a counter session for the scope Name on the calling thread. Only one session runs at a time. A counter
	 * session and a CacheSim capture must not run in the same process: the trace changes all counters.
	 *
	 * @return false when a session runs, a backend fails to load, or the platform is not Windows.
	 */
	CACHESIM_API bool BeginCounterSession(const TCHAR* Name, const FCounterOptions& Options);

	/** True from BeginCounterSession until the session has all its executions. */
	CACHESIM_API bool IsCounterSessionActive();

	/** Reads the counters at the start of one execution of the scope. Call it on the thread of the session. */
	CACHESIM_API void BeginCounterScope();

	/** Reads the counters at the end of the execution. Call it on the thread of the session. */
	CACHESIM_API void EndCounterScope();

	/**
	 * Ends the session and writes <Folder>/<Name>_<date>_<time>.counters.csv: one line for each execution, after a
	 * header with the thread, the backends and the CPU. HeaderLines go into the header too.
	 *
	 * @return the path of the file, or an empty string when no session ran or the write failed.
	 */
	CACHESIM_API FString EndCounterSession(const FString& Folder, const TArray<FString>& HeaderLines);
}

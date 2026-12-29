// Counter scopes: reads the time, the thread cycles and the APERF and MPERF registers around each execution
// of a scope, and controls the external counter backends (AMD uProf, Intel VTune, the ETW PMC trace of Windows).
// This file comes from Integrations/Unreal of the CacheSim repository. See Docs/Counters.md there.

#include "ProfilingDebugging/CacheSimCounters.h"

#if PLATFORM_WINDOWS

#include "CoreGlobals.h"
#include "GenericPlatform/GenericPlatformMisc.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTLS.h"
#include "Logging/LogMacros.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

#include "Windows/AllowWindowsPlatformTypes.h"
#include <evntprov.h>
#include <intrin.h>
#include "Windows/HideWindowsPlatformTypes.h"

DEFINE_LOG_CATEGORY_STATIC(LogCacheSimCounters, Log, All);

namespace UE::CacheSim::CountersPrivate
{
	/** Exports of CacheSimUProf.dll. They call amdProfileResume and amdProfilePause of the uProf SDK. */
	using FUProfControlFunc = int32 (*)();

	/** Exports of CacheSimVTune.dll. The session functions start and stop the collection. The scope functions mark an ITT task. */
	using FVTuneBeginSessionFunc = int32 (*)();
	using FVTuneControlFunc = void (*)();

	/** Reads a register with RDPRU: 0 is MPERF, 1 is APERF. */
	using FReadRegisterFunc = uint64 (*)(uint32 Register);

	/**
	 * Provider of the scope events, {06698c33-5097-471b-b134-2c360f46a2f7}. The PMC profile of WPR enables it.
	 * Event 1 starts an execution and event 2 ends it. The payload is the execution index (uint32).
	 */
	constexpr GUID EtwProviderGuid = { 0x06698c33, 0x5097, 0x471b, { 0xb1, 0x34, 0x2c, 0x36, 0x0f, 0x46, 0xa2, 0xf7 } };
	constexpr EVENT_DESCRIPTOR EtwBeginEvent = { 1, 0, 0, 4, 1, 1, 0x1 };
	constexpr EVENT_DESCRIPTOR EtwEndEvent = { 2, 0, 0, 4, 2, 1, 0x1 };

	/** The counters of one execution. Begin and end values, so that the analysis can check the order. */
	struct FRecord
	{
		uint64 Frame = 0;
		uint64 QpcBegin = 0;
		uint64 QpcEnd = 0;
		uint64 TscBegin = 0;
		uint64 TscEnd = 0;
		uint64 ThreadCyclesBegin = 0;
		uint64 ThreadCyclesEnd = 0;
		uint64 AperfBegin = 0;
		uint64 AperfEnd = 0;
		uint64 MperfBegin = 0;
		uint64 MperfEnd = 0;
		uint32 CpuBegin = 0;
		uint32 CpuEnd = 0;
		uint32 SwitchesBegin = 0;
		uint32 SwitchesEnd = 0;
	};

	struct FSession
	{
		bool bActive = false;
		bool bInScope = false;
		FString Name;
		FCounterOptions Options;
		uint32 ThreadId = 0;
		TArray<FRecord> Records;
		int32 NumRecords = 0;

		void* UProfDll = nullptr;
		FUProfControlFunc UProfResume = nullptr;
		FUProfControlFunc UProfPause = nullptr;
		int32 UProfFailures = 0;

		void* VTuneDll = nullptr;
		FVTuneControlFunc VTuneBeginScope = nullptr;
		FVTuneControlFunc VTuneEndScope = nullptr;
		FVTuneControlFunc VTuneEndSession = nullptr;

		REGHANDLE EtwHandle = 0;

		/** Executable copy of the RDPRU stub, or null when the CPU has no RDPRU. */
		void* RdpruCode = nullptr;
		FReadRegisterFunc ReadRegister = nullptr;

		/** From EnableThreadProfiling: gives the context switch count of the thread. */
		HANDLE ThreadProfiling = nullptr;
	};

	FSession& GetSession()
	{
		static FSession Session;
		return Session;
	}

	/** Calls the stub in an SEH block: an OS can disable RDPRU for user mode. No C++ objects here, for __try. */
	bool TryReadRegister(FReadRegisterFunc ReadRegister)
	{
		__try
		{
			ReadRegister(0);
			ReadRegister(1);
			return true;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			return false;
		}
	}

	/**
	 * MSVC has no intrinsic for RDPRU (AMD Zen 2 and later), so the session writes a stub into executable memory:
	 * rdpru; shl rdx, 32; or rax, rdx; ret. The register number is in ecx, the first argument.
	 */
	void CreateRdpruStub(FSession& Session)
	{
		int32 Registers[4];
		__cpuid(Registers, 0x80000000);
		if (static_cast<uint32>(Registers[0]) < 0x80000008)
		{
			return;
		}
		__cpuid(Registers, 0x80000008);
		// CPUID Fn8000_0008 EBX bit 4: RDPRU.
		if ((Registers[1] & (1 << 4)) == 0)
		{
			return;
		}

		static const uint8 Code[] = { 0x0F, 0x01, 0xFD, 0x48, 0xC1, 0xE2, 0x20, 0x48, 0x09, 0xD0, 0xC3 };
		void* Memory = ::VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!Memory)
		{
			return;
		}
		FMemory::Memcpy(Memory, Code, sizeof(Code));
		DWORD OldProtection = 0;
		if (!::VirtualProtect(Memory, 4096, PAGE_EXECUTE_READ, &OldProtection))
		{
			::VirtualFree(Memory, 0, MEM_RELEASE);
			return;
		}
		::FlushInstructionCache(::GetCurrentProcess(), Memory, sizeof(Code));

		FReadRegisterFunc ReadRegister = reinterpret_cast<FReadRegisterFunc>(Memory);
		if (!TryReadRegister(ReadRegister))
		{
			::VirtualFree(Memory, 0, MEM_RELEASE);
			return;
		}
		Session.RdpruCode = Memory;
		Session.ReadRegister = ReadRegister;
	}

	uint32 ReadContextSwitches(HANDLE ThreadProfiling)
	{
		if (!ThreadProfiling)
		{
			return 0;
		}
		PERFORMANCE_DATA Data = {};
		Data.Size = sizeof(Data);
		Data.Version = PERFORMANCE_DATA_VERSION;
		return ::ReadThreadProfilingData(ThreadProfiling, READ_THREAD_PROFILING_FLAG_DISPATCHING, &Data) == ERROR_SUCCESS ? Data.ContextSwitchCount : 0;
	}

	void WriteEtwEvent(REGHANDLE Handle, const EVENT_DESCRIPTOR& Descriptor, uint32 Execution)
	{
		EVENT_DATA_DESCRIPTOR Data;
		EventDataDescCreate(&Data, &Execution, sizeof(Execution));
		::EventWrite(Handle, &Descriptor, 1, &Data);
	}

	bool LoadUProf(FSession& Session)
	{
		Session.UProfDll = FPlatformProcess::GetDllHandle(*Session.Options.UProfDll);
		if (!Session.UProfDll)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("Cannot load %s. Build it from Tools/Counters/AMD/CacheSimUProf of the CacheSim repository."), *Session.Options.UProfDll);
			return false;
		}
		Session.UProfResume = reinterpret_cast<FUProfControlFunc>(FPlatformProcess::GetDllExport(Session.UProfDll, TEXT("CacheSimUProf_Resume")));
		Session.UProfPause = reinterpret_cast<FUProfControlFunc>(FPlatformProcess::GetDllExport(Session.UProfDll, TEXT("CacheSimUProf_Pause")));
		if (!Session.UProfResume || !Session.UProfPause)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("%s does not export CacheSimUProf_Resume and CacheSimUProf_Pause."), *Session.Options.UProfDll);
			return false;
		}
		return true;
	}

	bool LoadVTune(FSession& Session)
	{
		Session.VTuneDll = FPlatformProcess::GetDllHandle(*Session.Options.VTuneDll);
		if (!Session.VTuneDll)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("Cannot load %s. Build it from Tools/Counters/Intel/CacheSimVTune of the CacheSim repository."), *Session.Options.VTuneDll);
			return false;
		}
		const FVTuneBeginSessionFunc BeginSession = reinterpret_cast<FVTuneBeginSessionFunc>(FPlatformProcess::GetDllExport(Session.VTuneDll, TEXT("CacheSimVTune_BeginSession")));
		const FVTuneControlFunc EndSession = reinterpret_cast<FVTuneControlFunc>(FPlatformProcess::GetDllExport(Session.VTuneDll, TEXT("CacheSimVTune_EndSession")));
		Session.VTuneBeginScope = reinterpret_cast<FVTuneControlFunc>(FPlatformProcess::GetDllExport(Session.VTuneDll, TEXT("CacheSimVTune_BeginScope")));
		Session.VTuneEndScope = reinterpret_cast<FVTuneControlFunc>(FPlatformProcess::GetDllExport(Session.VTuneDll, TEXT("CacheSimVTune_EndScope")));
		if (!BeginSession || !EndSession || !Session.VTuneBeginScope || !Session.VTuneEndScope)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("%s does not export the CacheSimVTune functions."), *Session.Options.VTuneDll);
			return false;
		}
		if (BeginSession() == 0)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("VTune does not collect this process. Start the game with Tools/Counters/Intel/run_vtune.ps1 of the CacheSim repository."));
			return false;
		}
		// ReleaseBackends calls this, so it is set only after the collection started.
		Session.VTuneEndSession = EndSession;
		return true;
	}

	void ReleaseBackends(FSession& Session)
	{
		if (Session.VTuneEndSession)
		{
			Session.VTuneEndSession();
			Session.VTuneEndSession = nullptr;
		}
		if (Session.ThreadProfiling)
		{
			::DisableThreadProfiling(Session.ThreadProfiling);
			Session.ThreadProfiling = nullptr;
		}
		if (Session.EtwHandle)
		{
			::EventUnregister(Session.EtwHandle);
			Session.EtwHandle = 0;
		}
		if (Session.RdpruCode)
		{
			::VirtualFree(Session.RdpruCode, 0, MEM_RELEASE);
			Session.RdpruCode = nullptr;
			Session.ReadRegister = nullptr;
		}
		// The profiler DLLs stay loaded: the collection can still use its connection.
		Session.UProfResume = nullptr;
		Session.UProfPause = nullptr;
		Session.VTuneBeginScope = nullptr;
		Session.VTuneEndScope = nullptr;
	}
}

namespace UE::CacheSim
{
	using namespace CountersPrivate;

	bool ParseCounterOptions(const TCHAR* CommandLine, FCounterOptions& OutOptions)
	{
		if (!FParse::Value(CommandLine, TEXT("CacheSimCounters="), OutOptions.Executions))
		{
			return false;
		}
		OutOptions.Executions = FMath::Max(OutOptions.Executions, 1);
		OutOptions.bUProf = FParse::Value(CommandLine, TEXT("CacheSimCountersUProf="), OutOptions.UProfDll, false)
			|| FParse::Param(CommandLine, TEXT("CacheSimCountersUProf"));
		OutOptions.bVTune = FParse::Value(CommandLine, TEXT("CacheSimCountersVTune="), OutOptions.VTuneDll, false)
			|| FParse::Param(CommandLine, TEXT("CacheSimCountersVTune"));
		OutOptions.bEtw = FParse::Param(CommandLine, TEXT("CacheSimCountersEtw"));
		return true;
	}

	bool BeginCounterSession(const TCHAR* Name, const FCounterOptions& Options)
	{
		FSession& Session = GetSession();
		if (Session.bActive)
		{
			return false;
		}
		Session = FSession();
		Session.Name = Name;
		Session.Options = Options;
		Session.ThreadId = FPlatformTLS::GetCurrentThreadId();
		Session.Records.SetNumZeroed(Options.Executions);

		if (Options.bUProf && !LoadUProf(Session))
		{
			return false;
		}
		if (Options.bEtw && ::EventRegister(&EtwProviderGuid, nullptr, nullptr, &Session.EtwHandle) != ERROR_SUCCESS)
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("EventRegister failed for the scope events."));
			Session.EtwHandle = 0;
			return false;
		}
		// The last backend that can fail: from here, the collection runs until ReleaseBackends.
		if (Options.bVTune && !LoadVTune(Session))
		{
			ReleaseBackends(Session);
			return false;
		}
		CreateRdpruStub(Session);
		// Only the dispatch data: hardware counters of thread profiling need a kernel driver (KeSetHardwareCounterConfiguration).
		if (::EnableThreadProfiling(::GetCurrentThread(), THREAD_PROFILING_FLAG_DISPATCH, 0, &Session.ThreadProfiling) != ERROR_SUCCESS)
		{
			Session.ThreadProfiling = nullptr;
		}

		Session.bActive = true;
		UE_LOG(LogCacheSimCounters, Log, TEXT("Counter session %s: %d executions on thread %u. RDPRU %s, context switches %s, uProf %s, VTune %s, ETW %s."),
			Name, Options.Executions, Session.ThreadId, Session.ReadRegister ? TEXT("on") : TEXT("off"), Session.ThreadProfiling ? TEXT("on") : TEXT("off"),
			Options.bUProf ? TEXT("on") : TEXT("off"), Options.bVTune ? TEXT("on") : TEXT("off"), Options.bEtw ? TEXT("on") : TEXT("off"));
		return true;
	}

	bool IsCounterSessionActive()
	{
		const FSession& Session = GetSession();
		return Session.bActive && Session.NumRecords < Session.Records.Num();
	}

	void BeginCounterScope()
	{
		FSession& Session = GetSession();
		if (!Session.bActive || Session.bInScope || Session.NumRecords >= Session.Records.Num() || FPlatformTLS::GetCurrentThreadId() != Session.ThreadId)
		{
			return;
		}
		FRecord& Record = Session.Records[Session.NumRecords];
		Record.Frame = GFrameCounter;

		// The slow reads come first and the fast reads last, so that the time window holds only the scope.
		// A uProf resume costs about 8 us, a pause less than 1 us.
		if (Session.UProfResume && Session.UProfResume() == 0)
		{
			++Session.UProfFailures;
		}
		Record.SwitchesBegin = ReadContextSwitches(Session.ThreadProfiling);
		ULONG64 ThreadCycles = 0;
		::QueryThreadCycleTime(::GetCurrentThread(), &ThreadCycles);
		Record.ThreadCyclesBegin = ThreadCycles;
		Record.CpuBegin = ::GetCurrentProcessorNumber();
		if (Session.EtwHandle)
		{
			WriteEtwEvent(Session.EtwHandle, EtwBeginEvent, static_cast<uint32>(Session.NumRecords));
		}
		if (Session.VTuneBeginScope)
		{
			Session.VTuneBeginScope();
		}
		if (Session.ReadRegister)
		{
			Record.MperfBegin = Session.ReadRegister(0);
			Record.AperfBegin = Session.ReadRegister(1);
		}
		Record.TscBegin = __rdtsc();
		LARGE_INTEGER Qpc;
		::QueryPerformanceCounter(&Qpc);
		Record.QpcBegin = Qpc.QuadPart;
		Session.bInScope = true;
	}

	void EndCounterScope()
	{
		FSession& Session = GetSession();
		if (!Session.bActive || !Session.bInScope || FPlatformTLS::GetCurrentThreadId() != Session.ThreadId)
		{
			return;
		}
		FRecord& Record = Session.Records[Session.NumRecords];
		LARGE_INTEGER Qpc;
		::QueryPerformanceCounter(&Qpc);
		Record.QpcEnd = Qpc.QuadPart;
		Record.TscEnd = __rdtsc();
		if (Session.ReadRegister)
		{
			Record.AperfEnd = Session.ReadRegister(1);
			Record.MperfEnd = Session.ReadRegister(0);
		}
		if (Session.VTuneEndScope)
		{
			Session.VTuneEndScope();
		}
		if (Session.EtwHandle)
		{
			WriteEtwEvent(Session.EtwHandle, EtwEndEvent, static_cast<uint32>(Session.NumRecords));
		}
		Record.CpuEnd = ::GetCurrentProcessorNumber();
		ULONG64 ThreadCycles = 0;
		::QueryThreadCycleTime(::GetCurrentThread(), &ThreadCycles);
		Record.ThreadCyclesEnd = ThreadCycles;
		Record.SwitchesEnd = ReadContextSwitches(Session.ThreadProfiling);
		if (Session.UProfPause && Session.UProfPause() == 0)
		{
			++Session.UProfFailures;
		}
		Session.bInScope = false;
		++Session.NumRecords;
	}

	FString EndCounterSession(const FString& Folder, const TArray<FString>& HeaderLines)
	{
		FSession& Session = GetSession();
		if (!Session.bActive)
		{
			return FString();
		}
		if (Session.bInScope)
		{
			EndCounterScope();
		}
		const bool bHadRdpru = Session.ReadRegister != nullptr;
		const bool bHadThreadProfiling = Session.ThreadProfiling != nullptr;
		ReleaseBackends(Session);
		Session.bActive = false;

		LARGE_INTEGER QpcFrequency;
		::QueryPerformanceFrequency(&QpcFrequency);

		TArray<FString> Lines;
		Lines.Add(TEXT("# schema=cachesim-counters/1"));
		Lines.Add(FString::Printf(TEXT("# name=%s"), *Session.Name));
		Lines.Add(FString::Printf(TEXT("# process_id=%u"), FPlatformProcess::GetCurrentProcessId()));
		Lines.Add(FString::Printf(TEXT("# thread_id=%u"), Session.ThreadId));
		Lines.Add(FString::Printf(TEXT("# executions=%d"), Session.NumRecords));
		Lines.Add(FString::Printf(TEXT("# qpc_frequency=%lld"), QpcFrequency.QuadPart));
		Lines.Add(FString::Printf(TEXT("# rdpru=%d"), bHadRdpru ? 1 : 0));
		Lines.Add(FString::Printf(TEXT("# thread_profiling=%d"), bHadThreadProfiling ? 1 : 0));
		Lines.Add(FString::Printf(TEXT("# uprof=%d"), Session.Options.bUProf ? 1 : 0));
		Lines.Add(FString::Printf(TEXT("# uprof_failures=%d"), Session.UProfFailures));
		Lines.Add(FString::Printf(TEXT("# vtune=%d"), Session.Options.bVTune ? 1 : 0));
		Lines.Add(FString::Printf(TEXT("# etw=%d"), Session.Options.bEtw ? 1 : 0));
		Lines.Add(FString::Printf(TEXT("# cpu_brand=%s"), *FPlatformMisc::GetCPUBrand().TrimStartAndEnd()));
		for (const FString& Line : HeaderLines)
		{
			Lines.Add(TEXT("# ") + Line);
		}
		Lines.Add(TEXT("execution,frame,qpc_begin,qpc_end,tsc_begin,tsc_end,thread_cycles_begin,thread_cycles_end,aperf_begin,aperf_end,mperf_begin,mperf_end,cpu_begin,cpu_end,switches_begin,switches_end"));
		for (int32 Index = 0; Index < Session.NumRecords; ++Index)
		{
			const FRecord& Record = Session.Records[Index];
			Lines.Add(FString::Printf(TEXT("%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,%u"), Index, Record.Frame,
				Record.QpcBegin, Record.QpcEnd, Record.TscBegin, Record.TscEnd, Record.ThreadCyclesBegin, Record.ThreadCyclesEnd,
				Record.AperfBegin, Record.AperfEnd, Record.MperfBegin, Record.MperfEnd, Record.CpuBegin, Record.CpuEnd,
				Record.SwitchesBegin, Record.SwitchesEnd));
		}

		IFileManager::Get().MakeDirectory(*Folder, true);
		const FString Path = Folder / FString::Printf(TEXT("%s_%s.counters.csv"), *Session.Name, *FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));
		if (!FFileHelper::SaveStringArrayToFile(Lines, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
		{
			UE_LOG(LogCacheSimCounters, Error, TEXT("Cannot write %s."), *Path);
			return FString();
		}
		UE_LOG(LogCacheSimCounters, Log, TEXT("Wrote the counters %s"), *Path);
		::OutputDebugStringW(*FString::Printf(TEXT("LogCacheSimCounters: Wrote the counters %s\n"), *Path));
		return Path;
	}
}

#else

namespace UE::CacheSim
{
	bool ParseCounterOptions(const TCHAR* CommandLine, FCounterOptions& OutOptions) { return false; }
	bool BeginCounterSession(const TCHAR* Name, const FCounterOptions& Options) { return false; }
	bool IsCounterSessionActive() { return false; }
	void BeginCounterScope() {}
	void EndCounterScope() {}
	FString EndCounterSession(const FString& Folder, const TArray<FString>& HeaderLines) { return FString(); }
}

#endif

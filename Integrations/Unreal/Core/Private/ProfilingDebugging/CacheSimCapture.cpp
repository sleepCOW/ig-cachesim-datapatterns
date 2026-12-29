// CacheSim capture hooks for Unreal Engine: loads CacheSim.dll at runtime and controls the trace.
// This file comes from Integrations/Unreal of the CacheSim repository. See Docs/Unreal.md there.

#include "ProfilingDebugging/CacheSimCapture.h"

#if PLATFORM_WINDOWS

#include "Containers/Set.h"
#include "Containers/StringConv.h"
#include "CoreGlobals.h"
#include "HAL/CriticalSection.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTLS.h"
#include "HAL/RunnableThread.h"
#include "HAL/ThreadHeartBeat.h"
#include "HAL/ThreadManager.h"
#include "Logging/LogMacros.h"
#include "Misc/Char.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DateTime.h"
#include "Misc/DelayedAutoRegister.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"

#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogCacheSim, Log, All);

namespace UE::CacheSim::Private
{
	// The C entry points of CacheSim.dll, as CacheSim/CacheSim.h of the CacheSim repository declares
	// them. That header includes Windows.h, so this file declares the function types itself.
	using FInitFunc = void (*)();
	using FSetThreadCoreMappingFunc = void (*)(uint64 ThreadId, int32 Core);
	using FStartCaptureFunc = bool (*)();
	using FEndCaptureFunc = void (*)(bool bSave);
	using FSetCacheModelFunc = bool (*)(const ANSICHAR* Name);
	using FSetOutputFileFunc = void (*)(const ANSICHAR* Path);
	using FGetLastCaptureFileFunc = const ANSICHAR* (*)();
	using FTrackAllocFunc = void (*)(const void* Address, uint64 Size, const ANSICHAR* Tag);
	using FTrackFreeFunc = void (*)(const void* Address);

	/** The largest core count of the CPU models. CacheSim wraps a larger core number of a model with fewer cores. */
	constexpr int32 NumCores = 8;

	struct FState
	{
		/** Protects the load, the thread mapping and the capture state. */
		FCriticalSection Lock;
		bool bTriedLoad = false;
		bool bCapturing = false;
		/** Set after the function pointers, so that TrackAllocation can read them without Lock. */
		std::atomic<bool> bLoaded{ false };

		void* DllHandle = nullptr;
		FInitFunc CacheSimInit = nullptr;
		FSetThreadCoreMappingFunc CacheSimSetThreadCoreMapping = nullptr;
		FStartCaptureFunc CacheSimStartCapture = nullptr;
		FEndCaptureFunc CacheSimEndCapture = nullptr;
		FSetCacheModelFunc CacheSimSetCacheModel = nullptr;
		FSetOutputFileFunc CacheSimSetOutputFile = nullptr;
		FGetLastCaptureFileFunc CacheSimGetLastCaptureFile = nullptr;
		FTrackAllocFunc CacheSimTrackAlloc = nullptr;
		FTrackFreeFunc CacheSimTrackFree = nullptr;

		FString ThreadSpec = TEXT("GameThread:0");
		FString OutputDir;
		TArray<uint32> MappedThreads;

		/** A request for a frame capture: the first frame and the number of frames. */
		std::atomic<uint64> RequestFrame{ 0 };
		std::atomic<int32> RequestFrames{ 0 };
		/** Frames left in the frame capture that runs. Only the game thread uses it. */
		int32 FramesLeft = 0;

		/** Scopes of -CacheSimArm that wait for the frame of -CacheSimArmFrame. */
		TArray<FString> PendingArms;
		uint64 ArmFrame = 0;

		FCriticalSection ArmLock;
		TSet<FString> ArmedScopes;
		std::atomic<bool> bAnyScopeArmed{ false };
	};

	FState& GetState()
	{
		static FState State;
		return State;
	}

	template <typename FuncType>
	FuncType GetExport(void* DllHandle, const TCHAR* Name)
	{
		return reinterpret_cast<FuncType>(FPlatformProcess::GetDllExport(DllHandle, Name));
	}

	/** The capture name as a part of a file name: other characters than letters, digits, '_' and '-' become '_'. */
	FString FileNamePart(const TCHAR* Name)
	{
		FString Result(Name);
		for (int32 Index = 0; Index < Result.Len(); ++Index)
		{
			TCHAR& Char = Result[Index];
			if (!FChar::IsAlnum(Char) && Char != TEXT('_') && Char != TEXT('-'))
			{
				Char = TEXT('_');
			}
		}
		return Result.IsEmpty() ? FString(TEXT("Capture")) : Result;
	}

	/** Loads CacheSim.dll when -CacheSim is on the command line. Call it with State.Lock held. */
	bool LoadLocked(FState& State)
	{
		if (State.bTriedLoad)
		{
			return State.bLoaded.load();
		}
		if (!FCommandLine::IsInitialized())
		{
			return false;
		}
		State.bTriedLoad = true;

		const TCHAR* CommandLine = FCommandLine::Get();
		if (!FParse::Param(CommandLine, TEXT("CacheSim")))
		{
			return false;
		}

		FString DllPath = TEXT("CacheSim.dll");
		FParse::Value(CommandLine, TEXT("CacheSimDll="), DllPath, false);
		State.DllHandle = FPlatformProcess::GetDllHandle(*DllPath);
		if (!State.DllHandle)
		{
			UE_LOG(LogCacheSim, Error, TEXT("Cannot load %s. Put CacheSim.dll next to the game executable, or give its path with -CacheSimDll=<path>."), *DllPath);
			return false;
		}

		State.CacheSimInit = GetExport<FInitFunc>(State.DllHandle, TEXT("CacheSimInit"));
		State.CacheSimSetThreadCoreMapping = GetExport<FSetThreadCoreMappingFunc>(State.DllHandle, TEXT("CacheSimSetThreadCoreMapping"));
		State.CacheSimStartCapture = GetExport<FStartCaptureFunc>(State.DllHandle, TEXT("CacheSimStartCapture"));
		State.CacheSimEndCapture = GetExport<FEndCaptureFunc>(State.DllHandle, TEXT("CacheSimEndCapture"));
		State.CacheSimSetCacheModel = GetExport<FSetCacheModelFunc>(State.DllHandle, TEXT("CacheSimSetCacheModel"));
		State.CacheSimSetOutputFile = GetExport<FSetOutputFileFunc>(State.DllHandle, TEXT("CacheSimSetOutputFile"));
		State.CacheSimGetLastCaptureFile = GetExport<FGetLastCaptureFileFunc>(State.DllHandle, TEXT("CacheSimGetLastCaptureFile"));
		State.CacheSimTrackAlloc = GetExport<FTrackAllocFunc>(State.DllHandle, TEXT("CacheSimTrackAlloc"));
		State.CacheSimTrackFree = GetExport<FTrackFreeFunc>(State.DllHandle, TEXT("CacheSimTrackFree"));
		if (!State.CacheSimInit || !State.CacheSimSetThreadCoreMapping || !State.CacheSimStartCapture || !State.CacheSimEndCapture ||
			!State.CacheSimSetCacheModel || !State.CacheSimSetOutputFile || !State.CacheSimGetLastCaptureFile)
		{
			UE_LOG(LogCacheSim, Error, TEXT("%s does not have the CacheSim API of these hooks. Use the CacheSim.dll of the same CacheSim version."), *DllPath);
			FPlatformProcess::FreeDllHandle(State.DllHandle);
			State.DllHandle = nullptr;
			return false;
		}
		State.CacheSimInit();

		// Without the option, the model is the one that the build of CacheSim.dll selected.
		FString Model = TEXT("default of CacheSim.dll");
		if (FParse::Value(CommandLine, TEXT("CacheSimModel="), Model) && !State.CacheSimSetCacheModel(TCHAR_TO_ANSI(*Model)))
		{
			UE_LOG(LogCacheSim, Error, TEXT("Unknown CPU model '%s'. CacheSim/CacheProfiles.h has the names. The captures use the default model."), *Model);
		}

		FParse::Value(CommandLine, TEXT("CacheSimThreads="), State.ThreadSpec, false);
		State.OutputDir = FPaths::ProfilingDir() / TEXT("CacheSim");
		FParse::Value(CommandLine, TEXT("CacheSimOut="), State.OutputDir, false);
		// CacheSim opens the file relative to the working folder, but Unreal paths are relative to the base folder.
		State.OutputDir = FPaths::ConvertRelativePathToFull(State.OutputDir);

		uint64 StartFrame = 0;
		if (FParse::Value(CommandLine, TEXT("CacheSimFrame="), StartFrame))
		{
			int32 Frames = 1;
			FParse::Value(CommandLine, TEXT("CacheSimFrames="), Frames);
			State.RequestFrame = StartFrame;
			State.RequestFrames = Frames > 0 ? Frames : 1;
		}

		// Without -CacheSimArmFrame, an armed scope captures its first execution, which is often in
		// the engine start or in a loading screen. The frame delays the arm to the gameplay.
		FString ArmList;
		if (FParse::Value(CommandLine, TEXT("CacheSimArm="), ArmList, false))
		{
			TArray<FString> ScopeNames;
			ArmList.ParseIntoArray(ScopeNames, TEXT(","));
			const bool bArmLater = FParse::Value(CommandLine, TEXT("CacheSimArmFrame="), State.ArmFrame);
			for (const FString& ScopeName : ScopeNames)
			{
				if (bArmLater)
				{
					State.PendingArms.Add(ScopeName.TrimStartAndEnd());
				}
				else
				{
					ArmScope(*ScopeName.TrimStartAndEnd());
				}
			}
		}

		State.bLoaded = true;
		UE_LOG(LogCacheSim, Log, TEXT("CacheSim is ready. Model %s, threads %s, output folder %s."), *Model, *State.ThreadSpec, *State.OutputDir);
		return true;
	}

	struct FThreadInfo
	{
		uint32 ThreadId = 0;
		FString Name;
	};

	/** The game thread and all threads of the thread manager, with their names. */
	TArray<FThreadInfo> ListThreads()
	{
		TArray<FThreadInfo> Threads;
		Threads.Add({ GGameThreadId, FString(TEXT("GameThread")) });
		FThreadManager::Get().ForEachThread([&Threads](uint32 ThreadId, FRunnableThread* Thread)
		{
			if (Thread && ThreadId != GGameThreadId)
			{
				Threads.Add({ ThreadId, Thread->GetThreadName() });
			}
		});
		return Threads;
	}

	/** Reads a core ("3") or a core range ("2-7"). */
	bool ParseCoreRange(const FString& Text, int32& OutFirst, int32& OutLast)
	{
		FString FirstText;
		FString LastText;
		if (!Text.Split(TEXT("-"), &FirstText, &LastText))
		{
			FirstText = Text;
			LastText = Text;
		}
		if (!FirstText.IsNumeric() || !LastText.IsNumeric())
		{
			return false;
		}
		OutFirst = FCString::Atoi(*FirstText);
		OutLast = FCString::Atoi(*LastText);
		return OutFirst >= 0 && OutFirst <= OutLast && OutLast < NumCores;
	}

	int32 FirstFreeCore(const bool (&bCoreUsed)[NumCores])
	{
		for (int32 Core = 0; Core < NumCores; ++Core)
		{
			if (!bCoreUsed[Core])
			{
				return Core;
			}
		}
		return 0;
	}

	/** Call it with State.Lock held. */
	void UnmapThreadsLocked(FState& State)
	{
		for (uint32 ThreadId : State.MappedThreads)
		{
			State.CacheSimSetThreadCoreMapping(ThreadId, -1);
		}
		State.MappedThreads.Reset();
	}

	/**
	 * Maps the threads of -CacheSimThreads to simulated cores. An entry is a thread name, with * as a
	 * wildcard, and an optional core or core range, for example "Foreground Worker*:2-7". An entry
	 * without a core takes the first free core. "none" maps no thread. The calling thread always
	 * gets a core. Call it with State.Lock held.
	 */
	void MapThreadsLocked(FState& State)
	{
		UnmapThreadsLocked(State);
		const TArray<FThreadInfo> Threads = ListThreads();
		bool bCoreUsed[NumCores] = {};
		auto MapThread = [&State, &bCoreUsed](uint32 ThreadId, int32 SimulatedCore)
		{
			State.CacheSimSetThreadCoreMapping(ThreadId, SimulatedCore);
			State.MappedThreads.Add(ThreadId);
			bCoreUsed[SimulatedCore] = true;
		};

		TArray<FString> Entries;
		State.ThreadSpec.ParseIntoArray(Entries, TEXT(","));
		for (const FString& Entry : Entries)
		{
			FString Pattern = Entry.TrimStartAndEnd();
			int32 FirstCore = -1;
			int32 LastCore = -1;
			FString NamePart;
			FString CorePart;
			if (Pattern.Split(TEXT(":"), &NamePart, &CorePart, ESearchCase::CaseSensitive, ESearchDir::FromEnd))
			{
				if (!ParseCoreRange(CorePart.TrimStartAndEnd(), FirstCore, LastCore))
				{
					UE_LOG(LogCacheSim, Warning, TEXT("Ignored '%s' in -CacheSimThreads. The core must be a number or a range from 0 to %d."), *Entry, NumCores - 1);
					continue;
				}
				Pattern = NamePart.TrimStartAndEnd();
			}
			if (Pattern.Equals(TEXT("none"), ESearchCase::IgnoreCase))
			{
				continue;
			}

			int32 MatchCount = 0;
			for (const FThreadInfo& Thread : Threads)
			{
				if (State.MappedThreads.Contains(Thread.ThreadId) || !Thread.Name.MatchesWildcard(*Pattern))
				{
					continue;
				}
				const int32 Core = FirstCore >= 0 ? FirstCore + MatchCount % (LastCore - FirstCore + 1) : FirstFreeCore(bCoreUsed);
				MapThread(Thread.ThreadId, Core);
				UE_LOG(LogCacheSim, Log, TEXT("Thread '%s' (%u) uses simulated core %d."), *Thread.Name, Thread.ThreadId, Core);
				++MatchCount;
			}
			if (MatchCount == 0)
			{
				UE_LOG(LogCacheSim, Warning, TEXT("No thread matches '%s' of -CacheSimThreads."), *Pattern);
			}
		}

		const uint32 CurrentThreadId = FPlatformTLS::GetCurrentThreadId();
		if (!State.MappedThreads.Contains(CurrentThreadId))
		{
			MapThread(CurrentThreadId, FirstFreeCore(bCoreUsed));
		}
	}

	// A capture takes minutes, much longer than [Core.System] HangDuration. The hang detector then
	// reports a hang, and with HangsAreFatal it stops the game. SuspendHeartBeat(true) also stops the
	// check for frames that the game does not present.
	void SuspendHangDetection()
	{
		FThreadHeartBeat::Get().SuspendHeartBeat(true);
		FGameThreadHitchHeartBeat::Get().SuspendHeartBeat();
	}

	void ResumeHangDetection()
	{
		FGameThreadHitchHeartBeat::Get().ResumeHeartBeat();
		FThreadHeartBeat::Get().ResumeHeartBeat(true);
	}
}

namespace UE::CacheSim
{
	bool IsEnabled()
	{
		Private::FState& State = Private::GetState();
		FScopeLock Lock(&State.Lock);
		return Private::LoadLocked(State);
	}

	bool BeginCapture(const TCHAR* Name)
	{
		using namespace Private;
		FState& State = GetState();
		FScopeLock Lock(&State.Lock);
		if (!LoadLocked(State))
		{
			return false;
		}
		if (State.bCapturing)
		{
			UE_LOG(LogCacheSim, Warning, TEXT("A capture runs, so BeginCapture(%s) has no effect."), Name);
			return false;
		}

		MapThreadsLocked(State);
		const FString FileName = FString::Printf(TEXT("%s_%s.csim"), *FileNamePart(Name), *FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));
		IFileManager::Get().MakeDirectory(*State.OutputDir, true);
		State.CacheSimSetOutputFile(TCHAR_TO_UTF8(*FPaths::Combine(State.OutputDir, FileName)));

		SuspendHangDetection();
		State.bCapturing = State.CacheSimStartCapture();
		if (!State.bCapturing)
		{
			ResumeHangDetection();
			UnmapThreadsLocked(State);
			UE_LOG(LogCacheSim, Error, TEXT("CacheSim did not start the capture. CacheSim cannot trace while a debugger is attached."));
		}
		return State.bCapturing;
	}

	void EndCapture()
	{
		using namespace Private;
		FState& State = GetState();
		FScopeLock Lock(&State.Lock);
		if (!State.bCapturing)
		{
			return;
		}
		State.CacheSimEndCapture(true);
		State.bCapturing = false;
		ResumeHangDetection();
		UnmapThreadsLocked(State);

		const FString Path = UTF8_TO_TCHAR(State.CacheSimGetLastCaptureFile());
		UE_LOG(LogCacheSim, Log, TEXT("Wrote the capture %s"), *Path);
		// Shipping builds usually have no log. Tools such as DebugView show the debugger output in all builds.
		FPlatformMisc::LowLevelOutputDebugStringf(TEXT("CacheSim: wrote the capture %s\n"), *Path);
	}

	void CaptureFrames(int32 NumFrames)
	{
		Private::FState& State = Private::GetState();
		// The frame first: OnBeginFrame reads the frame count first.
		State.RequestFrame = GFrameCounter + 1;
		State.RequestFrames = NumFrames > 0 ? NumFrames : 1;
	}

	void ArmScope(const TCHAR* Name)
	{
		Private::FState& State = Private::GetState();
		FScopeLock Lock(&State.ArmLock);
		State.ArmedScopes.Add(FString(Name));
		State.bAnyScopeArmed = true;
	}

	bool ConsumeArmedScope(const TCHAR* Name)
	{
		Private::FState& State = Private::GetState();
		if (!State.bAnyScopeArmed.load(std::memory_order_relaxed))
		{
			return false;
		}
		FScopeLock Lock(&State.ArmLock);
		if (State.ArmedScopes.Remove(FString(Name)) == 0)
		{
			return false;
		}
		State.bAnyScopeArmed = State.ArmedScopes.Num() > 0;
		return true;
	}

	void TrackAllocation(const void* Address, uint64 Size, const ANSICHAR* Tag)
	{
		Private::FState& State = Private::GetState();
		if (State.bLoaded.load(std::memory_order_acquire) && State.CacheSimTrackAlloc)
		{
			State.CacheSimTrackAlloc(Address, Size, Tag);
		}
	}

	void UntrackAllocation(const void* Address)
	{
		Private::FState& State = Private::GetState();
		if (State.bLoaded.load(std::memory_order_acquire) && State.CacheSimTrackFree)
		{
			State.CacheSimTrackFree(Address);
		}
	}
}

namespace UE::CacheSim::Private
{
	/**
	 * Arms the scopes that wait for -CacheSimArmFrame, and starts and ends frame captures at frame
	 * boundaries, so that each frame capture has whole frames.
	 */
	void OnBeginFrame()
	{
		FState& State = GetState();
		if (State.PendingArms.Num() > 0 && GFrameCounter >= State.ArmFrame)
		{
			for (const FString& ScopeName : State.PendingArms)
			{
				ArmScope(*ScopeName);
			}
			State.PendingArms.Reset();
		}

		if (State.FramesLeft > 0)
		{
			if (--State.FramesLeft == 0)
			{
				EndCapture();
			}
			return;
		}
		const int32 Frames = State.RequestFrames.load();
		if (Frames > 0 && GFrameCounter >= State.RequestFrame.load())
		{
			State.RequestFrames = 0;
			if (BeginCapture(*FString::Printf(TEXT("Frame%llu"), GFrameCounter)))
			{
				State.FramesLeft = Frames;
			}
		}
	}

	// The frame hook exists only when -CacheSim is on the command line, so the hooks cost nothing without it.
	FDelayedAutoRegisterHelper GRegisterFrameHook(EDelayedRegisterRunPhase::EndOfEngineInit, []
	{
		if (IsEnabled())
		{
			FCoreDelegates::OnBeginFrame.AddStatic(&OnBeginFrame);
		}
	});

	FAutoConsoleCommand GCaptureFramesCommand(
		TEXT("CacheSim.CaptureFrames"),
		TEXT("Captures the next N whole frames with CacheSim (default 1). Needs -CacheSim on the command line."),
		FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
		{
			CaptureFrames(Args.Num() > 0 ? FCString::Atoi(*Args[0]) : 1);
		}));

	FAutoConsoleCommand GArmCommand(
		TEXT("CacheSim.Arm"),
		TEXT("Arms the CACHESIM_CAPTURE_SCOPE with this name for one capture. Needs -CacheSim on the command line."),
		FConsoleCommandWithArgsDelegate::CreateLambda([](const TArray<FString>& Args)
		{
			for (const FString& Arg : Args)
			{
				ArmScope(*Arg);
			}
		}));
}

#else // PLATFORM_WINDOWS

// CacheSim runs only on Windows. On the other platforms the hooks compile and do nothing.
namespace UE::CacheSim
{
	bool IsEnabled() { return false; }
	bool BeginCapture(const TCHAR*) { return false; }
	void EndCapture() {}
	void CaptureFrames(int32) {}
	void ArmScope(const TCHAR*) {}
	bool ConsumeArmedScope(const TCHAR*) { return false; }
	void TrackAllocation(const void*, uint64, const ANSICHAR*) {}
	void UntrackAllocation(const void*) {}
}

#endif // PLATFORM_WINDOWS

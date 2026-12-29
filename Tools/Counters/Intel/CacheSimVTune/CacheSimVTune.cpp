// CacheSimVTune.dll: marks the range of a counter session for Intel VTune Profiler, for a program that does not link
// the ITT API. The counter sessions load it at run time (-CacheSimCountersVTune, or CounterSession.h). The collection
// must start paused: vtune -collect-with runsa -start-paused ... -- <program>.
//
// The collection runs from the start to the end of the session. Each execution of the range is one ITT task on the
// thread of the range, and VTune gives the samples to the tasks. A pause and a resume at each execution do not work:
// Intel gives about one call each second as a reasonable rate, and a pause stops the collection of all threads.

#include <ittnotify.h>
#include <windows.h>

#include <vector>

namespace
{
	__itt_domain* g_Domain = nullptr;
	__itt_string_handle* g_Task = nullptr;
	bool g_Pinned = false;

	/**
	 * Keeps the calling thread on the fast cores of a hybrid CPU. The core types have different events, so the counts
	 * of a thread that moves between them are not complete.
	 *
	 * @return the number of selected logical processors, or 0 when all cores have the same type.
	 */
	int SelectFastCores()
	{
		ULONG Size = 0;
		::GetSystemCpuSetInformation(nullptr, 0, &Size, ::GetCurrentProcess(), 0);
		std::vector<unsigned char> Buffer(Size);
		if (Size == 0 || !::GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(Buffer.data()), Size, &Size, ::GetCurrentProcess(), 0))
		{
			return 0;
		}

		BYTE Fastest = 0;
		BYTE Slowest = 255;
		std::vector<ULONG> Ids;
		// First pass: the range of the efficiency classes. Second pass: the processors of the fastest class.
		for (int Pass = 0; Pass < 2; ++Pass)
		{
			for (ULONG Offset = 0; Offset < Size;)
			{
				const auto* Info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(Buffer.data() + Offset);
				if (Info->Type == CpuSetInformation)
				{
					const BYTE Class = Info->CpuSet.EfficiencyClass;
					if (Pass == 0)
					{
						Fastest = Class > Fastest ? Class : Fastest;
						Slowest = Class < Slowest ? Class : Slowest;
					}
					else if (Class == Fastest)
					{
						Ids.push_back(Info->CpuSet.Id);
					}
				}
				Offset += Info->Size;
			}
		}
		if (Fastest == Slowest || !::SetThreadSelectedCpuSets(::GetCurrentThread(), Ids.data(), static_cast<ULONG>(Ids.size())))
		{
			return 0;
		}
		return static_cast<int>(Ids.size());
	}
}

/** Starts the collection. Call it on the thread of the range. Returns 1 when VTune runs the program, 0 when it does not. */
extern "C" __declspec(dllexport) int CacheSimVTune_BeginSession()
{
	g_Domain = __itt_domain_create("CacheSim");
	g_Task = __itt_string_handle_create("CacheSimRange");
	// The ITT functions stay null when no collector is attached.
	if (!g_Domain || !g_Task)
	{
		return 0;
	}
	g_Pinned = SelectFastCores() > 0;
	__itt_resume();
	return 1;
}

/** Starts one execution of the range. */
extern "C" __declspec(dllexport) void CacheSimVTune_BeginScope()
{
	if (g_Task)
	{
		__itt_task_begin(g_Domain, __itt_null, __itt_null, g_Task);
	}
}

/** Ends one execution of the range. */
extern "C" __declspec(dllexport) void CacheSimVTune_EndScope()
{
	if (g_Task)
	{
		__itt_task_end(g_Domain);
	}
}

/** Stops the collection. Call it on the thread of CacheSimVTune_BeginSession. */
extern "C" __declspec(dllexport) void CacheSimVTune_EndSession()
{
	if (g_Task)
	{
		__itt_pause();
	}
	if (g_Pinned)
	{
		::SetThreadSelectedCpuSets(::GetCurrentThread(), nullptr, 0);
		g_Pinned = false;
	}
	g_Domain = nullptr;
	g_Task = nullptr;
}

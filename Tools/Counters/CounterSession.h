// CounterSession.h: measures a range of a Windows program on the real CPU, for programs without the Unreal hooks.
//
// It writes the same <Name>_<date>_<time>.counters.csv file as Integrations/Unreal (schema cachesim-counters/1) and
// controls the profiler of the CPU vendor through its DLL. One header, no library. See Docs/Counters.md.
//
//   CacheSim::CounterSession Session;
//   CacheSim::CounterSession::Options Options;
//   Options.Executions = 3000;
//   Options.VTuneDll = "CacheSimVTune.dll";    // Intel. For AMD: Options.UProfDll = "CacheSimUProf.dll".
//   if (Session.Begin("UpdateFrame", Options))
//   {
//       while (Session.IsActive())
//       {
//           Session.BeginScope();
//           UpdateFrame();                      // The range of the CacheSim capture.
//           Session.EndScope();
//       }
//       printf("Counters: %s\n", Session.End("D:/Counters/core_run1").c_str());
//   }
//
// Do not capture with CacheSim in the same run: the trace changes all counters.

#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stdio.h>

#include <filesystem>
#include <string>
#include <vector>

namespace CacheSim
{
	class CounterSession
	{
	public:
		struct Options
		{
			/** Number of executions of the range to measure. */
			int Executions = 3000;

			/** Path of CacheSimVTune.dll. Start the program with Tools/Counters/Intel/run_vtune.ps1. Empty: no VTune. */
			std::string VTuneDll;

			/** Path of CacheSimUProf.dll. Start the program with Tools/Counters/AMD/run_uprof.ps1. Empty: no uProf. */
			std::string UProfDll;
		};

		CounterSession() = default;
		CounterSession(const CounterSession&) = delete;
		CounterSession& operator=(const CounterSession&) = delete;
		~CounterSession() { ReleaseBackends(); }

		/**
		 * Starts a session on the calling thread. All other calls must come from the same thread.
		 *
		 * @return false when a session runs, or a profiler DLL does not load or finds no profiler. GetError() tells why.
		 */
		bool Begin(const char* Name, const Options& InOptions)
		{
			if (m_Active || InOptions.Executions < 1)
			{
				m_Error = m_Active ? "a session runs" : "Executions must be 1 or more";
				return false;
			}
			m_Error.clear();
			m_Name = Name;
			m_NumRecords = 0;
			m_UProfFailures = 0;
			m_Records.assign(size_t(InOptions.Executions), Record());

			if (!InOptions.UProfDll.empty() && !LoadUProf(InOptions.UProfDll))
			{
				return false;
			}
			if (!InOptions.VTuneDll.empty() && !LoadVTune(InOptions.VTuneDll))
			{
				return false;
			}
			if (::EnableThreadProfiling(::GetCurrentThread(), THREAD_PROFILING_FLAG_DISPATCH, 0, &m_ThreadProfiling) != ERROR_SUCCESS)
			{
				m_ThreadProfiling = nullptr;
			}
			m_ThreadId = ::GetCurrentThreadId();
			m_Active = true;
			return true;
		}

		/** True until the session has all its executions. */
		bool IsActive() const { return m_Active && m_NumRecords < m_Records.size(); }

		void BeginScope()
		{
			if (!IsActive() || m_InScope)
			{
				return;
			}
			Record& R = m_Records[m_NumRecords];
			// The slow calls come first and the fast reads last, so that the time window holds only the range.
			if (m_UProfResume && m_UProfResume() == 0)
			{
				++m_UProfFailures;
			}
			R.SwitchesBegin = ReadContextSwitches();
			::QueryThreadCycleTime(::GetCurrentThread(), &R.ThreadCyclesBegin);
			R.CpuBegin = ::GetCurrentProcessorNumber();
			if (m_VTuneBeginScope)
			{
				m_VTuneBeginScope();
			}
			R.TscBegin = __rdtsc();
			R.QpcBegin = ReadQpc();
			m_InScope = true;
		}

		void EndScope()
		{
			if (!m_InScope)
			{
				return;
			}
			Record& R = m_Records[m_NumRecords];
			R.QpcEnd = ReadQpc();
			R.TscEnd = __rdtsc();
			if (m_VTuneEndScope)
			{
				m_VTuneEndScope();
			}
			R.CpuEnd = ::GetCurrentProcessorNumber();
			::QueryThreadCycleTime(::GetCurrentThread(), &R.ThreadCyclesEnd);
			R.SwitchesEnd = ReadContextSwitches();
			if (m_UProfPause && m_UProfPause() == 0)
			{
				++m_UProfFailures;
			}
			m_InScope = false;
			++m_NumRecords;
		}

		/**
		 * Ends the session and writes <Folder>/<Name>_<date>_<time>.counters.csv.
		 *
		 * @return the path of the file, or an empty string when no session ran or the write failed.
		 */
		std::string End(const std::string& Folder)
		{
			if (!m_Active)
			{
				return std::string();
			}
			EndScope();
			const bool HadThreadProfiling = m_ThreadProfiling != nullptr;
			const bool HadVTune = m_VTuneEndSession != nullptr;
			const bool HadUProf = m_UProfResume != nullptr;
			ReleaseBackends();
			m_Active = false;

			std::error_code Error;
			std::filesystem::create_directories(Folder, Error);
			SYSTEMTIME Now;
			::GetLocalTime(&Now);
			char Stamp[32];
			snprintf(Stamp, sizeof Stamp, "%04d%02d%02d_%02d%02d%02d", Now.wYear, Now.wMonth, Now.wDay, Now.wHour, Now.wMinute, Now.wSecond);
			const std::string Path = Folder + "/" + m_Name + "_" + Stamp + ".counters.csv";
			FILE* File = nullptr;
			if (fopen_s(&File, Path.c_str(), "wb") != 0 || !File)
			{
				m_Error = "cannot write " + Path;
				return std::string();
			}

			LARGE_INTEGER QpcFrequency;
			::QueryPerformanceFrequency(&QpcFrequency);
			fprintf(File, "# schema=cachesim-counters/1\n# name=%s\n# process_id=%lu\n# thread_id=%lu\n# executions=%zu\n# qpc_frequency=%lld\n",
				m_Name.c_str(), ::GetCurrentProcessId(), m_ThreadId, m_NumRecords, QpcFrequency.QuadPart);
			// The core cycle columns are 0: this header does not read APERF and MPERF.
			fprintf(File, "# rdpru=0\n# thread_profiling=%d\n# uprof=%d\n# uprof_failures=%d\n# vtune=%d\n# etw=0\n# cpu_brand=%s\n",
				HadThreadProfiling, HadUProf, m_UProfFailures, HadVTune, CpuBrand().c_str());
			fprintf(File, "execution,frame,qpc_begin,qpc_end,tsc_begin,tsc_end,thread_cycles_begin,thread_cycles_end,"
				"aperf_begin,aperf_end,mperf_begin,mperf_end,cpu_begin,cpu_end,switches_begin,switches_end\n");
			for (size_t Index = 0; Index < m_NumRecords; ++Index)
			{
				const Record& R = m_Records[Index];
				fprintf(File, "%zu,%zu,%llu,%llu,%llu,%llu,%llu,%llu,0,0,0,0,%lu,%lu,%lu,%lu\n", Index, Index, R.QpcBegin, R.QpcEnd, R.TscBegin,
					R.TscEnd, R.ThreadCyclesBegin, R.ThreadCyclesEnd, R.CpuBegin, R.CpuEnd, R.SwitchesBegin, R.SwitchesEnd);
			}
			const bool Written = ferror(File) == 0;
			return fclose(File) == 0 && Written ? Path : std::string();
		}

		const char* GetError() const { return m_Error.c_str(); }

	private:
		/** The counters of one execution. */
		struct Record
		{
			ULONG64 QpcBegin = 0;
			ULONG64 QpcEnd = 0;
			ULONG64 TscBegin = 0;
			ULONG64 TscEnd = 0;
			ULONG64 ThreadCyclesBegin = 0;
			ULONG64 ThreadCyclesEnd = 0;
			DWORD CpuBegin = 0;
			DWORD CpuEnd = 0;
			DWORD SwitchesBegin = 0;
			DWORD SwitchesEnd = 0;
		};

		static ULONG64 ReadQpc()
		{
			LARGE_INTEGER Value;
			::QueryPerformanceCounter(&Value);
			return ULONG64(Value.QuadPart);
		}

		DWORD ReadContextSwitches() const
		{
			PERFORMANCE_DATA Data = {};
			Data.Size = sizeof Data;
			Data.Version = PERFORMANCE_DATA_VERSION;
			const bool Ok = m_ThreadProfiling && ::ReadThreadProfilingData(m_ThreadProfiling, READ_THREAD_PROFILING_FLAG_DISPATCHING, &Data) == ERROR_SUCCESS;
			return Ok ? Data.ContextSwitchCount : 0;
		}

		static std::string CpuBrand()
		{
			int Registers[12] = {};
			__cpuid(Registers, 0x80000002);
			__cpuid(Registers + 4, 0x80000003);
			__cpuid(Registers + 8, 0x80000004);
			std::string Brand(reinterpret_cast<const char*>(Registers), sizeof Registers);
			Brand.resize(strnlen(Brand.c_str(), Brand.size()));
			while (!Brand.empty() && Brand.back() == ' ')
			{
				Brand.pop_back();
			}
			return Brand;
		}

		template <typename Func>
		bool GetExport(HMODULE Dll, const std::string& Path, const char* Export, Func& OutFunc)
		{
			OutFunc = Dll ? reinterpret_cast<Func>(::GetProcAddress(Dll, Export)) : nullptr;
			if (!OutFunc)
			{
				m_Error = Dll ? Path + " does not export " + Export : "cannot load " + Path;
			}
			return OutFunc != nullptr;
		}

		bool LoadUProf(const std::string& Path)
		{
			HMODULE Dll = ::LoadLibraryA(Path.c_str());
			return GetExport(Dll, Path, "CacheSimUProf_Resume", m_UProfResume) && GetExport(Dll, Path, "CacheSimUProf_Pause", m_UProfPause);
		}

		bool LoadVTune(const std::string& Path)
		{
			int (*BeginSession)() = nullptr;
			void (*EndSession)() = nullptr;
			HMODULE Dll = ::LoadLibraryA(Path.c_str());
			if (!GetExport(Dll, Path, "CacheSimVTune_BeginSession", BeginSession) || !GetExport(Dll, Path, "CacheSimVTune_EndSession", EndSession)
				|| !GetExport(Dll, Path, "CacheSimVTune_BeginScope", m_VTuneBeginScope) || !GetExport(Dll, Path, "CacheSimVTune_EndScope", m_VTuneEndScope))
			{
				return false;
			}
			if (BeginSession() == 0)
			{
				m_Error = "no VTune collection. Start the program with run_vtune.ps1";
				return false;
			}
			m_VTuneEndSession = EndSession;
			return true;
		}

		/** The DLLs stay loaded: the profiler can still use them. */
		void ReleaseBackends()
		{
			if (m_VTuneEndSession)
			{
				m_VTuneEndSession();
			}
			if (m_ThreadProfiling)
			{
				::DisableThreadProfiling(m_ThreadProfiling);
			}
			m_ThreadProfiling = nullptr;
			m_UProfResume = nullptr;
			m_UProfPause = nullptr;
			m_VTuneBeginScope = nullptr;
			m_VTuneEndScope = nullptr;
			m_VTuneEndSession = nullptr;
		}

		std::string m_Name;
		std::string m_Error;
		std::vector<Record> m_Records;
		size_t m_NumRecords = 0;
		DWORD m_ThreadId = 0;
		bool m_Active = false;
		bool m_InScope = false;
		int m_UProfFailures = 0;
		HANDLE m_ThreadProfiling = nullptr;
		int (*m_UProfResume)() = nullptr;
		int (*m_UProfPause)() = nullptr;
		void (*m_VTuneBeginScope)() = nullptr;
		void (*m_VTuneEndScope)() = nullptr;
		void (*m_VTuneEndSession)() = nullptr;
	};
}

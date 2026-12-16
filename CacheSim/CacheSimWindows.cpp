/*
Copyright (c) 2017, Insomniac Games
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

Redistributions of source code must retain the above copyright notice, this
list of conditions and the following disclaimer.

Redistributions in binary form must reproduce the above copyright notice, this
list of conditions and the following disclaimer in the documentation and/or
other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include "Precompiled.h"

#include "CacheSim.h"
#include "CacheSimInternals.h"
#include "CacheSimData.h"
#include "GenericHashTable.h"

#include <algorithm>
#include <intrin.h>
#include <stdarg.h>
#include <time.h>
#include <psapi.h>

#include "CacheSimCommon.inl"
/// By default we stomp ntdll!RtlpCallVectoredHandlers with a jump to our handler.
///
/// This is dirty, so at your option you can also attempt to use a regular vectored exception handler.
/// The problem with this is that there is a SRW lock internally in ntdll that protects the VEH list. 
/// When taking an exception for *every instruction* on *every thread* that lock is extremely contended.
/// This results in deadlocks on certain combinations of sleeps and syscalls, and only on some versions
/// of Windows. We haven't exactly figured that part out, so we developed this ugliness instead.
///
/// With USE_VEH_TRAMPOLINE enabled, the vectored exception handling code simply calls our routine directly
/// and doesn't bother with any locking or list walking. This can break things in theory, but seems OK
/// for us in practice because nothing else uses vectored exception handling. But YMMV.

#define USE_VEH_TRAMPOLINE 1

namespace CacheSim
{
    enum
    {
        kExceptionCodeFindHandlers = 0x10001,
        kExceptionCodeFindHandlersContext = 0x10002
    };

#if USE_VEH_TRAMPOLINE
    static uint8_t veh_stash[12];
    /// Return address of the call to RtlpCallVectoredHandlers that runs the exception handlers.
    static uintptr_t g_VehCallReturnAddress;
#else
    static PVOID g_Handler = 0;
#endif
    static uintptr_t g_RaiseExceptionAddress;

}

static uint64_t ReadSegmentBase(CacheSim::SegmentBase segment)
{
  // On x64 Windows, GS points to the TEB of the thread and FS has no base.
  // The trap handler runs on the traced thread, so this is the TEB of the traced thread.
  return segment == CacheSim::kSegmentGs ? reinterpret_cast<uint64_t>(NtCurrentTeb()) : 0;
}

static void GetCurrentThreadStackRange(uint64_t* low, uint64_t* high)
{
  const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  *high = reinterpret_cast<uint64_t>(tib->StackBase);

  // StackLimit moves down when the stack grows, so the low end is the base of the reservation.
  // The trap handler runs on the stack of the thread, so a local variable is inside it.
  MEMORY_BASIC_INFORMATION info;
  if (VirtualQuery(&info, &info, sizeof info))
    *low = reinterpret_cast<uint64_t>(info.AllocationBase);
  else
    *low = reinterpret_cast<uint64_t>(tib->StackLimit);
}

namespace CacheSim
{
  /// One entry of the unwind data (.pdata) of a module.
  struct FunctionRange
  {
    uint32_t m_Begin;     ///< RVA of the first byte.
    uint32_t m_End;       ///< RVA after the last byte.
    uint32_t m_Chained;   ///< 1 when the entry continues another function (UNW_FLAG_CHAININFO).
  };

  struct ModuleFunctions
  {
    uint64_t m_Base;
    uint64_t m_End;
    size_t   m_First;     ///< First entry in g_FunctionRanges.
    size_t   m_Count;
  };

  /// The function ranges of all modules, copied at capture start: the trap handler must not call
  /// the loader (RtlLookupFunctionEntry takes a lock), and a module can unload during the capture.
  /// Sorted by module base, and by RVA in each module.
  static std::vector<ModuleFunctions> g_ModuleFunctions;
  static std::vector<FunctionRange>   g_FunctionRanges;
}

static void BuildFunctionTable()
{
  using namespace CacheSim;
  g_ModuleFunctions.clear();
  g_FunctionRanges.clear();

  HMODULE modules[1024];
  DWORD bytes_needed = 0;
  if (!EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes_needed))
    return;
  const size_t module_count = std::min(sizeof modules, size_t(bytes_needed)) / sizeof modules[0];

  for (size_t i = 0; i < module_count; ++i)
  {
    const uint8_t* base = reinterpret_cast<const uint8_t*>(modules[i]);
    const IMAGE_DOS_HEADER* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
      continue;
    const IMAGE_NT_HEADERS64* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
      continue;
    const uint32_t image_size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!directory.VirtualAddress || directory.VirtualAddress + uint64_t(directory.Size) > image_size)
      continue;

    ModuleFunctions module;
    module.m_Base = uint64_t(base);
    module.m_End = uint64_t(base) + image_size;
    module.m_First = g_FunctionRanges.size();
    const RUNTIME_FUNCTION* functions = reinterpret_cast<const RUNTIME_FUNCTION*>(base + directory.VirtualAddress);
    const size_t function_count = directory.Size / sizeof(RUNTIME_FUNCTION);
    for (size_t f = 0; f < function_count; ++f)
    {
      const RUNTIME_FUNCTION& rf = functions[f];
      if (rf.EndAddress <= rf.BeginAddress || rf.EndAddress > image_size)
        continue;
      // UNWIND_INFO starts with Version (3 bits) and Flags (5 bits). An odd UnwindData refers to
      // the entry of another function.
      bool chained = (rf.UnwindData & 1) != 0;
      if (!chained && rf.UnwindData && rf.UnwindData < image_size)
        chained = ((base[rf.UnwindData] >> 3) & UNW_FLAG_CHAININFO) != 0;
      g_FunctionRanges.push_back({ rf.BeginAddress, rf.EndAddress, chained ? 1u : 0u });
    }
    module.m_Count = g_FunctionRanges.size() - module.m_First;
    std::sort(g_FunctionRanges.begin() + module.m_First, g_FunctionRanges.end(),
              [](const FunctionRange& a, const FunctionRange& b) { return a.m_Begin < b.m_Begin; });
    if (module.m_Count)
      g_ModuleFunctions.push_back(module);
  }
  std::sort(g_ModuleFunctions.begin(), g_ModuleFunctions.end(),
            [](const ModuleFunctions& a, const ModuleFunctions& b) { return a.m_Base < b.m_Base; });
}

/// The module that contains `address`, or null.
static const CacheSim::ModuleFunctions* FindModuleFunctions(uint64_t address)
{
  using namespace CacheSim;
  size_t low = 0, high = g_ModuleFunctions.size();
  while (low < high)
  {
    const size_t middle = (low + high) / 2;
    if (g_ModuleFunctions[middle].m_End <= address)
      low = middle + 1;
    else
      high = middle;
  }
  return low < g_ModuleFunctions.size() && g_ModuleFunctions[low].m_Base <= address ? &g_ModuleFunctions[low] : nullptr;
}

/// The part of the code that contains an address: one unwind data entry, or the gap between two
/// entries. Leaf functions without a stack frame have no unwind data, so they are in the gaps.
struct CodeRegion
{
  const CacheSim::ModuleFunctions* m_Module;   ///< Null outside the modules.
  size_t                           m_Index;    ///< 2 * entry + 1 in an entry, 2 * next entry in a gap.
  const CacheSim::FunctionRange*   m_Range;    ///< Null in a gap.
};

static CodeRegion FindCodeRegion(uint64_t address)
{
  using namespace CacheSim;
  CodeRegion region = { FindModuleFunctions(address), 0, nullptr };
  if (!region.m_Module)
    return region;
  const uint64_t rva = address - region.m_Module->m_Base;
  const FunctionRange* ranges = g_FunctionRanges.data() + region.m_Module->m_First;
  size_t low = 0, high = region.m_Module->m_Count;
  while (low < high)
  {
    const size_t middle = (low + high) / 2;
    if (ranges[middle].m_End <= rva)
      low = middle + 1;
    else
      high = middle;
  }
  const bool in_range = low < region.m_Module->m_Count && ranges[low].m_Begin <= rva;
  region.m_Index = 2 * low + (in_range ? 1 : 0);
  region.m_Range = in_range ? &ranges[low] : nullptr;
  return region;
}

static bool IsTailCallTarget(uint64_t jump_rip, uint64_t target)
{
  using namespace CacheSim;
  // A target with unwind data must be the start of a function.
  const CodeRegion to = FindCodeRegion(target);
  if (to.m_Range)
    return !to.m_Range->m_Chained && target == to.m_Module->m_Base + to.m_Range->m_Begin;

  // A target without unwind data, for example a leaf function without a stack frame: the jump
  // must leave the function with unwind data or the gap of the jump. A jump between two leaf
  // functions in one gap is not visible.
  const CodeRegion from = FindCodeRegion(jump_rip);
  return from.m_Module != to.m_Module || from.m_Index != to.m_Index;
}

// ProcessInstruction reads the 16 general purpose registers as one array that starts at Rax.
static_assert(offsetof(CONTEXT, Rcx) == offsetof(CONTEXT, Rax) + 8 * 1, "CONTEXT register order");
static_assert(offsetof(CONTEXT, Rsp) == offsetof(CONTEXT, Rax) + 8 * 4, "CONTEXT register order");
static_assert(offsetof(CONTEXT, Rdi) == offsetof(CONTEXT, Rax) + 8 * 7, "CONTEXT register order");
static_assert(offsetof(CONTEXT, R15) == offsetof(CONTEXT, Rax) + 8 * 15, "CONTEXT register order");

static void empty_func()
{
}

static int Backtrace2(uintptr_t callstack[], const PCONTEXT ctx)
{
  int i = 0;
  ULONGLONG image_base;
  UNWIND_HISTORY_TABLE target_gp;

  memset(&target_gp, 0, sizeof target_gp);

  CONTEXT ctx_copy;
  ctx_copy = *ctx; // Overkill

  while (i < CacheSim::kMaxCalls)
  {
    callstack[i++] = ctx_copy.Rip;

    PRUNTIME_FUNCTION pfunc = RtlLookupFunctionEntry(ctx_copy.Rip, &image_base, &target_gp);

    if (NULL == pfunc)
    {
      // This is a leaf function.
      ctx_copy.Rip = *(uintptr_t*)ctx_copy.Rsp;
      ctx_copy.Rsp += 8;
    }
    else
    {
      PVOID handler_data;
      DWORD64 establisher_frame;

      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, ctx_copy.Rip, pfunc, &ctx_copy, &handler_data, &establisher_frame, nullptr);
    }

    if (!ctx_copy.Rip)
      break;
  }

  return i;
}

/// Unwinds the stack of `ctx`. Frame 0 is the function of ctx->Rip. return_addresses[i] is the
/// return address of frame i and entry_rsps[i] the stack address that holds it.
static int UnwindStack(const CONTEXT* ctx, uint64_t* return_addresses, uint64_t* entry_rsps, int max_count)
{
  CONTEXT c = *ctx;
  int count = 0;
  while (count < max_count)
  {
    ULONG64 image_base;
    PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
    if (!function)
    {
      // A leaf function has no unwind data: the return address is at RSP.
      c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
      c.Rsp += 8;
    }
    else
    {
      PVOID handler_data;
      DWORD64 establisher_frame;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, function, &c, &handler_data, &establisher_frame, nullptr);
    }
    if (!c.Rip)
      break;
    return_addresses[count] = c.Rip;
    entry_rsps[count] = c.Rsp - 8;
    ++count;
  }
  return count;
}

/// Address range of CacheSim.dll. The handler does not simulate its own code, for example the
/// allocation tracking API that the traced program calls.
static uintptr_t s_SelfBegin;
static uintptr_t s_SelfEnd;

#if !USE_VEH_TRAMPOLINE
static LONG WINAPI StepFilter(_In_ struct _EXCEPTION_POINTERS* ExcInfo)
#else
static LONG WINAPI StepFilter(PEXCEPTION_RECORD ExceptionRecord, PCONTEXT ContextRecord)
#endif
{
#if USE_VEH_TRAMPOLINE
  // When a handler continues an exception, ntdll calls RtlpCallVectoredHandlers again for the
  // vectored continue handlers. The patch sends that call here too. Only the call for the exception
  // handlers processes the instruction, else each instruction counts two times.
  if (reinterpret_cast<uintptr_t>(_ReturnAddress()) != CacheSim::g_VehCallReturnAddress)
    return EXCEPTION_CONTINUE_SEARCH;

  _EXCEPTION_POINTERS ExcInfoStorage = { ExceptionRecord, ContextRecord };
  _EXCEPTION_POINTERS* ExcInfo = &ExcInfoStorage;
#endif
  using namespace CacheSim;
  if (STATUS_SINGLE_STEP == ExcInfo->ExceptionRecord->ExceptionCode)
  {
    // The trap flag stays clear: the exit code of the thread runs without tracing.
    if (s_ThreadState.m_Exiting)
      return EXCEPTION_CONTINUE_EXECUTION;

    // Make sure the thread state is up to date.
    LONG curr_gen = g_Generation;
    ud_t* ud = &s_ThreadState.m_Disassembler;

    if (s_ThreadState.m_Generation != curr_gen)
    {
      InitThreadState(curr_gen, GetCurrentThreadId());
    }


    const int core_index = s_ThreadState.m_LogicalCoreIndex;

    // Only trace threads we've mapped to cores. Ignore all others.
    if (g_TraceEnabled && core_index >= 0)
    {
      uintptr_t rip = ExcInfo->ContextRecord->Rip;

      if (rip == g_RaiseExceptionAddress)
      {
        // Patch any attempts to raise an exception so we don't crash.
        // This typically comes up trying to call OutputDebugString, which will raise an exception internally.
        rip = ExcInfo->ContextRecord->Rip = (uintptr_t) &empty_func;
        ExcInfo->ContextRecord->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
      }

      if (rip >= s_SelfBegin && rip < s_SelfEnd)
      {
        ExcInfo->ContextRecord->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
      }

      if (!s_ThreadState.m_TrackerStarted)
      {
        // One full unwind for each thread and capture. After it, the call tracker follows CALL and RET.
        uint64_t return_addresses[kMaxCalls];
        uint64_t entry_rsps[kMaxCalls];
        const int count = UnwindStack(ExcInfo->ContextRecord, return_addresses, entry_rsps, kMaxCalls);
        StartThreadTracker(rip, return_addresses, entry_rsps, count);
      }

      ProcessInstruction(core_index, ud, rip, &ExcInfo->ContextRecord->Rax);

      // Keep trapping.
      ExcInfo->ContextRecord->EFlags |= 0x100;
    }

    return EXCEPTION_CONTINUE_EXECUTION;
  }

  return EXCEPTION_CONTINUE_SEARCH;
}

__declspec(dllexport)
void CacheSimInit()
{
  using namespace CacheSim;
  // Note that this heap *has* to be non-serialized, because we can't have it trying to take any locks.
  // Doing so will deadlock the recording. So we rely on spin locks and a non-serialized heap instead.
  g_Stats.Init();
  ReadEnvironmentOptions();

  HMODULE h = LoadLibraryA("kernelbase.dll");
  g_RaiseExceptionAddress = (uintptr_t) GetProcAddress(h, "RaiseException");

  HMODULE self = nullptr;
  MODULEINFO self_info;
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(&CacheSimInit), &self) &&
      GetModuleInformation(GetCurrentProcess(), self, &self_info, sizeof self_info))
  {
    s_SelfBegin = reinterpret_cast<uintptr_t>(self_info.lpBaseOfDll);
    s_SelfEnd = s_SelfBegin + self_info.SizeOfImage;
  }

  // XSAVE writes an area whose size depends on the state components that the OS enables.
  int result[4] = { 0, 0, 0, 0 };
  __cpuid(result, 0);
  if (/* EAX: */ result[0] >= 0xD)
  {
    __cpuidex(result, 0xD, 0);
    CacheSim::SetXsaveAreaSize(uint32_t(/* EBX: */ result[1]));
  }
}

#if USE_VEH_TRAMPOLINE
static LONG WINAPI FindCallHandlers(struct _EXCEPTION_POINTERS* ExcInfo)
{
  using namespace CacheSim;
  if (ExcInfo->ExceptionRecord->ExceptionCode == kExceptionCodeFindHandlers)
  {
    // Raise another exception to get a context record that has RtlpCallVectoredHandlers in the stack:
    RaiseException(kExceptionCodeFindHandlersContext, 0, 1, ExcInfo->ExceptionRecord->ExceptionInformation);
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  else if (ExcInfo->ExceptionRecord->ExceptionCode == kExceptionCodeFindHandlersContext)
  {
    // Grab a backtrace from the exception we raised above:
    uintptr_t callstack[kMaxCalls];
    int frame_count = Backtrace2(callstack, ExcInfo->ContextRecord);
    if (0 == frame_count || kMaxCalls == frame_count)
      DebugBreak();

    // The third Rip in that backtrace should be after a call to RtlpCallVectoredHandlers,
    // so resolve the Rip-relative offset in that call instruction:
    uint8_t* call_rip = (uint8_t*) callstack[3];
    int32_t ofs;
    memcpy(&ofs, call_rip - 4, 4);
    g_VehCallReturnAddress = uintptr_t(call_rip);

    // Store the result to the argument we got in ExceptionInformation:
    uintptr_t* pResult = (uintptr_t*) ExcInfo->ExceptionRecord->ExceptionInformation[0];
    *pResult = (uintptr_t)(call_rip + ofs);
    return EXCEPTION_CONTINUE_EXECUTION;
  }
  
  return EXCEPTION_CONTINUE_SEARCH;
}
#endif

__declspec(dllexport)
/*!
\remarks
This function contains a table describing the offset inside the ntdll module where we can find the start of the symbol
RtlpCallVectoredHandlers. This symbol is not exported, so it's not possible to get its location
with a call to GetProcAddress(). If you have a version of NTDLL not in this list and need to
use CacheSim, update the table in this function per the comment below.
*/
bool CacheSimStartCapture()
{
  using namespace CacheSim;
  if (g_TraceEnabled)
  {
    return false;
  }

  if (IsDebuggerPresent())
  {
    OutputDebugStringA("CacheSimStartCapture: Refusing to trace when the debugger is attached.\n");
    DebugBreak();
    return false;
  }

  // Reset.
  ResetCaptureCounters();

  // Before the other threads stop: one of them can hold the heap lock.
  BuildFunctionTable();

  HANDLE thread_handles[ARRAY_SIZE(s_CoreMappings)];
  int thread_count = 0;

  DWORD my_thread_id = GetCurrentThreadId();
  for (int i = 0, count = s_CoreMappingCount; i < count; ++i)
  {
    const auto& mapping = s_CoreMappings[i];
    if (mapping.m_ThreadId == my_thread_id)
      continue;

    if (HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, (DWORD)mapping.m_ThreadId))
    {
      // The mapping can outlive its thread, and Windows can give the ID to a thread of another process.
      if (GetProcessIdOfThread(h) == GetCurrentProcessId())
        thread_handles[thread_count++] = h;
      else
        CloseHandle(h);
    }
  }

  // Suspend all threads that aren't this thread.
  for (int i = 0; i < thread_count; ++i)
  {
    DWORD suspend_count = SuspendThread(thread_handles[i]);
    if (int(suspend_count) < 0)
      DebugBreak(); // Failed to suspend thread
  }

  // Make reasonably sure they've all stopped.
  Sleep(1000);

  InterlockedIncrement((LONG*)&g_Generation);

  g_TraceEnabled = 1;

#if !USE_VEH_TRAMPOLINE
  // Install exception filter to do the tracing.
  if (!g_Handler)
  {
    g_Handler = AddVectoredExceptionHandler(1, StepFilter);
    if (!g_Handler)
    {
      DebugBreak(); // Failed to install vectored exception handler
    }
  }
#else
  {
    static bool trampoline_installed = false;

    if (!trampoline_installed)
    {
      PVOID find_handler = AddVectoredExceptionHandler(1, FindCallHandlers);
      if (!find_handler)
      {
        DebugBreak();
      }
      uintptr_t callveh_ptr = 0;
      uintptr_t *exception_args = &callveh_ptr;
      RaiseException(kExceptionCodeFindHandlers, 0, 1, (ULONG_PTR*)&exception_args);
      RemoveVectoredExceptionHandler(find_handler);
      if (callveh_ptr == 0)
      {
        DebugBreak();
      }

      uint8_t* addr = (uint8_t*)callveh_ptr;
      DWORD old_prot;
      if (!VirtualProtect((uint8_t*)(uintptr_t(addr) & ~4095ull), 8192, PAGE_EXECUTE_READWRITE, &old_prot))
      {
        DebugBreak();
      }

      uintptr_t target = (uintptr_t)&StepFilter;
      const uint8_t a0 = uint8_t(target >> 56);
      const uint8_t a1 = uint8_t(target >> 48);
      const uint8_t a2 = uint8_t(target >> 40);
      const uint8_t a3 = uint8_t(target >> 32);
      const uint8_t a4 = uint8_t(target >> 24);
      const uint8_t a5 = uint8_t(target >> 16);
      const uint8_t a6 = uint8_t(target >> 8);
      const uint8_t a7 = uint8_t(target >> 0);

      uint8_t replacement[] =
      {
        0x48, 0xb8, a7, a6, a5, a4, a3, a2, a1, a0,   // mov rax, addr (64-bit abs)
        0xff, 0xe0                                    // jmp rax
      };

      static_assert(sizeof replacement == sizeof veh_stash, "This needs to match in size");

      memcpy(veh_stash, addr, sizeof veh_stash);
      memcpy(addr, replacement, sizeof replacement);

      FlushInstructionCache(GetCurrentProcess(), addr, sizeof replacement);

      if (!VirtualProtect((uint8_t*)(uintptr_t(addr) & ~4095ull), 8192, old_prot, &old_prot))
      {
        DebugBreak();
      }

      trampoline_installed = true;
    }
  }

#endif

  for (int i = 0; i < thread_count; ++i)
  {
    CONTEXT ctx;
    ZeroMemory(&ctx, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL;

    // Enable trap flag for thread.
    if (GetThreadContext(thread_handles[i], &ctx))
    {
      ctx.EFlags |= 0x100;
      SetThreadContext(thread_handles[i], &ctx);
    }
  }

  // Resume all other threads.
  for (int i = 0; i < thread_count; ++i)
  {
    ResumeThread(thread_handles[i]);
  }

  for (int i = 0; i < thread_count; ++i)
  {
    CloseHandle(thread_handles[i]);
  }

  // Finally enable trap flag for calling thread.
  __writeeflags(__readeflags() | 0x100);

  return true;
}

void DisableTrapFlag()
{
  __writeeflags(__readeflags() & ~0x100);

  // Give the thread a few instructions to run so we're definitely not tracing.
  //Thread::NanoPause();
  Sleep(0);
  Sleep(0);
  Sleep(0);
}

void GetFilenameForSave(char* filename, size_t bufferSize)
{
  char executable_filename[512];
  const char* executable_name = "unknown";
  if (0 != GetModuleFileNameA(NULL, executable_filename, ARRAY_SIZE(executable_filename)))
  {
    if (char* p = strrchr(executable_filename, '\\'))
    {
      ++p;
      if (char* dot = strchr(p, '.'))
      {
        executable_name = p;
        *dot = '\0';
      }
    }
  }

  _snprintf_s(filename, bufferSize, bufferSize, "%s_%u.csim", executable_name, (uint32_t)time(nullptr));
}

void GetModuleList(ModuleList* moduleList)
{
  HMODULE modules[1024];
  DWORD bytes_needed = 0;
  if (EnumProcessModules(GetCurrentProcess(), modules, sizeof modules, &bytes_needed))
  {
     size_t bytes = std::min(sizeof modules, size_t(bytes_needed));
     size_t nmods = bytes / sizeof modules[0];

    for (size_t i = 0; i < nmods; ++i)
    {
      HMODULE mod = modules[i];
      MODULEINFO modinfo;
      if (GetModuleInformation(GetCurrentProcess(), mod, &modinfo, sizeof modinfo))
      {
        if (DWORD namelen = GetModuleFileNameExA(GetCurrentProcess(), mod, moduleList->m_Infos[i].m_Filename, sizeof moduleList->m_Infos[i].m_Filename))
        {
          moduleList->m_Infos[i].m_StartAddrInMemory = static_cast<void*>(mod);
          moduleList->m_Infos[i].m_SegmentOffset = 0; // Only used on linux
          moduleList->m_Infos[i].m_Length = modinfo.SizeOfImage;
          moduleList->m_Count++;
        }
      }
    }
  }

}

__declspec(dllexport)
void CacheSimRemoveHandler()
{
#if !USE_VEH_TRAMPOLINE
  if (CacheSim::g_Handler)
  {
    RemoveVectoredExceptionHandler(CacheSim::g_Handler);
    CacheSim::g_Handler = nullptr;
  }
#endif
}

__declspec(dllexport)
uint64_t CacheSimGetCurrentThreadId()
{
  return GetCurrentThreadId();
}
// A thread that exits runs more code after the loader frees its TLS, and the trap handler reads
// s_ThreadState from TLS. DLL_THREAD_DETACH comes before the loader frees the TLS. The next trap
// sees m_Exiting and does not set the trap flag again, so the rest of the exit is not traced.
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
  if (reason == DLL_THREAD_DETACH)
  {
    CacheSim::s_ThreadState.m_Exiting = true;
    CacheSimSetThreadCoreMapping(GetCurrentThreadId(), -1);
  }
  return TRUE;
}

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

#include <sched.h>
#include <error.h>
#include <errno.h>
#include <time.h>
#include <asm/prctl.h>
#include <execinfo.h>
#include <link.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>

struct CONTEXT
{
  int64_t Rax;
  int64_t Rcx;
  int64_t Rdx;
  int64_t Rbx;
  int64_t Rsp;
  int64_t Rbp;
  int64_t Rsi;
  int64_t Rdi;
  int64_t R8;
  int64_t R9;
  int64_t R10;
  int64_t R11;
  int64_t R12;
  int64_t R13;
  int64_t R14;
  int64_t R15;
  int64_t Rip;
};


static struct sigaction g_OldSigAction;
static bool g_SignalHandlerInstalled = false;
extern "C" void CacheSimRemoveHandler();

static void DebugBreak()
{
  if (g_SignalHandlerInstalled)
  {
    CacheSimRemoveHandler();
  }
  asm volatile("int $3\n");
}

// Must include this AFTER declaring CONTEXT
#include "CacheSimCommon.inl"

// Missing libc syscalls
static int arch_prctl(int code, unsigned long* addr)
{
  return syscall(SYS_arch_prctl, code, addr);
}

uint64_t CacheSimGetCurrentThreadId()
{
  return (uint64_t)syscall(SYS_gettid);
}

static void ConvertToWinStyleContext(CONTEXT* out, const mcontext_t* in)
{
  out->Rax = in->gregs[REG_RAX];
  out->Rcx = in->gregs[REG_RCX];
  out->Rdx = in->gregs[REG_RDX];
  out->Rbx = in->gregs[REG_RBX];
  out->Rsp = in->gregs[REG_RSP];
  out->Rbp = in->gregs[REG_RBP];
  out->Rsi = in->gregs[REG_RSI];
  out->Rdi = in->gregs[REG_RDI];
  out->R8 = in->gregs[REG_R8];
  out->R9 = in->gregs[REG_R9];
  out->R10 = in->gregs[REG_R10];
  out->R11 = in->gregs[REG_R11];
  out->R12 = in->gregs[REG_R12];
  out->R13 = in->gregs[REG_R13];
  out->R14 = in->gregs[REG_R14];
  out->R15 = in->gregs[REG_R15];
  out->Rip = in->gregs[REG_RIP];
}

static void GetCurrentThreadStackRange(uint64_t* low, uint64_t* high)
{
  // pthread_getattr_np allocates memory, which is not safe in a signal handler.
  // Without a range, stack accesses count as ordinary data.
  *low = 0;
  *high = 0;
}

static bool IsTailCallTarget(uint64_t jump_rip, uint64_t target)
{
  // The function ranges of .eh_frame are not read yet: a tail call stays in the frame of its caller.
  (void)jump_rip;
  (void)target;
  return false;
}

static uint64_t ReadSegmentBase(CacheSim::SegmentBase segment)
{
  unsigned long base = 0;
  arch_prctl(segment == CacheSim::kSegmentFs ? ARCH_GET_FS : ARCH_GET_GS, &base);
  return (uint64_t)base;
}

static void HandleTrap(int signo, siginfo_t* siginfo, void* ucontext_param)
{
  using namespace CacheSim;

  if (g_TraceEnabled == false)
  {
    // Clear the trap bit
    ((ucontext_t*)ucontext_param)->uc_mcontext.gregs[REG_EFL] &= ~(0x100ull);
    return;
  }

  // Make sure the thread state is up to date.
  int curr_gen = g_Generation;
  ud_t* ud = &s_ThreadState.m_Disassembler;

  if (s_ThreadState.m_Generation != curr_gen)
  {
    InitThreadState(curr_gen, CacheSimGetCurrentThreadId());
  }


  const int core_index = s_ThreadState.m_LogicalCoreIndex;

  // Only trace threads we've mapped to cores. Ignore all others.
  if (g_TraceEnabled && core_index >= 0)
  {
    CONTEXT context;
    ConvertToWinStyleContext(&context, &((ucontext_t*)ucontext_param)->uc_mcontext);

    uintptr_t rip = context.Rip;
    if (!s_ThreadState.m_TrackerStarted)
    {
      // One backtrace for each thread and capture. It gives no stack addresses, so the call
      // tracker ends these frames at their RET.
      void* callstack[kMaxCalls];
      const int frame_count = backtrace(callstack, kMaxCalls);
      uint64_t return_addresses[kMaxCalls];
      int count = 0;
      for (int i = 1; i < frame_count; ++i)
        return_addresses[count++] = reinterpret_cast<uint64_t>(callstack[i]);
      StartThreadTracker(rip, return_addresses, nullptr, count);
    }

    ProcessInstruction(core_index, ud, rip, reinterpret_cast<const uint64_t*>(&context.Rax));
  }
}

static char executable_filepath[512];

void CacheSimInit()
{
  using namespace CacheSim;
  g_Stats.Init();
  ReadEnvironmentOptions();

  int len = readlink("/proc/self/exe", executable_filepath, ARRAY_SIZE(executable_filepath));

  if (len == -1 || len == ARRAY_SIZE(executable_filepath))
  {
    DebugBreak();
  }

  executable_filepath[len] = '\0';

  // Force backtrace to do its initialization here, outside of the signal handler
  void* callstack[kMaxCalls];
  backtrace(callstack, kMaxCalls);

}

static void ContinueProcess(const pid_t pid)
{
  int   status;
  pid_t p;

  do
  {
    if (kill(pid, SIGCONT) == -1)
    {
      DebugBreak();
    }

    do
    {
      status = 0;
      p = waitpid(pid, &status, WUNTRACED | WCONTINUED);
    } while (p == (pid_t)-1 && errno == EINTR);

    if (p != pid)
    {
      DebugBreak();
    }

  } while (WIFSTOPPED(status));

  return;
}

bool CacheSimStartCapture()
{
  using namespace CacheSim;
  if (g_TraceEnabled)
  {
    return false;
  }

  // Reset.
  ResetCaptureCounters();

  pid_t child = fork();
  if (child != 0)
  {
    // Parent process
    __sync_fetch_and_add(&g_Generation, 1);

    g_TraceEnabled = 1;

    if (g_SignalHandlerInstalled == false)
    {
      struct sigaction action;
      action.sa_sigaction = HandleTrap;
      sigemptyset(&action.sa_mask);
      action.sa_flags = SA_SIGINFO;
      int ok = sigaction(SIGTRAP, &action, &g_OldSigAction);

      if (ok != 0)
      {
        DebugBreak(); // Failed to install signal handler
      }

      g_SignalHandlerInstalled = true;
    }

    // We're in the main process. We need to make ourselves traceable
    prctl(PR_SET_DUMPABLE, (long)1);
    prctl(PR_SET_PTRACER, (long)child);

    int status;
    // Wait for child to finish hooking us
    wait(&status);

    // Wait for child to exit
    wait(&status);
  }
  else
  {
    // Trace parent and then die.
    pid_t tids[ARRAY_SIZE(s_CoreMappings)];
    int thread_count = 0;

    for (int i = 0, count = s_CoreMappingCount; i < count; ++i)
    {
      const auto& mapping = s_CoreMappings[i];

      int ok = -1;
      do
      {
        ok = ptrace(PTRACE_ATTACH, mapping.m_ThreadId, nullptr, nullptr);
        if (errno == ESRCH)
        {
          fprintf(stderr, "Thread %ld no longer exists.\n", mapping.m_ThreadId);
        }
      } while (ok == -1 && (errno == EFAULT || errno == ESRCH));

      if (ok != -1)
      {
        tids[thread_count++] = mapping.m_ThreadId;
        // Wait for the attachment to thread to stop
        int status;
        waitpid((pid_t)mapping.m_ThreadId, &status, 0);
      }
      else
      {
        fprintf(stderr, "Failed to stop thread %ld: %s\n", mapping.m_ThreadId, strerror(errno));
      }
    }

    for (int i = 0; i < thread_count; i++)
    {
      struct user_regs_struct regs;
      int ok = ptrace(PTRACE_GETREGS, tids[i], nullptr, &regs);
      if (ok != 0) DebugBreak();
      regs.eflags |= 0x100;
      ok = ptrace(PTRACE_SETREGS, tids[i], nullptr, &regs);
      if (ok != 0) DebugBreak();
    }

    // Detach all threads
    for (int i = 0; i < thread_count; ++i)
    {
      int ok = -1;
      do
      {
        ok = ptrace(PTRACE_DETACH, tids[i], nullptr, nullptr);
      } while (ok == -1 && (errno == EBUSY || errno == EFAULT || errno == ESRCH));
    }
    ContinueProcess(getppid());
    exit(0);
  }

  return true;
}

static int RecordModule(struct dl_phdr_info* info, size_t size, void* data)
{
  ModuleList* modules = reinterpret_cast<ModuleList*>(data);
  modules->m_ModuleCallbacks++;
  if (modules->m_Count == ARRAY_SIZE(modules->m_Infos))
  {
    fprintf(stderr, "Cannot record additional modules. Increase the ModuleList::m_Infos buffer size.\n");
    return -1;
  }

  for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++)
  {
    const ElfW(Phdr)& header = info->dlpi_phdr[i];

    // Find the executable segment
    if ((header.p_flags & PF_X) && (header.p_type == PT_LOAD))
    {
      ModuleInfo& module = modules->m_Infos[modules->m_Count];
      if (info->dlpi_addr == getauxval(AT_SYSINFO_EHDR))
      {
        // vdso section.
        continue;
      }

      module.m_StartAddrInMemory = (void*)info->dlpi_addr;
      module.m_SegmentOffset = (void*)header.p_vaddr;
      module.m_Length = header.p_memsz;

      bool hasName = (info->dlpi_name != nullptr) && (info->dlpi_name[0] != '\0');
      if (!hasName && (modules->m_ModuleCallbacks == 1))
      {
        // This is the main executable.
        strcpy(module.m_Filename, executable_filepath);
      }
      else if (hasName)
      {
        strcpy(module.m_Filename, info->dlpi_name);       
      }
      else
      {
        fprintf(stderr, "Failed to get name for module at address!!: %p\nSkipping\n", (int*)info->dlpi_addr);
        continue;
      }
      modules->m_Count++;
      return 0;
    }
  }

  return 0;
}

void DisableTrapFlag()
{
  // Clear our trap flag
  asm volatile("pushf\n"
               "andl $0xFFFFFFFFFFFFFEFF, (%rsp)\n"
               "popf\n");


  // Give the thread a few instructions to run so we're definitely not tracing.
  usleep(0);
  usleep(0);
  usleep(0);
}

void GetFilenameForSave(char* filename, size_t bufferSize)
{
  const char* executable_name = "unknown";
  if (char* p = strrchr(executable_filepath, '/'))
  {
    ++p;
    executable_name = p;
  }

  if (bufferSize < ARRAY_SIZE(executable_filepath))
  {
    DebugBreak();
  }

  snprintf(filename, bufferSize, "%s_%u.csim", executable_name, (uint32_t)time(nullptr));
}

void GetModuleList(ModuleList* moduleList)
{
  dl_iterate_phdr(RecordModule, moduleList);
}

void CacheSimRemoveHandler()
{
  sigaction(SIGTRAP, &g_OldSigAction, nullptr);
  g_SignalHandlerInstalled = false;
}

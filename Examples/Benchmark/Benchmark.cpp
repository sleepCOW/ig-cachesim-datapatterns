// Benchmark.cpp - measures the capture speed of CacheSim.
//
// Usage:
//   Benchmark loop    [elements]            one thread, plain loop
//   Benchmark calls   [elements] [depth]    one thread, one call and one return per element,
//                                           at `depth` extra frames below main
//   Benchmark threads [count] [elements]    `count` traced threads, plain loop
//
// The capture summary on stderr gives the instruction count. Rate = instructions / traced seconds.

#include "CacheSim/CacheSim.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <thread>
#include <vector>
#include <atomic>

#if defined(_MSC_VER)
#define NOINLINE __declspec(noinline)
#else
#define NOINLINE __attribute__((noinline))
#endif

static CacheSim::DynamicLoader g_Cs;

static double Seconds(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b)
{
  return std::chrono::duration<double>(b - a).count();
}

NOINLINE static int64_t SumArray(const int32_t* data, int n)
{
  int64_t s = 0;
#if defined(_MSC_VER)
#pragma loop(no_vector)
#endif
  for (int i = 0; i < n; ++i)
    s += data[i];
  return s;
}

NOINLINE static int32_t GetAt(const int32_t* data, int i)
{
  return data[i];
}

NOINLINE static int64_t SumArrayCalls(const int32_t* data, int n)
{
  int64_t s = 0;
  for (int i = 0; i < n; ++i)
    s += GetAt(data, i);
  return s;
}

NOINLINE static int64_t AtDepth(int depth, const int32_t* data, int n, bool calls)
{
  if (depth > 0)
    return AtDepth(depth - 1, data, n, calls) + 1;
  return calls ? SumArrayCalls(data, n) : SumArray(data, n);
}

static std::vector<int32_t> MakeData(int n)
{
  std::vector<int32_t> v(n);
  for (int i = 0; i < n; ++i)
    v[i] = i;
  return v;
}

static int RunSingle(int n, bool calls, int depth)
{
  std::vector<int32_t> data = MakeData(n);

  const auto a = std::chrono::steady_clock::now();
  volatile int64_t native_result = AtDepth(depth, data.data(), n, calls);
  const auto b = std::chrono::steady_clock::now();

  g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), 0);
  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }
  const auto c = std::chrono::steady_clock::now();
  volatile int64_t traced_result = AtDepth(depth, data.data(), n, calls);
  const auto d = std::chrono::steady_clock::now();
  g_Cs.End();

  printf("mode=%s elements=%d depth=%d native_s=%.6f traced_s=%.3f results_equal=%d\n",
    calls ? "calls" : "loop", n, depth, Seconds(a, b), Seconds(c, d), int(native_result == traced_result));
  return 0;
}

static int RunThreads(int thread_count, int n)
{
  struct Worker
  {
    std::vector<int32_t> m_Data;
    std::atomic<bool>    m_Ready{ false };
    std::atomic<bool>    m_Done{ false };
    int64_t              m_Result = 0;
  };

  std::vector<Worker> workers(thread_count);
  std::atomic<bool> go{ false };
  std::atomic<bool> exit_now{ false };
  std::vector<std::thread> threads;

  for (int i = 0; i < thread_count; ++i)
  {
    workers[i].m_Data = MakeData(n);
    threads.emplace_back([&, i]()
    {
      g_Cs.SetThreadCoreMapping(g_Cs.GetCurrentThreadId(), i % 8);
      workers[i].m_Ready = true;
      while (!go)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      workers[i].m_Result = SumArray(workers[i].m_Data.data(), n);
      workers[i].m_Done = true;
      // A traced thread must not exit before the capture ends: its TLS goes away on exit.
      while (!exit_now)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    while (!workers[i].m_Ready)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  if (!g_Cs.Start())
  {
    fprintf(stderr, "Start failed\n");
    return 2;
  }

  const auto a = std::chrono::steady_clock::now();
  go = true;
  for (Worker& w : workers)
  {
    while (!w.m_Done)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const auto b = std::chrono::steady_clock::now();
  g_Cs.End();

  exit_now = true;
  for (std::thread& t : threads)
    t.join();

  printf("mode=threads threads=%d elements=%d wall_s=%.3f\n", thread_count, n, Seconds(a, b));
  return 0;
}

int main(int argc, char* argv[])
{
  if (!g_Cs.Init())
    return 1;

  const char* mode = argc > 1 ? argv[1] : "loop";

  if (0 == strcmp(mode, "loop"))
    return RunSingle(argc > 2 ? atoi(argv[2]) : 200000, false, 0);
  if (0 == strcmp(mode, "calls"))
    return RunSingle(argc > 2 ? atoi(argv[2]) : 100000, true, argc > 3 ? atoi(argv[3]) : 0);
  if (0 == strcmp(mode, "threads"))
    return RunThreads(argc > 2 ? atoi(argv[2]) : 4, argc > 3 ? atoi(argv[3]) : 200000);

  fprintf(stderr, "Usage: Benchmark loop [elements] | calls [elements] [depth] | threads [count] [elements]\n");
  return 1;
}

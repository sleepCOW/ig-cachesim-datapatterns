Capture
=======

This page tells how a program records a capture: the API, the environment variables, threads,
tracked allocations, the speed of the capture and its limits.

API
---

`CacheSim/CacheSim.h` declares the C functions of `CacheSim.dll`. `CacheSim::DynamicLoader`
loads the DLL at run time, so the program does not link to it.

| Function                                 | DynamicLoader                        | What it does |
|------------------------------------------|--------------------------------------|--------------|
| `CacheSimInit()`                         | `Init()` (loads the DLL and calls it) | Installs the trap handler. Call it one time. |
| `CacheSimGetCurrentThreadId()`           | `GetCurrentThreadId()`               | Gives the ID of the thread that calls it, for `SetThreadCoreMapping`. |
| `CacheSimSetThreadCoreMapping(id, core)` | `SetThreadCoreMapping(id, core)`     | Gives a thread a simulated core, 0 to 7. The value -1 removes the thread. |
| `CacheSimStartCapture()`                 | `Start()`                            | Starts a capture. Returns false when a capture runs or a debugger is attached. |
| `CacheSimEndCapture(save)`               | `End()` saves, `Cancel()` discards   | Stops the capture and writes the file. |
| `CacheSimSetCacheModel(name)`            | `SetCacheModel(name)`                | Selects `"jaguar"` (default) or `"zen2"` for the next captures. Returns false for an unknown name. |
| `CacheSimSetOutputFile(path)`            | `SetOutputFile(path)`                | Sets the file of the next captures. A path that ends with `/` or `\` is a folder. |
| `CacheSimGetLastCaptureFile()`           | `GetLastCaptureFile()`               | Gives the path of the last capture file, or `""`. |
| `CacheSimTrackAlloc(ptr, size, tag)`     | `TrackAlloc(ptr, size, tag)`         | Adds an allocation with a tag to the memory view. |
| `CacheSimTrackFree(ptr)`                 | `TrackFree(ptr)`                     | Marks a tracked allocation as freed. |
| `CacheSimRemoveHandler()`                | `RemoveHandler()`                    | Removes the trap handler. |

`CacheSim.h` includes `Windows.h`. If `Windows.h` conflicts with other headers of the program
(raylib is an example), put the CacheSim calls in a separate source file. See
`Examples/RaylibSwarm/SwarmCacheSim.cpp`.

For an Unreal Engine game, use the hooks in `Integrations/Unreal`. They load the DLL with the
engine API and do not include `Windows.h`. See [Unreal Engine](Unreal.md).

Environment variables
---------------------

`CacheSimInit` reads these variables. The API calls above can change the values later.

| Variable           | Value                     | Effect |
|--------------------|---------------------------|--------|
| `CACHESIM_MODEL`   | `jaguar` or `zen2`        | Selects the CPU model. |
| `CACHESIM_OUTPUT`  | A file, or a folder that ends with `/` or `\` | Sets where the captures go. |
| `CACHESIM_HEATMAP` | `0`                       | Disables the page counters of the memory view. They use about 1.3 KB for each touched 4 KB page. |

Capture files
-------------

The default file name is `<executable>_<seconds since 1970>.csim` in the current folder.
CacheSim makes the folders of the output path when they do not exist.

The file format is version 3. It keeps the version 2 data, so the original CacheSimUI can open
the file. A table of sections after the version 2 header holds the new data:

| Section | Content |
|---------|---------|
| 1  | Capture information: model, cache geometry, time, decoder counters, fill totals. |
| 2  | Fill counters of each node (instruction address and call path). |
| 3  | Used-bytes histograms of each instruction address. |
| 4  | Instructions that the decoder did not know, with their bytes. |
| 5  | Traced threads: ID, core, stack range, instructions. |
| 6, 7, 8 | Per-call data: functions, call paths, totals. |
| 9, 10 | Tracked allocations and their tags. |
| 11 | Page counters of the memory view. |
| 12 | Fills of each node that a write of another core ended. |
| 13 | Capture flags. A capture without section 13 comes from CacheSim 4423c3e or earlier: on Windows 11 build 26200 it counts each instruction, read and write two times. |
| 100, 101 | Symbols that CacheSimReport stored. |

Threads
-------

* CacheSim traces only threads that have a core. Give the cores before `Start()`.
  `Start()` stops the threads that have a core, sets their trap flag, and lets them continue.
  It waits 1 second for the threads to stop.
* Threads that start during a capture are not traced.
* When a traced thread exits during a capture, CacheSim stops the trace of the thread at
  `DLL_THREAD_DETACH`. The data of the thread stays in the capture.
* Cores 0 to 3 share a Jaguar module or a Zen 2 core complex. Cores 4 to 7 are the second
  module or core complex. A write of one core removes the line from the caches of the other
  cores. See "Sharing between cores" in [Metrics](Metrics.md).
* The simulation runs under one global lock. The order of the accesses of different threads is
  the order in which their traps get the lock. It is not the order in real time.

Tracked allocations
-------------------

The memory view gives the touched memory to owners. Tracked allocations are the owners that you
control: the tag of an allocation names the kind of data, for example `"Particles"`.

1. Call `TrackAlloc(ptr, size, tag)` after each allocation.
2. Call `TrackFree(ptr)` before the memory returns to the allocator.
3. Call both also outside a capture. The memory view needs the allocations that exist when
   the capture starts.

```cpp
void* Allocate(size_t size, const char* tag)
{
  void* p = malloc(size);
  cachesim.TrackAlloc(p, size, tag);
  return p;
}

void Free(void* p)
{
  cachesim.TrackFree(p);
  free(p);
}
```

CacheSim copies the tag text: at most 63 characters, and at most 4096 different tags. The tag text
can be in a temporary buffer, or in one buffer that the program writes again for each tag.
Allocations that the program frees during a capture stay in the capture with a "freed" flag.

The page counters have no time. If the program frees a block and allocates a block with another
tag at the same address during one capture, the touched bytes count for both tags. The reports
show the number of these shared bytes.

Speed
-----

The Benchmark example measures the capture speed. These values come from an AMD desktop CPU
with Windows 11:

| Case                                   | Instructions | Time   | Rate         |
|----------------------------------------|--------------|--------|--------------|
| One thread, a loop over an array       | 0.70 M       | 1.02 s | 0.69 M per s |
| One thread, one call for each element  | 1.00 M       | 1.46 s | 0.69 M per s |
| Four threads, a loop on each thread    | 2.81 M       | 1.11 s | 2.5 M per s  |

The start of a capture adds 1 second. A frame of 20 M instructions on one thread takes about
30 seconds.

Limits
------

**Do not throw C++ exceptions during a capture.** CacheSim replaces `RaiseException` with an
empty function during a capture, so that `OutputDebugString` cannot stop the trace. A throw then
does not unwind, and the program fails.

* `longjmp` works. The call tracker ends the frames that the jump leaves.
* AVX-512 (EVEX) instructions count as unknown instructions. CacheSim does not simulate their
  memory accesses. The reports show the number of unknown instructions.
* Gather instructions count as operands without size. CacheSim does not simulate them.
* Non-temporal stores go through the caches like normal stores.
* The model has no hardware prefetcher. It simulates software prefetch instructions.
* The model does not simulate time or the TLB. The numbers are counts, not cycles.
* CacheSim traces only user-mode code. A system call is one instruction.
* A debugger must not be attached: `Start()` refuses to trace.

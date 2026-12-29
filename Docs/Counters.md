Verify findings on the real CPU
===============================

CacheSim simulates the caches and counts fills. It does not measure time. A CacheSim finding, for example a
function with many fills at low utilization, does not prove that the program loses time. The real CPU has
hardware prefetchers, a store buffer, out-of-order execution and larger caches, and the time can go to other
limits, for example the instruction fetch.

**Rule: before you propose or make a change for a CacheSim finding, verify on the target CPU that the finding
causes stalls in the pipeline.** Verify again after the change, to measure the effect in time.

This page gives the method. The tools are different for each CPU vendor. See
[Architectures and tools](#architectures-and-tools).

When to verify
--------------

The verification is a step of the CacheSim workflow:

1. Capture the range and read the reports (see [Reports](Reports.md)).
2. Find the cause of each finding (see the agent guide, `.claude/skills/cachesim/SKILL.md`).
3. **Verify the findings on the target CPU** (this page).
4. Propose the change for the confirmed findings only.
5. After the change, capture again (`CacheSimReport compare`) and verify again.

What to verify
--------------

Answer three questions for the range of the capture:

| Question | Measurement | A sign of a memory cost |
|----------|-------------|-------------------------|
| Does the range stall? | Core cycles, instructions, IPC. Stall cycles by cause: loads that block the retire queue, full store queue, empty op queue. | Low IPC (below about 1) with a large share of retire queue stalls. |
| Do the lines that CacheSim counts really come from beyond the L2? | Demand fills of the L1 data cache by source: L2, L3, other core complex, DRAM. | Many fills from the L3 and DRAM for each execution. |
| Do the functions of the findings wait for memory? | Precise samples of the loads: latency and data source of each sampled load, by function. | The functions of the findings are near the top of the measured miss latency. |

Classify each finding:

| Result | Typical evidence | Action |
|--------|------------------|--------|
| Confirmed | Low IPC in the part, retire queue stalls in 20 % or more of its cycles, the function is near the top of the measured miss latency. | Propose the change. Give the measured numbers next to the CacheSim numbers. |
| Partly confirmed | Many CacheSim fills, but few measured misses: sequential access that the prefetchers hide. Or the front end limits the part, not the data. | Lower the priority. Tell why. |
| Not confirmed | High IPC, few data stalls, small measured miss latency of the function. | Do not propose a data layout change for this finding. |
| Not verified | The tools or the target CPU are not available. | Say so in the report. Do not present the finding as a proven time cost. |

The values in the table are guide values from one study, not limits. Example: in the Slate tick of a Lyra
Shipping build on a Ryzen 9 5900X (Zen 3), the range had an IPC of 0.50. The prepass, which CacheSim marked
as bad, had an IPC of 0.20 and retire queue stalls in 39 % of its cycles. The renderer part, which CacheSim
marked as good, had an IPC of 0.99. Over 90 functions, the CacheSim wasted bytes had a rank correlation of 0.68
with the measured miss latency.

The method
----------

1. **Same build, same range, same input.** Use the build, the trigger and the scene of the capture. A run makes
   a capture or a counter measurement, never both: the single-step trace changes all counters.
2. **Counter session.** The program measures N executions of the range on one thread: the time and the core
   cycles of each execution, exactly. The Unreal hooks have it (`CacheSimCounters.h`, see
   [Unreal Engine](Unreal.md)). Other C++ programs use `Tools/Counters/CounterSession.h`.
3. **Hardware counters only inside the range.** The program marks each execution for the profiler of the CPU
   vendor: it resumes and pauses uProf, or it makes an ITT task for VTune. The profiler samples the hardware
   counters. A filter keeps the samples of the thread of the range.
4. **Many executions, two runs.** Measure 2000 or more executions. Make two runs of each event set, to show the
   spread between runs. Make one run without a profiler, to measure the overhead of the profiler.
5. **Compare with CacheSim.** The scripts in `Tools/Counters` put the measured numbers next to the CacheSim
   numbers of the same range: totals, parts and functions.

Architectures and tools
-----------------------

| Target CPU | Status | Tool | Documentation |
|------------|--------|------|---------------|
| AMD Zen, Windows | **Done.** Validated on Zen 3 (Ryzen 9 5900X, family 19h model 21h). | AMD uProf 4.1 or later | [Tools/Counters/AMD](../Tools/Counters/AMD/README.md) |
| Intel Core, Windows | **Done.** Validated on Raptor Lake (Core i7-14700KF). Needs an administrator shell. | Intel VTune Profiler 2026.8 (tested) | [Tools/Counters/Intel](../Tools/Counters/Intel/README.md) |
| Any x64 CPU, Windows PMC trace (ETW) | **To be done.** A prototype exists, not validated. Needs administrator rights. | Windows Performance Recorder of the Windows Performance Toolkit | - |
| Consoles | Not covered here. | The CPU profiler of the console SDK | - |

Verify on the target CPU when you can. A PC CPU of the same family is an approximation: for example, the zen2
model of CacheSim (PS5, Xbox Series) has 4 MB of L3 for each core complex, and a desktop Zen 3 has 32 MB.
Thus a desktop CPU gets fewer DRAM fills than a console for the same code.

Tools on the machine
--------------------

The repository does not contain the vendor tools. The machine that makes the verification needs:

| Tool | Use | Where to get it |
|------|-----|-----------------|
| CacheSim build (`CacheSimReport.exe`) | The reports of the capture that you verify | This repository: see the [README](../README.md) |
| The profiler of the CPU vendor | The hardware counters | See the documentation of the vendor in the table above |
| Python 3.8 or later | The scripts in `Tools/Counters`. They use only the standard library. | https://www.python.org/downloads/ |
| Visual Studio 2022 with the C++ workload, CMake 3.16 or later | The build of the profiler shim (`CacheSimUProf.dll` or `CacheSimVTune.dll`) | https://visualstudio.microsoft.com/ |

Rules for agents and users:

- Check that the tools are on the machine before you start. Each vendor page gives the check commands.
- Do not install a profiler or a driver without the permission of the owner of the machine. The installers load
  kernel drivers and need administrator rights.
- If a tool is missing, tell the user what to install and where to get it, and report the finding as
  "not verified".

The counter session
-------------------

The counter session measures each execution of the range without sampling. It writes
`<Name>_<date>_<time>.counters.csv`, one line for each execution:

| Value | Source | Meaning |
|-------|--------|---------|
| Time | `QueryPerformanceCounter` | Wall time of the range. |
| TSC | `RDTSC` | Wall time in TSC ticks. |
| Thread cycles | `QueryThreadCycleTime` | TSC ticks while the thread runs. The time of other threads is not in it. |
| Core cycles | `RDPRU` (APERF) | Core clock cycles of the logical processor. Valid only when the range starts and ends on one processor without a context switch. |
| Reference cycles | `RDPRU` (MPERF) | Cycles at the base clock. APERF / MPERF × base clock = the real clock. |
| Processor | `GetCurrentProcessorNumber` | Logical processor at the start and at the end. |
| Context switches | `ReadThreadProfilingData` | Context switches of the thread in the range. |

`RDPRU` needs an AMD Zen 2 CPU or later. On other CPUs and in the sessions of `CounterSession.h` the core cycles are 0,
and only the time is exact. On Intel, VTune gives the core cycles (`CPU_CLK_UNHALTED.THREAD`).
Windows does not let user code read the PMCs (`RDPMC` causes an exception in user mode), so the hardware
counters come from the vendor profiler.

`Tools/Counters/counters_frames.py` gives the statistics of the executions: median, percentiles, spread, the
executions with a context switch or a move to another processor.

Compare with CacheSim
---------------------

- **Instructions.** The measured instructions of the range must agree with the CacheSim instructions within a
  few percent. A larger difference means that the ranges are not the same. Captures of CacheSim 4423c3e and
  earlier count each instruction two times on Windows 11 build 26200 (and each read and write). Their fills,
  used bytes, utilization and density are correct. For these captures, halve the CacheSim instruction counts
  (`--cachesim-instruction-factor 0.5` of `uprof_compare.py` and `vtune_compare.py`). The report header warns about these captures, and
  their `capture.instructions_counted_once` is false.
- **Lines from beyond the L2.** CacheSim starts with empty caches. On the real CPU, other work between two
  executions often removes the data of the range from the L1 and the L2. Then the real demand fills from beyond
  the L2 are close to the CacheSim memory fills and stack fills.
- **DRAM.** The real L3 can keep part of the data between executions. Compare with the L3 size of the model.
- **Sequential access.** CacheSim has no prefetcher. Fills with high utilization (vertex output, copies) often
  cost little on the real CPU, because the prefetchers and the store buffer hide them.
- **Rank by wasted bytes.** The CacheSim wasted bytes of a function predict its measured miss latency better than
  its fill count.

Report the verification
-----------------------

Give these items:

- The CPU, the OS, the profiler and its version, the number of executions and runs, the overhead.
- For the range: time and core cycles (median and spread), instructions, IPC, stall shares by cause.
- Fills by source next to the CacheSim fills.
- For each finding: confirmed, partly confirmed, not confirmed or not verified, with the measured numbers.

Limits
------

- Profilers sample. Their numbers are estimates over many executions. Only the time and the core cycles of the
  counter session are exact for each execution.
- The SMT sibling shares the core, the L1 data cache and the L2. Its work changes the cycles and the fills of
  the range.
- The real caches are warm and have prefetchers. The model starts empty and has no prefetcher.
- A PC CPU is not the console CPU (see above).

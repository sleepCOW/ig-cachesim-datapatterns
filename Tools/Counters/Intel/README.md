Intel Core: verify CacheSim findings with Intel VTune Profiler
==============================================================

This folder has the tools to measure the hardware counters of a CacheSim range on an Intel Core CPU under
Windows. Read [Verify findings on the real CPU](../../../Docs/Counters.md) first: it gives the rule, the method and
how to classify a finding.

Status: done for Windows. Validated on Raptor Lake (Core i7-14700KF, performance cores) with VTune Profiler 2026.8.1
on Windows 11 build 26200. The Unreal hooks use the same DLL, but no Unreal game has run with it yet.

How it works
------------

1. `run_vtune.ps1` starts the program under `vtune -start-paused`, so the collection starts paused.
2. The program starts a counter session. The session loads `CacheSimVTune.dll`, which starts the collection.
3. The DLL marks each execution of the range as an ITT task with the name `CacheSimRange`. VTune samples the hardware
   events of the process and gives each sample to its thread, task and function.
4. `vtune_scope.py` keeps the samples of the range. `vtune_compare.py` puts them next to the CacheSim numbers.

The uProf shim resumes and pauses the profiler at each execution. VTune cannot do that: Intel gives about one pause or
resume each second as a reasonable rate, and a pause stops the collection of all threads. Tasks have no such limit.

| File | Content |
|------|---------|
| `CacheSimVTune/` | Source and CMake file of `CacheSimVTune.dll`. |
| `run_vtune.ps1` | Runs a program under VTune, one or more times for each event preset, and writes `events.csv`. |
| `vtune_scope.py` | The samples of the range of one run: by group, by event and by function (CacheSim names). |
| `vtune_compare.py` | The measured numbers next to the CacheSim numbers: totals, parts, functions, rank correlation. |
| `../CounterSession.h` | The counter session for C++ programs without the Unreal hooks. |
| `../counters_frames.py` | Time of each execution, from the counter session file. |
| `../cachesim_parts.py` | Function-to-part map from the CacheSim call tree. |

Tools and where to get them
---------------------------

The repository does not contain VTune. Install it on the machine of the measurement.

| Tool | Version | Where to get it | Notes |
|------|---------|-----------------|-------|
| Intel CPU | 12th to 14th generation Core | - | The presets use the events of the performance cores (Golden Cove, Raptor Cove). See "Other Intel CPUs". |
| Windows | 10 or 11, x64 | - | - |
| Intel VTune Profiler | 2026.8.1 (tested) | https://www.intel.com/content/www/us/en/developer/tools/oneapi/vtune-profiler.html (free download, Intel license) | The installer needs administrator rights and installs the sampling drivers. Default folder: `C:\Program Files (x86)\Intel\oneAPI\vtune\latest`. |
| Python | 3.8 or later | https://www.python.org/downloads/ | The scripts use only the standard library. |
| Visual Studio 2022 with the C++ workload, CMake 3.16 or later | - | https://visualstudio.microsoft.com/ | For `CacheSimVTune.dll`. |
| CacheSim | this repository | - | `CacheSimReport.exe` for the capture of the same range. |

Do not install VTune or its drivers without the permission of the owner of the machine.

Check the machine
-----------------

Run these commands in PowerShell:

```powershell
Get-CimInstance Win32_Processor | Select-Object Name
& "C:\Program Files (x86)\Intel\oneAPI\vtune\latest\bin64\vtune.exe" --version
sc.exe query sepdrv5
```

The state of the driver `sepdrv5` must be `RUNNING`.

**Administrator rights.** VTune gives the hardware events only to an administrator. The only exception in
`run_vtune.ps1` is the preset `time`. An agent without administrator rights must not try to get them. It gives the full
command to the user, tells what the command does and how long it takes, and reads the results after the run. The
analysis scripts need no administrator rights.

**Hypervisor.** The presets work with virtualization-based security (VBS) on. The precise latency events
(`MEM_TRANS_RETIRED.LOAD_LATENCY_GT_*`) and `FRONTEND_RETIRED.LATENCY_GE_*` gave no samples on the test machine, where a
hypervisor runs. The presets do not use them. Do not turn off VBS for a measurement.

Build CacheSimVTune.dll
-----------------------

The CacheSim build makes the DLL when CMake finds VTune:

```powershell
cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
cmake --build build --config Release --target CacheSimVTune
```

The DLL goes to `build/bin/Release/CacheSimVTune.dll`. For another install folder, add `-DCACHESIM_VTUNE_DIR=<folder>`.

| Export | Use |
|--------|-----|
| `int CacheSimVTune_BeginSession()` | Starts the collection. Call it on the thread of the range. Returns 0 when VTune does not run the program. |
| `void CacheSimVTune_BeginScope()` | Starts one execution of the range. |
| `void CacheSimVTune_EndScope()` | Ends one execution of the range. |
| `void CacheSimVTune_EndSession()` | Stops the collection. |

On a hybrid CPU, the session keeps its thread on the performance cores, because the efficiency cores have other events.

Prepare the program
-------------------

### C++ program

`Tools/Counters/CounterSession.h` is one header with no library:

```cpp
#include "Tools/Counters/CounterSession.h"

CacheSim::CounterSession Session;
CacheSim::CounterSession::Options Options;
Options.Executions = 3000;
Options.VTuneDll = "D:/CacheSim/build/bin/Release/CacheSimVTune.dll";
if (!Session.Begin("UpdateFrame", Options))
{
    fprintf(stderr, "%s\n", Session.GetError());
}
while (Session.IsActive())
{
    Session.BeginScope();
    UpdateFrame(); // The range of the CacheSim capture.
    Session.EndScope();
}
Session.End(OutputFolder); // Writes UpdateFrame_<date>_<time>.counters.csv.
```

`Examples/LayoutPatterns` does this with `--counters <N> --counters-out <folder> --vtune <DLL>`.

### Unreal Engine game

1. Install the CacheSim hooks and put a counter session around the range (see "Counters of the real CPU" in
   [Unreal Engine](../../../Docs/Unreal.md)).
2. Start the game with `-CacheSimCounters=<N> -CacheSimCountersVTune=<path of CacheSimVTune.dll>`. Do not use
   `-CacheSim` in the same run.

Run
---

In an administrator PowerShell:

```powershell
.\run_vtune.ps1 -OutDir D:\Counters\study1 -Preset ipc,core,stall,memory,fills,front,latency -Runs 2 `
    -Program D:\CacheSim\build\bin\Release\LayoutPatterns.exe `
    -ProgramArgs "--counters", "3000", "--counters-out", "{out}", "--vtune", "D:\CacheSim\build\bin\Release\CacheSimVTune.dll"
```

The script makes one folder for each run, `<OutDir>\<preset>_run<n>`, and replaces `{out}` in the arguments with it. The
program must write its counters file there. Also make two runs of the program without VTune, for the overhead.

| Preset | Events | Use | Overhead (LayoutPatterns) |
|--------|--------|-----|---------------------------|
| `time` | Software sampling, no hardware events | Time by function. Works without administrator rights. | - |
| `ipc` | cycles, instructions | IPC with the lowest overhead | -2 % to +7 % |
| `core` | issue slots by cause | Is the range bound by memory, by the front end or by bad speculation? | +6 % |
| `stall` | stall cycles while a load misses the L1D, L2 or L3, and with a full store buffer | The level and the cause of the stalls | +5 % to +15 % |
| `memory` | retired loads by source: line in flight, L2, L3, DRAM | Where the loads get their data. Precise. | 0 % to +9 % |
| `fills` | L1D fills, L2 misses, data reads that leave the L2 | Lines, to compare with the CacheSim fills | +4 % to +7 % |
| `front` | instruction cache stalls, branches, mispredictions | The front end | -1 % to +3 % |
| `latency` | L1D load misses in flight, completed misses, full fill buffers, page walks | Miss latency by function | +2 % to +3 % |
| `custom` | the `-Events` of the command line | Other events: `sep.exe -el` in `bin64` lists them | - |

Use 2000 or more executions in each run. A run of 3 seconds needs about 20 seconds with the processing of the result.

Analyze
-------

```powershell
# The CacheSim reports of the capture of the same range.
CacheSimReport <capture> top --format json --limit 100000 --min-fills 0 --out functions.json
CacheSimReport <capture> tree --format json --depth 400 --min-share 0 --out tree.json

# Optional: the parts of the range, as regexes of the outermost function of each part.
python -I ..\cachesim_parts.py tree.json parts.json --part "chase=LinkedListChase$" --part "random=RandomGather$"

# For each run folder.
python -I vtune_scope.py D:\Counters\study1\core_run1 --json core_run1.json

# All runs together, next to CacheSim.
python -I vtune_compare.py --cachesim functions.json --parts parts.json `
    --vtune core_run1.json --vtune stall_run1.json --vtune memory_run1.json --vtune fills_run1.json --vtune latency_run1.json `
    --counters timer_run1\<file>.counters.csv --json compare.json --md compare.md
```

`compare.md` has the tables for a report. `compare.json` has the same numbers for agents (schema
`cachesim-counter-compare/1`, as for AMD, with `"vendor": "intel"`). Each function has its numbers in `measured`.

Read the results
----------------

| Question | Number in `compare.json` | Event | How to read it |
|----------|--------------------------|-------|----------------|
| Is it the same range? | `derived.instructions_vs_cachesim` | `INST_RETIRED.ANY` | Must be near 1. |
| Is the core busy? | `ipc` | `INST_RETIRED.ANY` / `CPU_CLK_UNHALTED.THREAD` | The core can issue 6 micro-ops in each cycle. An IPC below 1 shows stalls. |
| Does memory limit the range? | `memory_bound_share` | `TOPDOWN.MEMORY_BOUND_SLOTS` / `TOPDOWN.SLOTS_P` | The share of the issue slots that wait for memory. |
| Is the front end the limit? | `frontend_bound_share` | `IDQ_BUBBLES.CORE` / `TOPDOWN.SLOTS_P` | A large share means that a data layout change helps less. |
| Do loads block the core, and at which level? | `stall_l1d_miss_share`, `stall_l2_miss_share`, `stall_l3_miss_share` | `MEMORY_ACTIVITY.STALLS_*` | Shares of the cycles. Each one contains the next one: L1D minus L2 is the time of the L2 hits. |
| Do stores block the core? | `stall_store_buffer_share` | `EXE_ACTIVITY.BOUND_ON_STORES` | Many stores to lines that are not in the L1D. The load numbers do not show them. |
| How many lines? | `l1d_fills`, `data_reads_beyond_l2` | `L1D.REPLACEMENT`, `OFFCORE_REQUESTS.DATA_RD` | Compare with the CacheSim fills. They include prefetches. |
| Which loads miss? | `loads_beyond_l2`, `loads_l3`, `loads_dram` | `MEM_LOAD_RETIRED.*` | Loads, not lines. Low numbers with many CacheSim fills show that the prefetchers hide the misses. |
| Which function pays? | `memory_stall_cycles` | `STALLS_L1D_MISS` + `BOUND_ON_STORES` | The cycles that the function loses to memory. `functions_by_measured_miss_latency` uses it for the order. |
| How much latency is in flight? | `miss_latency_cycles` | `L1D_PEND_MISS.PENDING` | Each cycle adds the number of L1D load misses in flight. Misses that overlap add up, so the sum is not a time. |
| How long does a miss take? | `mean_miss_latency` | `PENDING` / `MEM_LOAD_COMPLETED.L1_MISS_ANY` | An estimate: the completed misses also contain loads that wait for a line in flight. Use it for functions with many misses only. |

Validation on the Raptor Lake machine
-------------------------------------

`Examples/LayoutPatterns`, 3000 executions, two runs of each preset, next to a capture of the same range with the default
model `ps5`. The model `i5_12600` has the caches of an Intel CPU, and gives the same numbers for this example within 0.1 %:

| Check | CacheSim | VTune |
|-------|---------:|------:|
| Instructions of one execution | 4,710,613 | 4,707,007 (10 runs, 4.70 M to 4.72 M) |
| Loads (reads) | 966,706 | 975,881 |
| Lines into the L1D | 315,288 | 339,710 |
| Samples of other threads | - | 0 % |
| Samples of the measured thread outside the range | - | Less than 0.3 % |

The functions of the example have a known access pattern, and the counters show it:

| Function | CacheSim memory fills | IPC | L1D-miss stalls | Store stalls | Loads beyond L2 | Result |
|----------|----------------------:|----:|----------------:|-------------:|----------------:|--------|
| `LinkedListChase` | 32,768 | 0.06 | 82 % | 0 % | 27,936 | Confirmed. About half of the cycles of the range. |
| `RandomGather` | 58,044 | 0.56 | 72 % | 0 % | 58,711 | Confirmed. |
| `StridedWrite` | 32,768 | 0.58 | 1 % | 95 % | 0 | Confirmed. Only the store numbers show it. |
| `FullCopy` | 32,771 | 1.33 | 45 % | 29 % | 2,930 | Partly confirmed: the prefetchers get most lines. |
| `PackedStruct` | 8,192 | 3.47 | 10 % | 0 % | 18 | Not confirmed: the prefetchers hide the misses. |

The overhead values of the presets compare the median time with one run without VTune (1022 µs). The spread between
runs is also up to about 10 %, so small values are not exact.

Pitfalls
--------

- **Finalization.** The default mode of VTune drops samples. `run_vtune.ps1` uses `-finalization-mode=full`.
- **Sampling interval.** More samples make the range slower. With about 60 samples for each millisecond, the example was
  31 % slower. Use a larger `sa` for a range with more events.
- **Skid.** `MEM_LOAD_RETIRED.*` is precise. The other events can land some instructions after the cause. In a short
  function, the numbers can belong to the function before it.
- **Multiplexing.** Each preset fits in the counters of one core. A longer `custom` list makes VTune switch between groups
  of events, and the counts become less exact.
- **Inlined functions.** `run_vtune.ps1` uses `-inline-mode off`, so that a function has the same code as in CacheSimReport.
- **Symbols.** VTune reads the PDB file next to the module. For another place, give `-SymbolDir`. With a symbol server in
  `_NT_SYMBOL_PATH`, the processing takes longer.
- **Noise between runs.** The median time of two runs differs by up to about 10 %, because the clock and the SMT sibling
  change. Compare ratios between runs, and give the spread.
- **Result folders.** A result has 10 MB or more. Do not commit it.

Other Intel CPUs
----------------

The presets use events that exist on Golden Cove and Raptor Cove. Before you use them on another CPU:

1. List the events with `& "<VTune>\bin64\sep.exe" -el`, and check each event of the preset.
2. Use `-Preset custom -Events ...` for the changed events. Add new event names to `EVENTS` in `vtune_compare.py`.
3. Repeat the validation with `LayoutPatterns`: compare the instructions and the L1D fills with its capture.

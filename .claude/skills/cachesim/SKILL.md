---
name: cachesim
description: Capture and analyze the cache use of a Windows program or an Unreal Engine game with CacheSim, compare two captures, and verify the findings on the real CPU with hardware counters (AMD uProf, Intel VTune). CacheSim reports the used bytes of each fetched cache line, per-call data density, false sharing between cores and a memory view, for console CPU models (Jaguar, Zen 2). Use this skill when the user asks about cache misses, memory bandwidth, data layout, false sharing or memory stalls, or gives a .csim capture.
---

# CacheSim analysis

CacheSim traces a 64-bit Windows program one instruction at a time and sends each memory access
through a model of a console CPU cache. The reports tell how many bytes of each fetched 64-byte
line the program used. Use them to find bad data layouts, scattered access, false sharing and
cache conflicts.

CacheSim simulates. Its numbers are counts, not times. It does not replace a timing profiler.

## Tools

| Tool | Location |
|---|---|
| `CacheSimReport.exe` | `build/bin/Release` of the CacheSim repository, after a build. |
| `CacheSim.dll` | The same folder. The captured program loads it. |
| `Docs/` of the repository | Capture.md, Metrics.md, Reports.md, Unreal.md, Examples.md. |

If you cannot find `CacheSimReport.exe`, ask the user for its path. To build CacheSim, run these
commands in the CacheSim repository:

```
cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
cmake --build build --config Release
```

To select the simulated CPU at compile time, add `-DCACHESIM_DEFAULT_MODEL=<name>` to the first command.
CMake prints the names. `SetCacheModel` replaces this selection at run time.

## Workflow

1. Get a capture. See "Make a capture".
2. Check the capture. See "Check the capture". Do not draw conclusions from a capture that fails a check.
3. Read the summary: `CacheSimReport <capture> summary --format json`.
4. Rank the functions. Start with the wasted bytes at the memory level. Then look at the L1 level and at sharing between cores.
5. Examine the top functions with `function <name>`: the bytes used in a line, the source lines and the call paths.
6. Find the cause with the table in "Diagnose".
7. Verify on the target CPU that the findings cause stalls in the pipeline. See "Verify on the real CPU".
8. Propose a change for the confirmed findings. Give the function, the file and line, the numbers and the expected effect.
9. When the user makes the change, capture again under the same conditions. Then run `compare`, and verify again.
10. Report the result. See "Report to the user".

## Make a capture

A capture comes from a program that calls the CacheSim API around the code to examine:

```cpp
#include "CacheSim/CacheSim.h"

CacheSim::DynamicLoader cachesim;
cachesim.Init();
cachesim.SetCacheModel("ps5");           // Or xbox_series_x, steam_deck, i5_12600, ryzen5_5600, jaguar (PS4, Xbox One).
cachesim.SetOutputFile("captures/");
cachesim.SetThreadCoreMapping(cachesim.GetCurrentThreadId(), 0);
cachesim.Start();
UpdateFrame();
cachesim.End();
printf("Capture: %s\n", cachesim.GetLastCaptureFile());
```

Rules:

- CacheSim traces only threads that have a core: 0 to 7, `steam_deck` 0 to 3, `i5_12600` and `ryzen5_5600` 0 to 5. Give the cores before `Start()`.
- Do not attach a debugger. `Start()` returns false when a debugger is attached.
- Do not throw C++ exceptions during a capture.
- A capture runs at about 0.5 to 0.7 M instructions per second for each traced thread. Capture one frame or one function, not a whole level.

For an Unreal Engine game, use the hooks in `Integrations/Unreal` of the CacheSim repository
(see `Docs/Unreal.md`). Then a command-line option captures whole frames:

```
MyGame.exe -CacheSim -CacheSimFrame=600 -CacheSimFrames=1
```

The log line `LogCacheSim: Wrote the capture <path>` gives the capture file. In C++ code,
`UE::CacheSim::BeginCapture(TEXT("Name"))` and `UE::CacheSim::EndCapture()` capture a part of the code.

To capture one execution of a function in gameplay with no console: put
`CACHESIM_CAPTURE_SCOPE(Name)` at the start of the function, and start the game with
`-CacheSim -CacheSimArm=Name -CacheSimArmFrame=<N>`, with N a frame in gameplay. Without
`-CacheSimArmFrame`, the scope captures its first execution, often during the engine start.
The editor can run the game with `UnrealEditor.exe <project>.uproject -game`. Then give the path of
the DLL with `-CacheSimDll=<path>`. Do not start the game under a debugger (F5 in Visual Studio).

## Check the capture

Read `capture` and `totals` of the summary JSON. Check these values first:

| Value | Requirement | If it fails |
|---|---|---|
| `capture.has_fill_data` | `true` | The capture comes from an old CacheSim version. Capture again. |
| `capture.decoder.coverage` | 0.999 or more | The memory accesses of unknown instructions (often AVX-512) are missing. Treat the numbers as lower limits and name the gap in the report. |
| `capture.instructions_counted_once` | `true` | The capture comes from CacheSim 4423c3e or earlier. On Windows 11 build 26200, halve its instruction, read and write counts. Its fill numbers are correct. |
| `capture.symbols.instructions_with_lines` | 0.95 or more | `capture.symbols.without_lines` names the modules. Their code has only public symbols: the line views are empty, and a function name can belong to another function. Build these modules with full debug information, for an Unreal game with a source engine. Do not report function names from this code as facts. |
| `capture.model` | The CPU of the user's target platform | Capture again with the right model. |
| `capture.threads` | The threads that the user wants | A thread without a core is not traced. |
| `capture.instructions` | The expected order of magnitude | Too few: the capture missed the code. |
| `totals.memory.fills` | 1000 or more | The capture is too short for statements about the totals. |
| `memory.fills` of a function | 16 or more | Too few fills for a statement about the utilization of the function. |
| `calls.partial_calls` of a function | Small compared to `calls.calls` | The capture cut many calls. The per-call numbers are not complete. |

## Commands

All views accept `--format json`. Use JSON when you parse the output. Use text when you show the
output to the user.

| Question | Command |
|---|---|
| Totals and top functions | `CacheSimReport <c> summary --format json` |
| Functions by wasted bytes | `CacheSimReport <c> top --sort wasted --limit 40 --format json` |
| Lowest utilization | `CacheSimReport <c> top --sort util --min-fills 64 --format json` |
| L1 problems: set conflicts, large working sets | `CacheSimReport <c> top --level l1 --sort wasted --format json` |
| False sharing | `CacheSimReport <c> top --level l1 --sort invalidated --format json` |
| One function | `CacheSimReport <c> function <name> --format json` |
| Source lines of one function | `CacheSimReport <c> lines <name>` |
| Per-call density | `CacheSimReport <c> calls --call-sort unused --format json` |
| Memory owners | `CacheSimReport <c> memory --format json` |
| Call tree | `CacheSimReport <c> tree --format json` |
| Two captures | `CacheSimReport <base> compare <current> --format json` |
| Everything in files | `CacheSimReport <c> export --json <file> --html <file> --md <file>` |

`<name>` is the full function name or a unique part of it. When a part matches more than one
function, the command lists the matches and stops. Then use a longer name.

The first command on a capture resolves the symbols from the PDB files and stores them in the
capture. When the PDB files are not next to the modules, add `--symbols <folder>`.

## JSON keys

Each JSON view has `schema` (`cachesim-report/1`) and `view`. The summary and the export also
have `definitions`: a text for each number. Read it when you are not sure what a number means.

Fill object: `totals.memory`, `totals.l1`, and `memory` and `l1` of each function. `memory` counts
lines from DRAM. `l1` counts lines into the L1 data cache of a core.

- `fills`, `fetched_bytes` (fills × 64), `used_bytes`, `utilization` (used / fetched), `wasted_bytes`
- `written_bytes`, `unused_prefetches`, `stack_fills`, `invalidated_fills`
- `used_bytes_per_fill`: `min`, `p10`, `p25`, `p50`, `p75`, `p90`, `p99`, `max`, `mode`, `mean`

Per-call object (`calls` of a function): `calls`, `partial_calls`, `instructions_per_call`,
`lines_per_call`, `max_lines_per_call`, `density`, `self_density`, `unused_bytes`,
`unused_bytes_per_call`, `density_per_call`.

Function view (`function`): the keys above, and also:

- `byte_use`: 64 values. Each is the share of the memory fills that used this byte offset of the line.
- `lines`: source lines with `line`, `source`, `fills`, `utilization`, `wasted_bytes`.
- `call_paths`: `path` (function names from the root), `fills`, `utilization`, `wasted_bytes`.
- `histogram_memory`, `histogram_l1`: 65 counts of fills by used bytes, 0 to 64.

Memory view (`memory` of the memory view and of the export): `touched_pages`, `touched_bytes`,
`shared_touched_bytes`, and `regions` with `name`, `kind` (`allocation`, `module`, `stack`,
`untracked`), `allocated_bytes`, `touched_bytes`, `touched_share`, `lines`, `density`, `reads`,
`writes`, `memory_fills`, and `core` for a stack.

Compare view: `base` and `current` (capture objects), `warnings`, `totals.base`, `totals.current`,
`totals.change`, `function_counts` (`both`, `new`, `gone`), `functions` with `status`, `base`,
`current` and `change`, and `memory.regions` with the same structure. A change is the current
value minus the base value. A change of `utilization` or `density` is a fraction: 0.1 is
10 percentage points.

## Diagnose

| What you see | Likely cause | Check | Typical change |
|---|---|---|---|
| Low `memory.utilization`, high `wasted_bytes`, few hot bytes in `byte_use` | The code reads a few fields of large structs (array of structs) | `byte_use`, `used_bytes_per_fill.p50`, the hot source lines | Put the hot fields in a separate struct, or use one array for each hot field |
| `used_bytes_per_fill.mode` near 4 or 8, utilization near 6 % or 12 % | One value from each 64-byte object | The size of the struct and the offset of the field | Put the hot values next to each other |
| High `memory.utilization`, low `l1.utilization` | Lines leave the L1 before the next use: set conflicts, or a working set larger than 32 KB | Strides of a power of 2 (4096 bytes or more), `top --level l1` | Pad the rows, change the loop order, or tile the loop |
| Low `calls.density`, high `lines_per_call`, normal memory utilization | Each call touches scattered lines: pointer chases, random indices, hash lookups | `calls` view, `density_per_call` | Sort or group the data in the order of access. Use indices into pools. One array for each field makes random access worse |
| High `l1.invalidated_fills` with few used bytes per fill | False sharing: two cores write different bytes of one line | `top --level l1 --sort invalidated` | Give the data of each thread its own 64-byte line (`alignas(64)`) |
| High `l1.invalidated_fills` with many used bytes per fill | True sharing: a shared counter or lock | The written data | Count in each thread, then add the counts at the end |
| High `unused_prefetches` | The code does not use the prefetched lines in time | The prefetch address and distance | Remove the prefetch, or change its distance |
| High `stack_fills` | Large stack frames or deep recursion | The locals of the function | Move large buffers off the stack |
| A memory region with low `density` | The touched data of the owner is scattered over many lines | The allocation pattern of the owner | Pack the objects, or use one pool for each type |
| A memory region with low `touched_share` | The frame uses a small part of the owned memory | `allocations` of the region | Keep the hot part in a separate allocation |

A fill counts for the instruction that caused the fill. When another function uses the rest of
the line later, the first function also gets those bytes. So examine the callers and callees of
a function before you blame its own layout.

## Verify on the real CPU

CacheSim counts fills. It does not tell if they cost time: the real CPU has prefetchers, a store buffer and
out-of-order execution. Before you propose a change, verify on the target CPU that the findings cause stalls in
the pipeline. `Docs/Counters.md` has the method and the rules to classify a finding.

### 1. Check the tools

The vendor tools are not in the repository. Find the CPU and check the tools before you start:

| CPU | Tool and default path | Check | Where to get it | Guide |
|---|---|---|---|---|
| AMD Zen | AMD uProf, `C:\Program Files\AMD\AMDuProf\bin\AMDuProfCLI.exe` | `AMDuProfCLI info --system`: `Core PMC: Yes`, `IBS: Yes`, `Hypervisor Enabled: No` | https://www.amd.com/en/developer/uprof.html | `Tools/Counters/AMD/README.md` |
| Intel Core | Intel VTune Profiler, `C:\Program Files (x86)\Intel\oneAPI\vtune\latest\bin64\vtune.exe` | `vtune --version`, and `sc.exe query sepdrv5` shows `RUNNING`. The hardware events need an administrator shell. | https://www.intel.com/content/www/us/en/developer/tools/oneapi/vtune-profiler.html | `Tools/Counters/Intel/README.md` |
| Any | Python 3.8 or later | `python --version` | https://www.python.org/downloads/ | - |

Find the CPU with `Get-CimInstance Win32_Processor | Select-Object Name` in PowerShell.

- Do not install a profiler or a driver without the permission of the user: the installers load kernel drivers.
- Do not change security settings (VBS, Hyper-V). Tell the user what blocks the measurement.
- If a tool is missing, tell the user what to install and where to get it. Then report the findings as "not verified".

### 2. Measure (AMD)

1. The program needs a counter session around the range of the capture: the Unreal hooks have it
   (`CacheSimCounters.h`, see `Docs/Unreal.md`). Use the same build, trigger and scene as the capture. Never
   `-CacheSim` and `-CacheSimCounters` in one run.
2. Build `CacheSimUProf.dll` (`Tools/Counters/AMD/CacheSimUProf`).
3. Run `Tools/Counters/AMD/run_uprof.ps1` with the presets `core`, `memory`, `ibs`, `stall` and `front`, two runs
   each for `core`, `memory` and `ibs`. Make two runs without uProf for the time and the overhead. Use 2000 or more
   executions.
4. Run `uprof_scope.py` for each run and `uprof_compare.py` for all runs, with the CacheSim function list
   (`top --format json --limit 100000 --min-fills 0`) and, for the parts, the map of `Tools/Counters/cachesim_parts.py`.

### 2. Measure (Intel)

1. The program needs a counter session around the range of the capture. In Unreal, use the hooks
   (`CacheSimCounters.h`). In other C++ programs, include `Tools/Counters/CounterSession.h` and set
   `Options.VTuneDll`. `Examples/LayoutPatterns` shows it. Use the same build, trigger and scene as the capture, and
   never capture in the same run.
2. Build `CacheSimVTune.dll` (`Tools/Counters/Intel/CacheSimVTune`).
3. Run `Tools/Counters/Intel/run_vtune.ps1` with `-Preset ipc,core,stall,memory,fills,front,latency -Runs 2`. Use 2000
   or more executions. Add one run without VTune for the time and the overhead.
4. The hardware presets need an administrator shell. If your shell has no administrator rights, do not try to get them:
   give the user the full command, tell what it does and how long it takes, and continue when the results are there. The
   analysis needs no administrator rights. `-Preset time` (software sampling) also works without them, but it shows
   only the time of each function.
5. Run `vtune_scope.py` for each run folder and `vtune_compare.py` for all runs, with the same CacheSim files as on AMD.

### 3. Read and classify

Read `compare.json` (schema `cachesim-counter-compare/1`). The AMD numbers:

- `derived.ipc` and the `*_share` values: an IPC below 1 with retire queue stalls (`stall_retire_queue_share`) of
  20 % or more shows data stalls. A large `op_queue_empty_share` shows a front-end limit.
- `derived.dc_demand_fills_beyond_l2`: compare with the CacheSim memory fills and stack fills.
- `functions_by_measured_miss_latency`: are the functions of the findings near the top?
- `rank_correlation`: the CacheSim wasted bytes usually predict the measured miss latency best.

The Intel numbers (`Tools/Counters/Intel/README.md` has the full table):

- `derived.ipc` and `derived.memory_bound_share`: an IPC below 1 with a memory bound share of 20 % or more shows data
  stalls. `stall_l1d_miss_share`, `stall_l2_miss_share` and `stall_l3_miss_share` show the level. Each one contains
  the next one. A large `frontend_bound_share` shows a front-end limit.
- `pmc_per_execution.data_reads_beyond_l2`: lines, with prefetches. Compare it with the CacheSim memory fills and
  stack fills. `loads_beyond_l2` counts loads, not lines.
- `functions_by_measured_miss_latency`: ranked by `measured_rank_key`, normally
  `memory_stall_cycles` (loads and stores). Are the functions of the findings near the top?
- `stall_store_buffer_share` of a function: a function that only writes has no load stalls. Its cost is here.
- `derived.instructions_vs_cachesim`: must be near 1.

On both CPUs:

- The instructions must match the CacheSim instructions within a few percent. Captures of CacheSim 4423c3e and
  earlier count each instruction two times on Windows 11 build 26200: for them, give
  `--cachesim-instruction-factor 0.5`.

Classify each finding: confirmed, partly confirmed, not confirmed or not verified (`Docs/Counters.md`).

Rules:

- Use event samples (EBP) for totals and for parts. On AMD Zen 3 a sample lands about 0.3 µs after the event,
  often in a later function. Use IBS for single functions.
- Do not use call stacks for the totals: on uProf they make the range much slower.
- Compare the core cycles of each uProf run, or the time of each VTune run, with a run without the profiler. Report
  the overhead.
- On Intel, the `memory` preset is precise for single functions. The other events can land some instructions late: use
  them for totals, parts and functions with many samples.

## Compare two captures

1. Capture the base and the current version under the same conditions: the same model, the same input and game level, the same frame, and the same threads and cores.
2. Run `CacheSimReport <base> compare <current> --format json`.
3. Read `warnings` first. A warning about the model or about different work makes the counts less useful. Then compare ratios (utilization, density), not counts.
4. Read `totals.change`. For a better layout, `memory.wasted_bytes` and `memory.fills` go down, and `memory.utilization` goes up.
5. Read the functions with the largest change. A renamed function is `gone` from the base and `new` in the current capture. Compare these two functions yourself.
6. Check `totals.change.instructions`. A large change means more or less work, not only a better layout.

`--sort` selects the change that ranks the functions: `wasted` (default), `fills`, `util`,
`instructions`, `invalidated`. `--level l1` compares the L1 numbers.

Two captures of the same deterministic program give the same numbers. Address space layout
randomization can still move data to other cache sets, so a change of a few fills is noise.

## Report to the user

Keep the report short:

- The capture: model, threads, instructions, decoder coverage, and the warnings.
- The top 3 to 5 findings. For each finding: the function, the file and line, the numbers with units (wasted bytes, utilization, fills), the cause, and the proposed change with its expected effect.
- For each finding, the verification on the real CPU: confirmed, partly confirmed, not confirmed or not verified, with the measured numbers (IPC, stall shares, measured miss latency) and the CPU.
- For a compare: the change of the totals and of the top functions.
- The limits that apply: simulated caches, no hardware prefetcher, counts and not cycles.

The format of one finding (the numbers in this example are not from a real capture):

> `UpdateParticles` (Particles.cpp:120) wastes 2.1 MB of the 3.0 MB that it fetches from memory.
> The utilization is 28 %, and the median fill uses 16 of 64 bytes. The loop reads only
> `Position` and `Velocity` (bytes 0 to 15) of the 64-byte `FParticle`. Move the two fields into
> their own array. Expected effect: about 4 times fewer memory fills in this loop.

## Limits

- The model has no hardware prefetcher, no TLB and no timing.
- AVX-512 instructions are not decoded. Gather instructions are not simulated.
- The capture has only the user-mode code of the traced threads.
- Threads that start during a capture are not traced.
- The order of the accesses of different threads is the order of the trace, not of real time.

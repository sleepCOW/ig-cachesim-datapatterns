CacheSim
========

CacheSim is a cache simulator from Insomniac Games. It traces a 64-bit Windows program one
instruction at a time and sends each memory access through a model of a console CPU cache.

This project builds on it. The original tells **where** the cache misses are. This version also
tells **how much of the fetched memory each function uses**, helps to find the cause, and gives
people and AI agents the tools to verify the finding on the real CPU.

It needs 64-bit Windows. This version is tested on Windows 11 (build 26200).

What this project adds
----------------------

The original CacheSim counts cache hits, cache misses and instructions for each instruction and call
stack on the AMD Jaguar, and shows them in a Qt viewer. For its design, see
[this GDC 2017 slide deck](https://deplinenoise.wordpress.com/2017/03/02/slides-insomniac-games-cachesim/).
The talk is also on the GDC vault with full video.

A miss count does not tell if the data layout is good. Two functions can have the same number of
misses, but one uses all 64 bytes of each line and the other uses 4. This project adds:

| Area | Addition |
|------|----------|
| **Memory use in a function** | The bytes that the traced code used in each fetched line, by function, source line and call path. The data density of each call. The byte offsets of the line that the function uses, to find hot and cold fields. |
| **Memory efficiency analysis** | Wasted bytes for each function, false sharing between cores, and a memory view that gives the touched memory to its owners. `compare` shows the effect of a change. |
| **Tools** | `CacheSimReport`, a command-line tool without Qt: text, Markdown, JSON and a self-contained HTML report. Capture hooks for Unreal Engine. |
| **Low-level profilers** | Scripts and a shim that measure the same range with hardware counters and put the results next to the CacheSim numbers. AMD uProf and Intel VTune work now. |
| **AI agents** | A stable JSON schema with the definitions of the numbers, and a [skill](.claude/skills/cachesim/SKILL.md) with the full workflow from the capture to the verified finding. |
| **Simulation** | A Zen 2 model (PS5, Xbox Series X and S), a SIMD decoder, fixes to the access decoder, and tests with exactly known results. |

For example, one update of 6000 agents in the [RaylibSwarm example](Docs/Examples.md#raylibswarm)
(Jaguar model), with two layouts of the same data:

| Layout | Memory fills | Utilization | Wasted bytes |
|--------|--------------|-------------|--------------|
| One 128-byte struct for each agent | 6851 | 34.2 % | 288.6 KB |
| Hot fields in a separate 16-byte struct | 2349 | 99.7 % | 452 B |

### From a finding to a verified change

1. **Capture** one frame or one function.
2. **Read** the reports: which functions waste the most bytes, and why.
3. **Verify** with hardware counters that the finding causes stalls. CacheSim counts fills, not
   time, and a real CPU can hide misses with its prefetchers.
4. **Change** the data layout for the confirmed findings.
5. **Compare** a new capture with the first one, and verify again.

An AI agent can follow the same steps with the [agent guide](.claude/skills/cachesim/SKILL.md).

| CPU for step 3 | Profiler | Status |
|----------------|----------|--------|
| AMD Zen | AMD uProf | Done. Validated on Zen 3. See [Tools/Counters/AMD](Tools/Counters/AMD/README.md). |
| Intel Core, Windows | Intel VTune Profiler | Done. Validated on Raptor Lake. See [Tools/Counters/Intel](Tools/Counters/Intel/README.md). |

What CacheSim measures
----------------------

* **Hits and misses** of each instruction and call stack, for each cache level of the model.
* **Fetch utilization**: the bytes of each fetched 64-byte line that the program used before the
  cache evicted the line. Each fill counts for the instruction that caused it.
* **Per-call data density**: for each call of a function, the cache lines that the call touched
  and the share of their bytes that it used. The reports give the minimum, mean, mode and
  percentiles over all calls.
* **Sharing between cores**: fills that ended because another core wrote the line. Few used
  bytes in such fills show false sharing.
* **Memory view**: the touched pages and lines of the address space, with access counts, memory
  fills and owners. Owners are tagged allocations, module images and thread stacks.

These CPU models are available. The L1D and the L2 are per core, unless the table says otherwise:

| Model           | CPU                      | Cores  | L1D          | L2                            | L3 |
|-----------------|--------------------------|--------|--------------|-------------------------------|----|
| `jaguar`        | PS4, Xbox One            | 2 x 4  | 32 KB 8-way  | 2 MB 16-way for each 4 cores  | none |
| `zen2`          | PS5, Xbox Series X and S | 2 x 4  | 32 KB 8-way  | 512 KB 8-way                  | 4 MB 16-way for each 4 cores |
| `ps5`           | PS5                      | 2 x 4  | 32 KB 8-way  | 512 KB 8-way                  | 4 MB 16-way for each 4 cores |
| `xbox_series_x` | Xbox Series X            | 2 x 4  | 32 KB 8-way  | 512 KB 8-way                  | 4 MB 16-way for each 4 cores |
| `steam_deck`    | Steam Deck               | 4      | 32 KB 8-way  | 512 KB 8-way                  | 4 MB 16-way |
| `i5_12600`      | Intel Core i5-12600      | 6      | 48 KB 12-way | 1.25 MB 10-way                | 18 MB 12-way |
| `ryzen5_5600`   | AMD Ryzen 5 5600         | 6      | 32 KB 8-way  | 512 KB 8-way                  | 32 MB 16-way |

The models `zen2`, `ps5` and `xbox_series_x` have the same caches and give the same numbers.
[CacheSim/CacheProfiles.h](CacheSim/CacheProfiles.h) defines all models.
To select the model at compile time, change `CACHESIM_DEFAULT_MODEL` at the top of that file, or give CMake
`-DCACHESIM_DEFAULT_MODEL=<name>`. The default is `ps5`. `SetCacheModel` replaces it at run time.

Quick start
-----------

1. Load the DLL.
2. Give each thread that you want to trace a core.
3. Capture the code that you want to examine.

```cpp
#include "CacheSim/CacheSim.h"

CacheSim::DynamicLoader cachesim;
cachesim.Init();
cachesim.SetCacheModel("ps5");
cachesim.SetOutputFile("captures/");
cachesim.SetThreadCoreMapping(cachesim.GetCurrentThreadId(), 0);

cachesim.Start();
UpdateFrame();
cachesim.End();
printf("Capture: %s\n", cachesim.GetLastCaptureFile());
```

4. Read the capture with CacheSimReport:

```
CacheSimReport captures/Game_1764669300.csim
CacheSimReport captures/Game_1764669300.csim function UpdateParticles
CacheSimReport captures/Game_1764669300.csim export --html report.html --json report.json
CacheSimReport captures/Game_1764669300.csim compare captures/Game_1764669400.csim
```

The text output is for people. `--format json` and `export --json` give the same data in a
stable schema for scripts and AI agents. The HTML report is one file without external resources.
`compare` shows the change of each number between two captures, for example before and after a
data layout change.

For an Unreal Engine game, the hooks in `Integrations/Unreal` start and end captures with no
plugin. See [Unreal Engine](Docs/Unreal.md).

Documentation
-------------

* [Capture](Docs/Capture.md): the API, environment variables, threads, tracked allocations, speed and limits.
* [Metrics](Docs/Metrics.md): what each number means and how CacheSim measures it.
* [Reports](Docs/Reports.md): CacheSimReport commands, the HTML report, the JSON schema and the compare view.
* [Unreal Engine](Docs/Unreal.md): capture hooks for Unreal Engine games, with no plugin.
* [Verify findings on the real CPU](Docs/Counters.md): measure with hardware counters if the findings of a
  capture cause stalls on the target CPU. AMD (uProf): `Tools/Counters/AMD`. Intel (VTune): `Tools/Counters/Intel`.
* [Examples](Docs/Examples.md): example programs with known results, and the golden tests.
* [Agent guide](.claude/skills/cachesim/SKILL.md): the workflow for AI agents: capture, check, read,
  diagnose, compare and report. Claude Code loads it as the `cachesim` skill. See also [AGENTS.md](AGENTS.md).

Source Code
-----------

1. Clone this project.
2. Run `git submodule update --init` to get Google Test for the unit tests.

Build Instructions
------------------

You need:

* Visual Studio 2022 or 2019 with the C++ workload
* CMake 3.16 or later
* Optional: Python 3 for the golden tests
* Optional: Qt 5 for the original viewer, CacheSimUI
* Optional: a raylib source tree for the raylib example

To build CacheSim:

```
cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

The programs go to `build/bin/Release`. Release builds also write PDB files, because the reports
need symbols and source lines.

| CMake option              | Default | Effect                                                                 |
|---------------------------|---------|------------------------------------------------------------------------|
| `CACHESIM_BUILD_UI`       | ON      | Build CacheSimUI when CMake finds Qt 5.                                |
| `CACHESIM_BUILD_TESTS`    | ON      | Build the unit tests when the googletest submodule is present.         |
| `CACHESIM_BUILD_EXAMPLES` | ON      | Build the examples and add the golden tests to CTest.                  |
| `CACHESIM_DEFAULT_MODEL`  | (empty) | The simulated CPU: a name from the table of CPU models. Empty: the name in `CacheSim/CacheProfiles.h`, which is `ps5`. |
| `CACHESIM_RAYLIB_DIR`     | (empty) | Root of a raylib source tree. When set, the raylib examples are built. |
| `CACHESIM_UPROF_DIR`      | `C:/Program Files/AMD/AMDuProf` | Install folder of AMD uProf. When its SDK is there, `CacheSimUProf.dll` is built (see `Tools/Counters/AMD`). |
| `CACHESIM_VTUNE_DIR`      | `C:/Program Files (x86)/Intel/oneAPI/vtune/latest` | Install folder of Intel VTune Profiler. When it is there, `CacheSimVTune.dll` is built (see `Tools/Counters/Intel`). |

To build for another CPU, for example the Steam Deck:

```
cmake -S . -B build -DCACHESIM_DEFAULT_MODEL=steam_deck
cmake --build build --config Release
```

CMake keeps the option in the build folder, and the option replaces the name in the header. To use the header
again, configure with `-DCACHESIM_DEFAULT_MODEL=`. Each configure prints the selected CPU and all names.
`cmake -LH -N build` shows the options with their help, and `cmake-gui` has a list of the CPUs.

Only the 64-bit (x64) configuration is supported. `CacheSim/CacheSimLinux.cpp` has a Linux port,
but the features in this version are not tested on Linux.

License
-------

    Copyright (c) 2017, Insomniac Games All rights reserved.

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

Third Party Software
--------------------

CacheSim includes a version of udis86, which has the following license:

    Copyright (c) 2002-2009 Vivek Thampi
    All rights reserved.

    Redistribution and use in source and binary forms, with or without modification, 
    are permitted provided that the following conditions are met:

        * Redistributions of source code must retain the above copyright notice, 
          this list of conditions and the following disclaimer.
        * Redistributions in binary form must reproduce the above copyright notice, 
          this list of conditions and the following disclaimer in the documentation 
          and/or other materials provided with the distribution.

    THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND 
    ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED 
    WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE 
    DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR 
    ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES 
    (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; 
    LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON 
    ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT 
    (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS 
    SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Unreal Engine
=============

The hooks in `Integrations/Unreal` add CacheSim captures to an Unreal Engine game. You add start
and end calls to the C++ code, build the game executable, and start it with `-CacheSim`. The hooks
load `CacheSim.dll` at run time. Without `-CacheSim`, they do nothing.

The hooks need no plugin and no change to `.uproject`, `.Build.cs` or `.Target.cs` files. So you
can build an instrumented executable and put it into a packaged build, for example a build from
the build machine or from Steam.

The hooks use the Unreal Engine 5.8 API. They compile in the editor and Shipping configurations of
Unreal Engine 5.8.4.

Why not a plugin
----------------

A packaged game reads its list of plugins from the `*.upluginmanifest` files and the `.uproject`
file of the build (`FPluginManager::ReadAllPlugins` in `PluginManager.cpp`). A new executable does
not change these files. So a plugin that only the new executable has stays disabled, and its
module does not start. Source files in a module that the build already has do not have this
problem.

Install
-------

The hooks are four files:

| File | Content |
|------|---------|
| `Core/Public/ProfilingDebugging/CacheSimCapture.h` | The capture API. |
| `Core/Private/ProfilingDebugging/CacheSimCapture.cpp` | Loads `CacheSim.dll` and controls the trace. On platforms other than Windows, the functions do nothing. |
| `Core/Public/ProfilingDebugging/CacheSimCounters.h` | The counter session API: measures the same range on the real CPU (see [Counters](Counters.md)). |
| `Core/Private/ProfilingDebugging/CacheSimCounters.cpp` | Reads the time and the core cycles of each execution, and resumes and pauses the profiler of the CPU vendor. On platforms other than Windows, the functions do nothing. |

### In the engine (recommended)

All engine and game modules depend on Core, so any C++ file can start a capture. This needs a
source build of the engine.

1. Copy the folder `Integrations/Unreal/Core` into `Engine/Source/Runtime` of the engine. The files go into the folders of Core, next to the hooks of the other profilers.
2. Build the game target. Only Core and the files that you change compile again.

### In a game module

Use this way when you cannot change the engine. Then only the code of this module can start a
capture.

1. Copy `Core/Public/ProfilingDebugging` into the `Public` folder of the module.
2. Copy `Core/Private/ProfilingDebugging` into the `Private` folder of the module.
3. In `CacheSimCapture.h`, change `#define CACHESIM_API CORE_API` to the export macro of the module, for example `#define CACHESIM_API MYGAME_API`.

### CacheSim.dll

Build CacheSim (see the [README](../README.md)). Then put `build/bin/Release/CacheSim.dll` next to
the game executable, for example in `<Build>/<Game>/Binaries/Win64`. Or give its path with
`-CacheSimDll=<path>`.

Use
---

Include the header in each C++ file that starts a capture:

```cpp
#include "ProfilingDebugging/CacheSimCapture.h"
```

### Capture whole frames

This needs no code change. Start the game with:

```
MyGame.exe -CacheSim -CacheSimFrame=600 -CacheSimFrames=2
```

The capture starts at the start of frame 600 and ends at the start of frame 602. The frame number
is `GFrameCounter`. In builds with a console, `CacheSim.CaptureFrames 2` captures the next 2 frames.

### Capture a part of the code

`BeginCapture` and `EndCapture` capture all code between the two calls, also across functions:

```cpp
UE::CacheSim::BeginCapture(TEXT("CrowdUpdate"));
UpdateCrowd(DeltaTime);
UE::CacheSim::EndCapture();
```

`CACHESIM_CAPTURE_SCOPE` captures one execution of a scope, but only when its name is armed:

```cpp
void UMyCrowdComponent::UpdateAgents(float DeltaTime)
{
	CACHESIM_CAPTURE_SCOPE(CrowdAgents);
	// ...
}
```

Arm the scope with `-CacheSimArm=CrowdAgents` on the command line, or with the console command
`CacheSim.Arm CrowdAgents`. The next execution of the scope is captured, then the scope is not
armed again. This rule lets you keep scopes in code that runs each frame: without it, each frame
starts a capture.

`-CacheSimArm` arms the scope when the engine starts. Then the scope captures its first execution,
which is often in the engine start or in a loading screen. To capture an execution in gameplay,
add `-CacheSimArmFrame=<N>`: the scope is armed at the start of frame N. The log shows the frame
number of each line in the second bracket, for example `[2026.12.08-21.43.42:867][600]`. A first
run without CacheSim tells which frames are gameplay.

To capture a part of one gameplay frame:

1. Put `CACHESIM_CAPTURE_SCOPE(Name)` at the start of the function.
2. Build the game.
3. Start it with `-CacheSim -CacheSimArm=Name -CacheSimArmFrame=<N>`, with N a frame in gameplay.

* Only one capture runs at a time. A `BeginCapture` during a capture returns false and does nothing.
* `BeginCapture` blocks for about 1 second before the trace starts.
* A capture can start after the engine reads the command line. Earlier calls return false.

### Threads

`-CacheSimThreads` selects the threads to trace and their simulated cores. The default is
`GameThread:0`. The thread that calls `BeginCapture` is always traced.

```
MyGame.exe -CacheSim -CacheSimFrame=600 -CacheSimThreads="GameThread:0,RenderThread*:1,RHIThread:2,Foreground Worker*:3-7"
```

* An entry is a thread name with an optional core or core range. A `*` in the name matches any text.
* The threads that match one entry get the cores of the range in turn.
* An entry without a core takes the first free core.
* `none` maps no thread. Then only the thread that starts the capture is traced. Use it for a scope that runs on a worker thread.
* Unreal names its task workers `Foreground Worker #N` and `Background Worker #N`. The log lists the threads that get a core.
* In the console models, cores 0 to 3 share one Zen 2 core complex (L3) or one Jaguar module (L2). Cores 4 to 7 are the second group. Put the threads in the same groups as on the console.
* `steam_deck` has 4 cores. `i5_12600` and `ryzen5_5600` have 6 cores. A larger core number wraps around, so give these models core numbers below their core count.

Each traced thread makes the capture slower. Trace the game thread first. Add more threads when
you need them.

### Counters of the real CPU

Verify each CacheSim finding on the real CPU before you change the code: see
[Verify findings on the real CPU](Counters.md). `CacheSimCounters.h` measures the range of a capture without a trace:
the time and the core cycles of each execution and, with the profiler of the CPU vendor, the hardware counters.

A run makes a capture or a counter session, never both: the trace changes all counters. Thus the same build can do
both, with the same trigger:

```cpp
#include "ProfilingDebugging/CacheSimCounters.h"

// One time, on the thread of the range, at the moment that a capture would start.
UE::CacheSim::FCounterOptions Options;
if (!UE::CacheSim::IsEnabled() && UE::CacheSim::ParseCounterOptions(FCommandLine::Get(), Options))
{
	UE::CacheSim::BeginCounterSession(TEXT("CrowdAgents"), Options);
}

// Around the range, at the places of BeginCapture and EndCapture.
const bool bMeasure = UE::CacheSim::IsCounterSessionActive();
if (bMeasure)
{
	UE::CacheSim::BeginCounterScope();
}
UpdateCrowd(DeltaTime);
if (bMeasure)
{
	UE::CacheSim::EndCounterScope();
	if (!UE::CacheSim::IsCounterSessionActive())
	{
		// All executions are measured: write CrowdAgents_<date>_<time>.counters.csv.
		UE::CacheSim::EndCounterSession(FPaths::ProfilingDir() / TEXT("CacheSim"), {});
	}
}
```

Start the game with `-CacheSimCounters=<N>`, for example 3000. The session measures the next N executions of the
range on the thread that started it.

* `BeginCounterScope` reads the slow values first and the fast values last, and `EndCounterScope` does the
  opposite. So the measured time has only the range.
* On an AMD CPU, add `-CacheSimCountersUProf=<path of CacheSimUProf.dll>` and start the game with
  `AMDuProfCLI collect --start-paused`. Then uProf samples only the range. See
  [Tools/Counters/AMD](../Tools/Counters/AMD/README.md) for the tools, the build of the DLL and the scripts.
* `-CacheSimCountersEtw` writes an ETW event at each start and end of the range, for a Windows PMC trace. This
  backend is experimental: the trace tools are not in the repository yet.
* On an Intel CPU, add `-CacheSimCountersVTune=<path of CacheSimVTune.dll>` and start the game with
  `Tools/Counters/Intel/run_vtune.ps1` in an administrator shell. Then VTune samples only the range. See
  [Tools/Counters/Intel](../Tools/Counters/Intel/README.md) for the tools, the build of the DLL and the scripts.

### Allocations

`UE::CacheSim::TrackAllocation(Address, Size, Tag)` gives a block of memory an owner in the memory
view. `UntrackAllocation(Address)` removes it. See "Tracked allocations" in [Capture](Capture.md).

### Options

| Option | Default | Effect |
|--------|---------|--------|
| `-CacheSim` | off | Loads `CacheSim.dll` at the end of the engine start. Without it, the hooks do nothing. |
| `-CacheSimModel=<name>` | the model of the `CacheSim.dll` build (`ps5`) | CPU model: `ps5`, `xbox_series_x`, `zen2` (both consoles), `jaguar` (PS4 and Xbox One), `steam_deck`, `i5_12600` or `ryzen5_5600`. |
| `-CacheSimThreads=<list>` | `GameThread:0` | Threads to trace and their simulated cores. `none`: only the thread that starts the capture. |
| `-CacheSimFrame=<N>` | none | Captures whole frames, from frame N. |
| `-CacheSimFrames=<M>` | 1 | Number of frames for `-CacheSimFrame`. |
| `-CacheSimArm=<names>` | none | Arms these capture scopes. Separate the names with commas. |
| `-CacheSimArmFrame=<N>` | none | Arms the scopes of `-CacheSimArm` at the start of frame N, not at the engine start. |
| `-CacheSimOut=<folder>` | `Saved/Profiling/CacheSim` | Folder of the capture files. |
| `-CacheSimDll=<path>` | `CacheSim.dll` | Path of `CacheSim.dll`. |
| `-CacheSimCounters=<N>` | none | `ParseCounterOptions` returns true: the game code can start a counter session of N executions in place of a capture. |
| `-CacheSimCountersUProf[=<path>]` | `CacheSimUProf.dll` | The counter session resumes and pauses AMD uProf at the ends of the range. |
| `-CacheSimCountersVTune[=<path>]` | `CacheSimVTune.dll` | The counter session starts and stops Intel VTune, and marks each execution of the range for it. |
| `-CacheSimCountersEtw` | off | Experimental. The counter session writes an ETW event at the ends of the range. |

| Console command | Effect |
|-----------------|--------|
| `CacheSim.CaptureFrames [N]` | Captures the next N whole frames. The default is 1. |
| `CacheSim.Arm <names>` | Arms capture scopes for one capture each. |

The capture file is `<Name>_<date>_<time>.csim` in the output folder. Frame captures have the
name `Frame<N>`. The log category `LogCacheSim` writes the path of each capture file. The debugger
output (`OutputDebugString`) gets the same line, also in Shipping builds that have no log. A tool
such as DebugView shows it.

First run in the editor
-----------------------

A packaged build is not necessary for a first test. Build the editor target of the project in the
Development configuration. Then start the game from the editor executable with a command line,
for example:

```
UnrealEditor.exe C:\Projects\MyGame\MyGame.uproject -game -CacheSim -CacheSimDll=C:\CacheSim\build\bin\Release\CacheSim.dll -CacheSimArm=CrowdAgents -CacheSimArmFrame=600
```

* `UnrealEditor.exe` is in `Engine/Binaries/Win64` of the engine, so give the path of
  `CacheSim.dll` with `-CacheSimDll`.
* `-game` runs the game with the content of the editor. It needs no cook.
* The capture files go to `Saved/Profiling/CacheSim` of the project.
* Do not start the game with F5 in Visual Studio. F5 attaches the debugger, and CacheSim does not
  start a capture under a debugger. Use Ctrl+F5 or a command line.

Put an instrumented executable into a packaged build
-----------------------------------------------------

1. Sync the engine and the game to the changelist of the packaged build.
2. Install the hooks, and add your start and end calls.
3. Build the same target and configuration as the packaged build, with the same build settings.
4. In `<Build>/<Game>/Binaries/Win64`, keep a copy of the original executable. Then put the new executable and its PDB file there.
5. Put `CacheSim.dll` in the same folder.
6. Start the executable directly, with the `-CacheSim` options. Do not start it through Steam or an anti-cheat launcher.
7. Read the capture with `CacheSimReport`. It finds the PDB file next to the executable.

The hooks add no reflected types, so the new executable works with the cooked data of the build.

Read the capture
----------------

Use the path from the log line `LogCacheSim: Wrote the capture <path>`:

```
CacheSimReport <path>
CacheSimReport <path> top --level l1
CacheSimReport <path> export --html report.html --json report.json
```

To measure a change, capture the same frame before and after the change. Then run:

```
CacheSimReport <capture before> compare <capture after>
```

See [Reports](Reports.md) for all commands. AI agents can follow the agent guide in
[.claude/skills/cachesim/SKILL.md](../.claude/skills/cachesim/SKILL.md).

Limits in Unreal
----------------

* **Speed.** One traced thread runs about 0.5 to 0.7 M instructions per second. A game-thread
  frame of 10 ms has roughly 20 to 50 M instructions. So expect 30 to 100 seconds for each frame
  and each traced thread.
* **Timeouts.** The hooks suspend the hang and hitch detection during a capture. Online sessions
  and network connections can still time out. Capture in a standalone, offline session.
* **One long frame.** The game sees the capture as one very long frame. Gameplay code can react
  to the large delta time after the capture.
* **Debuggers and anti-cheat.** A debugger must not be attached: CacheSim then does not start the
  capture. F5 in Visual Studio attaches the debugger. Anti-cheat software can block the trace.
* **C++ exceptions.** Do not throw C++ exceptions during a capture. Unreal disables them by
  default, but some third-party libraries use them.
* **New threads.** Threads that start during a capture are not traced.
* **AVX-512.** Unreal compiles ISPC code also for AVX-512 (`avx512skx`). On a CPU with AVX-512,
  ISPC uses this code, and CacheSim counts its instructions as unknown. Check the decoder
  coverage in the report. On a CPU without AVX-512, ISPC uses AVX2, which CacheSim decodes.
* **Symbols.** The PDB file of a game executable is large, so the first report on a capture is
  slow. Then CacheSimReport stores the symbols in the capture.
* **Installed engines.** A game that an installed (launcher) engine builds gets only public
  symbols for the engine code. The report header then warns about code without source lines, and
  some engine function names are wrong. To study engine code, build the game with a source engine.

Troubleshooting
---------------

| Problem | Cause and fix |
|---------|---------------|
| No `LogCacheSim` lines in the log | `-CacheSim` is not on the command line, or the build does not have the hooks. |
| `Cannot load CacheSim.dll` | Put `CacheSim.dll` next to the game executable, or use `-CacheSimDll=<path>`. |
| `does not have the CacheSim API of these hooks` | The DLL comes from another CacheSim version. Build CacheSim and the hooks from the same commit. |
| `CacheSim did not start the capture` | A debugger is attached. Start the game without a debugger. |
| `No thread matches` | A name in `-CacheSimThreads` is wrong. Use `*` in the name, for example `RenderThread*`. |
| The report shows unknown instructions | The capture has AVX-512 code. See "Limits in Unreal". |

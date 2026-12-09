AMD Zen: verify CacheSim findings with AMD uProf
================================================

This folder has the tools to measure the hardware counters of a CacheSim range on an AMD Zen CPU under
Windows. Read [Verify findings on the real CPU](../../../Docs/Counters.md) first: it gives the rule, the method and
how to classify a finding.

Status: done for Windows. Validated on Zen 3 (AMD Ryzen 9 5900X, family 19h model 21h) with AMD uProf 4.1.396
on Windows 11 build 26200.

How it works
------------

1. The program runs under `AMDuProfCLI collect --start-paused`, so the collection starts paused.
2. At each start of the range, the program calls `amdProfileResume()` of the uProf SDK. At each end, it calls
   `amdProfilePause()`. `CacheSimUProf.dll` (folder `CacheSimUProf`) wraps the two calls, so the program does not
   link the SDK. The Unreal hooks load the DLL at run time.
3. uProf samples PMC events (event-based sampling, EBP) or IBS ops only inside the range.
4. `uprof_scope.py` keeps the samples of the thread of the range. `uprof_compare.py` puts them next to the
   CacheSim numbers of the same range.

| File | Content |
|------|---------|
| `CacheSimUProf/` | Source and CMake file of `CacheSimUProf.dll`: exports `CacheSimUProf_Resume`, `CacheSimUProf_Pause` and `CacheSimUProf_LastError`. Resume and pause return 1 on success. |
| `run_uprof.ps1` | Starts a program under `AMDuProfCLI` with an event preset, then translates the session. |
| `uprof_scope.py` | The samples of the range: by event, by function (CacheSim names) and by part (call stacks). |
| `uprof_compare.py` | The measured numbers next to the CacheSim numbers: totals, parts, functions, rank correlation. |
| `../counters_frames.py` | Time and core cycles of each execution, from the counter session file. |
| `../cachesim_parts.py` | Function-to-part map from the CacheSim call tree. |

Tools and where to get them
---------------------------

The repository does not contain AMD uProf. Install it on the machine of the measurement.

| Tool | Version | Where to get it | Notes |
|------|---------|-----------------|-------|
| AMD CPU | Zen 2, Zen 3 or Zen 4 | - | The presets of `run_uprof.ps1` are validated on Zen 3 only. See "Other AMD families". |
| Windows | 10 or 11, x64 | - | - |
| AMD uProf | 4.1.396 (tested) | https://www.amd.com/en/developer/uprof.html (free download, AMD license) | The installer needs administrator rights. It installs the kernel drivers `AMDCpuProfiler`, `AMDPcore` and `AMDPowerProfiler`. Default folder: `C:\Program Files\AMD\AMDuProf`. Later versions probably work: check the commands of this page. |
| Python | 3.8 or later | https://www.python.org/downloads/ | The scripts use only the standard library. |
| Visual Studio 2022 with the C++ workload, CMake 3.16 or later | - | https://visualstudio.microsoft.com/ | For `CacheSimUProf.dll`. |
| CacheSim | this repository | - | `CacheSimReport.exe` for the capture of the same range. |

Do not install uProf or its drivers without the permission of the owner of the machine.

The method uses these files of uProf:

| File | Use |
|------|-----|
| `bin\AMDuProfCLI.exe` | `collect` (the run), `report` (the translation that writes `cpu.db`), `info` (checks) |
| `include\AMDProfileController.h`, `lib\x64\AMDProfileController.lib` | The SDK of the pause and resume API. A static library that needs the dynamic CRT (`/MD`). |
| `bin\Data\Events\<family>_<model digit>.xml` | The PMC events and unit masks of each CPU, for example `0x19_0x2.xml` for family 19h model 20h to 2Fh. |

Check the machine
-----------------

Run these commands in PowerShell:

```powershell
& "C:\Program Files\AMD\AMDuProf\bin\AMDuProfCLI.exe" --version
& "C:\Program Files\AMD\AMDuProf\bin\AMDuProfCLI.exe" info --system
Get-CimInstance Win32_SystemDriver | Where-Object Name -in "AMDCpuProfiler", "AMDPcore" | Select-Object Name, State
```

The output of `info --system` must show:

| Line | Value |
|------|-------|
| `Core PMC` | `Yes` |
| `IBS`, `IBS OP Sampling` | `Yes` |
| `EBP Supported`, `IBS Supported` | `Yes` |
| `Hypervisor Enabled` | `No` |

If `Hypervisor Enabled` is `Yes`, a hypervisor runs, for example VBS (memory integrity), Hyper-V or WSL 2. Then IBS
does not work, and the PMC events can be wrong. To turn off the hypervisor is a change of a security setting: the
owner of the machine decides.

The collection needs no administrator rights after the installation.

Build CacheSimUProf.dll
-----------------------

The CacheSim build makes the DLL when CMake finds the uProf SDK:

```powershell
cmake -G "Visual Studio 17 2022" -A x64 -S . -B build -DCACHESIM_UPROF_DIR="C:/Program Files/AMD/AMDuProf"
cmake --build build --config Release --target CacheSimUProf
```

The DLL goes to `build/bin/Release/CacheSimUProf.dll`. When CMake does not find the SDK, it writes
"AMD uProf SDK not found" and does not make the DLL.

Prepare the program
-------------------

### Unreal Engine game

1. Install the CacheSim hooks with `CacheSimCounters.h` and `CacheSimCounters.cpp` (see [Unreal Engine](../../../Docs/Unreal.md)).
2. Start a counter session in the game code, at the moment that a capture would start, on the thread of the range.
   Put `BeginCounterScope` and `EndCounterScope` at the places of `BeginCapture` and `EndCapture`. The section
   "Counters of the real CPU" of `Docs/Unreal.md` has an example.
3. Start the game with `-CacheSimCounters=<N> -CacheSimCountersUProf=<path of CacheSimUProf.dll>`. Do not use
   `-CacheSim` in the same run.

The session writes `<Name>_<date>_<time>.counters.csv` into the folder that the game code gives to
`EndCounterSession`. Its header gives the thread of the range, which `uprof_scope.py` needs.

### Other programs

Call the SDK around the range, or load `CacheSimUProf.dll` with `LoadLibrary`:

```cpp
#include "AMDProfileController.h" // Link AMDProfileController.lib. Use the dynamic CRT (/MD).

for (int Frame = 0; Frame < 3000; ++Frame)
{
    amdProfileResume();
    UpdateFrame(); // The range of the CacheSim capture.
    amdProfilePause();
}
```

`uprof_scope.py` needs a counters file with the header lines `# thread_id=<thread of the range>` and
`# executions=<number of executions>`, as the hooks write it. Write it from the program, or by hand. The program must
be a child process of `AMDuProfCLI`, because the SDK finds the collection through the parent process.

Run
---

`run_uprof.ps1` starts the program under `AMDuProfCLI collect --start-paused` with one preset and then translates
the session (`AMDuProfCLI report`), which writes `cpu.db` and `report.csv` into the session folder:

```powershell
.\run_uprof.ps1 -OutDir D:\Counters\core_run1 -Preset core -Program D:\Build\Game.exe `
    -ProgramArgs @("-CacheSimCounters=3000", "-CacheSimCountersUProf=D:\CacheSim\build\bin\Release\CacheSimUProf.dll", "-CacheSimOut=D:\Counters\core_run1")
```

| Preset | Events (interval) | Use | Samples for each execution, overhead (Lyra example) |
|--------|-------------------|-----|---------------------|
| `ipc` | cycles, instructions (1,000,000) | IPC with the lowest overhead | 4, less than 1 % |
| `core` | cycles, instructions (500,000), dispatch stalls PMCx0AE 0xF7 and PMCx0AF 0x2F (250,000), op queue empty (100,000), L2 misses of data PMCx064 0x08 (25,000) | Where the cycles go | 19, 4 % to 9 % |
| `memory` | L1D demand fills from L2, L3 of the CCX, other CCX, DRAM (PMCx043), all L1D fills (PMCx044), cycles | Where the data comes from | 5, less than 3 % |
| `stall` | load queue, store queue, integer registers (PMCx0AE), retire queue, integer schedulers (PMCx0AF), each alone (100,000), cycles | The cause of the stalls | 12, less than 2 % |
| `front` | instruction cache misses, op cache misses, branch mispredictions (25,000), branches (250,000), ITLB walks, cycles | The front end | 9, less than 2 % |
| `ibs` | IBS op, one sample for each 100,000 dispatched ops | Latency and source of the loads, by function | 14, 0 % to 5 % |
| `custom` | the `-Events` of the command line | Other events | - |

`-CallStacks` adds `--call-graph 1:392:user:fpo` for the part split by call stack. Call stacks make the range much
slower (+58 % in the Lyra study). Use the totals of runs without call stacks.

A good set of runs:

1. Two runs without uProf (the game alone, with `-CacheSimCounters=N`): the time and the core cycles, and the
   baseline of the overhead.
2. Two runs of `core`, two of `memory` and two of `ibs`. One run of `stall` and one of `front`.
3. If you need the part split by call stack: one `core` run with `-CallStacks`.

Use 2000 or more executions in each run.

Analyze
-------

```powershell
# The CacheSim reports of the capture of the same range.
CacheSimReport <capture> top --format json --limit 100000 --min-fills 0 --out functions.json
CacheSimReport <capture> tree --format json --depth 400 --min-share 0 --out tree.json

# Optional: the parts of the range, as regexes of the outermost function of each part.
python -I ..\cachesim_parts.py tree.json parts.json --part "prepass=^FSlateApplication::DrawPrepass$" --part "paint=^FSlateApplication::DrawWindowAndChildren$"

# For each run: the time of each execution, and the uProf samples of the range.
python -I ..\counters_frames.py <run>\<Name>_<date>_<time>.counters.csv --json <run>\frames.json
python -I uprof_scope.py <run>\uprof\<session> <run>\<Name>_<date>_<time>.counters.csv --json <run>\scope.json

# All runs together, next to CacheSim.
python -I uprof_compare.py --cachesim functions.json --parts parts.json `
    --uprof core_run1\scope.json --uprof core_run2\scope.json --uprof memory_run1\scope.json --uprof ibs_run1\scope.json `
    --counters timer_run1\<file>.counters.csv --json compare.json --md compare.md
```

`compare.md` has the tables for a report. `compare.json` has the same numbers for agents (schema
`cachesim-counter-compare/1`).

Read the results
----------------

| Question | Number | Events (family 19h) | How to read it |
|----------|--------|---------------------|----------------|
| How much time? | Core cycles of each execution | APERF of the counter session, PMCx076 | The median and the spread over the executions. |
| Is the core busy? | IPC | PMCx0C0 / PMCx076 | Zen 3 can dispatch 6 ops in each cycle. An IPC below 1 shows stalls. |
| Do loads block the core? | Retire queue full | PMCx0AF, unit mask 0x20 | The oldest op waits, often a load that misses. The main data stall. |
| Do stores block the core? | Store queue full | PMCx0AE, unit mask 0x04 | Many stores to lines that are not in the L1. |
| Are many loads in flight? | Load queue full | PMCx0AE, unit mask 0x02 | Many misses at the same time. |
| Is the front end the limit? | Op queue empty, instruction cache misses, op cache misses | PMCx0A9, PMCx18E 0x18, PMCx28F 0x04 | A large share means that a data layout change helps less. |
| Where does the data come from? | L1D demand fills by source | PMCx043: 0x01 L2, 0x02 L3 or another L2 of the CCX, 0x04 other CCX, 0x08 DRAM | Fills from beyond the L2 compare with the CacheSim memory fills. |
| How many L2 misses? | L2 misses of data requests | PMCx064, unit mask 0x08 | Includes the L1 prefetches that miss the L2. |
| How long does a miss take? | Load latency by source | IBS op: `DcMissLat`, data source, L2 hit latency | Lyra example: L2 hit 16 to 22 cycles, L3 79 to 84 cycles, DRAM 393 cycles. |
| Which function pays? | Miss latency per function | IBS op (exact address of the op) | Compare the ranking with the CacheSim wasted bytes. |

The stall events can count the same cycle, so their shares do not add up to 100 %.

Validation on the Zen 3 machine
-------------------------------

| Check | Result |
|-------|--------|
| Pause and resume limit the samples to the range | A test program with a function inside and a function outside the range: 0 samples outside, 99.98 % inside. |
| Counts | A loop of exactly 4.0 G instructions gives 3.99 G (interval 400,000). 6 events at a time are correct. |
| Lost events | Each EBP sample loses about 1,500 events: −6.4 % at interval 25,000, −1.75 % at 100,000, −0.36 % at 400,000 (IPC 1). Keep 70 µs or more between two samples of one event. |
| Skid | An EBP sample comes about 0.3 µs (1,500 cycles) after the event, often at the next instruction that waits for memory. EBP numbers are good for totals and parts, not for single functions. |
| IBS | Precise: the DRAM loads of a test program are all in the right function. |
| Cost of the API | `amdProfileResume` about 7.8 µs, `amdProfilePause` about 0.1 µs, both outside the range. |

Pitfalls
--------

- **Minimum interval.** uProf 4.1 accepts PMC intervals of 25,000 or more. When other events are valid, an event
  with a lower interval is dropped without an error. Check the `MONITORED EVENTS` part of `report.csv`.
- **Unit masks.** uProf rejects bits that the CPU does not define. On Zen 3, PMCx0AE takes 0xF7, not 0xFF.
- **Call stacks.** They cost about 13 µs for each sample, and 45 % of the samples have no part function in the
  stack (unwind interval of 1 ms, failed unwinds). Use them only to check the part split.
- **Child process.** Start the program with `AMDuProfCLI`. A program that another process starts cannot resume
  the collection.
- **Translation.** `cpu.db` exists only after `AMDuProfCLI report -i <session>`. `run_uprof.ps1` does it.
- **Event lists.** `AMDuProfCLI info --list pmu-events` waits for a key press. Read the XML files in
  `bin\Data\Events` instead.
- **IBS counts loads, not lines.** Several loads to one missing line count several times. The IBS source counts are
  thus higher than the fills of PMCx043.
- **IBS event IDs.** `uprof_scope.py` knows the IBS columns of uProf 4.1 (`event#0x100000000fXXX` in `cpu.db`).
  Check them with a newer uProf.
- **Noise between runs.** The median core cycles of two runs differ by up to about 3 %. Compare ratios (IPC, shares)
  between runs, and give the spread.

Other AMD families
------------------

The event codes PMCx076 (cycles), PMCx0C0 (instructions), PMCx043 and PMCx044 (fills by source) exist on Zen 2, Zen 3
and Zen 4. The unit masks of the dispatch stall events (PMCx0AE, PMCx0AF) differ between the families. Before you
use the presets on another family:

1. Find the family and the model with `AMDuProfCLI info --system`.
2. Open `bin\Data\Events\<family>_<model digit>.xml` of uProf, for example `0x17_0x7.xml` for Zen 2 (family 17h model
   71h) or `0x19_0x6.xml` for Zen 4 (family 19h model 61h).
3. Check each event and unit mask of the preset. Use `-Preset custom -Events ...` for the changed events.
4. Repeat the validation of the counts with a test program of known size.

`run_uprof.ps1` writes a warning when the CPU is not family 19h model 20h to 2Fh.

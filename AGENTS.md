Notes for AI agents
===================

CacheSim simulates the caches of console CPUs for a traced Windows program. Its reports tell how
many bytes of each fetched cache line the program used.

Use CacheSim
------------

* To capture a program, read the reports and compare captures, follow
  [.claude/skills/cachesim/SKILL.md](.claude/skills/cachesim/SKILL.md). Claude Code loads it as
  the `cachesim` skill. Other agents can read it as a Markdown file.
* To capture an Unreal Engine game, read [Docs/Unreal.md](Docs/Unreal.md).
* CacheSim counts fills, not time. Before you propose a change for a CacheSim finding, verify on the target
  CPU that the finding causes stalls in the pipeline. Follow [Docs/Counters.md](Docs/Counters.md). The tools
  of each CPU vendor are in `Tools/Counters` (AMD uProf: `AMD/`, Intel VTune: `Intel/`). They need a profiler that is not in
  the repository: check that it is on the machine. Do not install it without the permission of the user. If
  you cannot verify, report the finding as "not verified".

To use the skill in another project, copy the folder `.claude/skills/cachesim` into the
`.claude/skills` folder of that project, or into `~/.claude/skills`.

Change CacheSim
---------------

| Folder | Content |
|--------|---------|
| `CacheSim/` | The DLL: single-step trace, access decoder, cache models, call tracker, capture writer. |
| `Analysis/` | Capture reader, model, memory view, and the reports: text, Markdown, JSON, HTML, compare. |
| `Tools/CacheSimReport/` | The command-line tool. |
| `Tools/*.py`, `Tools/CompareChecks/` | Golden tests and compare tests. |
| `Tools/Counters/` | Verification on the real CPU: the AMD uProf shim and scripts (`AMD/`), the Intel VTune shim and scripts (`Intel/`), the C++ counter session (`CounterSession.h`), and scripts for any CPU. |
| `Examples/` | Example programs. LayoutPatterns, EdgeCases, RaylibSwarm and the cache checks (`Examples/CacheChecks`) have expected results. |
| `Integrations/Unreal/` | Capture hooks and counter sessions for Unreal Engine. |
| `UnitTest/` | Unit tests. They need the googletest submodule. |
| `UI/` | The original Qt viewer. |
| `Docs/` | Documentation. |

Build and test:

```
cmake -G "Visual Studio 17 2022" -A x64 -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release
```

Rules:

* `CacheSim/CacheProfiles.h` is the only place that defines the CPU models. Do not write model names or cache sizes in other code.
* The JSON schema `cachesim-report/1` changes only by new keys. Do not remove or rename a key.
* When a change can change the numbers, run all CTest tests. Update `Docs/Metrics.md` and the expected ranges when the numbers change on purpose.
* Write the documentation in ASD-STE100 Simplified Technical English.
* The repository stores the files with LF line endings.

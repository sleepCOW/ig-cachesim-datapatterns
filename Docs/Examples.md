Examples
========

The examples are in `Examples/`. The programs go to `build/bin/Release`. LayoutPatterns,
EdgeCases, RaylibSwarm and the cache checks write the expected ranges of their numbers next to
the capture, and CTest compares the capture with these ranges (the golden tests).

| Program         | What it shows |
|-----------------|---------------|
| HelloWorld      | The minimum capture. |
| ThreadedExample | A capture with more than one thread. |
| Benchmark       | The speed of the capture. |
| LayoutPatterns  | Data layouts with a known utilization. |
| EdgeCases       | Cases that stress the capture, the call tracker and the metrics. |
| CheckBasic, CheckCacheModel, CheckSharedArray | Cache checks: functions whose accesses are known exactly. |
| RaylibSwarm     | A game-like update with three data layouts, in a window. |

LayoutPatterns, EdgeCases, the cache checks and RaylibSwarm accept `--model <name>` and
`--output <file.csim>`. `CacheSim/CacheProfiles.h` has the model names.
The results on this page are for `--model jaguar`, unless the text names another model. Without `--model`,
the programs use the compile-time model.
The other examples use the environment variables `CACHESIM_MODEL` and `CACHESIM_OUTPUT`.

Run the golden tests:

```
ctest --test-dir build -C Release
```

The compare tests capture a program two times and check the report of `CacheSimReport compare`.
Their expected values are in `Tools/CompareChecks`:

| Test | Captures | Checks |
|------|----------|--------|
| `Compare_LayoutPatterns_repeat` | Two runs of LayoutPatterns | The two runs give the same numbers. |
| `Compare_RaylibSwarm_aos_to_split` | RaylibSwarm with the `aos` and the `split` layout | The split layout removes more than 250 KB of wasted bytes, and the memory utilization goes up by more than 50 percentage points. |

Benchmark
---------

```
Benchmark loop    [elements]            one thread, a loop over an array
Benchmark calls   [elements] [depth]    one thread, one call and one return for each element
Benchmark threads [count] [elements]    count traced threads, a loop on each thread
```

The program prints the time with and without the trace. The capture summary on stderr gives
the number of instructions. For the measured rates, see "Speed" in [Capture](Capture.md).

LayoutPatterns
--------------

Each pattern is one function with a known share of used bytes. The values below come from the
Jaguar model. The memory fill utilization and the per-call density are almost equal in all
patterns, because each pattern reads its own data one time.

| Function          | Data access                                         | Expected      | Measured |
|-------------------|-----------------------------------------------------|---------------|----------|
| `AosReadOneField` | 4 bytes of each 64-byte particle                    | 6.25 %        | 6.25 %   |
| `SoaReadOneField` | the same field in its own array                     | 100 %         | 100 %    |
| `AosReadPosition` | 12 bytes of each particle                           | 18.75 %       | 18.75 %  |
| `HotColdSplit`    | a 16-byte hot struct                                | 100 %         | 99.99 %  |
| `LinkedListChase` | next pointer and value of each 64-byte node         | 18.75 %       | 18.75 %  |
| `RandomGather`    | random 4-byte reads in a 16 MB table                | about 6.25 %  | 6.8 %    |
| `StridedWrite`    | 1 byte in each line                                 | 1.56 %        | 1.56 %   |
| `BitFlagTest`     | one bit of a flag word in each line                 | 1 to 4 bytes  | 6.25 %   |
| `FullCopy`        | all bytes                                           | 100 %         | 99.99 %  |
| `PaddedStruct`    | 10 of each 24 bytes                                 | 41.7 %        | 41.7 %   |
| `PackedStruct`    | the same fields in 16 bytes                         | 62.5 %        | 62.5 %   |

`BitFlagTest` reads 4 bytes, because the compiler loads the whole flag word. `UselessPrefetch`
shows unused prefetches, and `StackHeavy` shows stack fills.

EdgeCases
---------

```
EdgeCases [--model <name>] [--output <file.csim>] [--case <name>]
```

Without `--case`, all cases run in one capture.

| Case              | What it tests | Result (Jaguar) |
|-------------------|---------------|-----------------|
| `LineStraddle`    | 8-byte loads from 9-byte packed records. Some loads touch two lines. | 88.9 % in both metrics: 8 of 9 bytes. |
| `ColumnWalk`      | A column walk of a matrix with a 4096-byte row pitch, and the same walk with a 4160-byte pitch. | 4096 bytes: 6.25 % at L1, 100 % at memory and per call. 4160 bytes: 100 % at L1. |
| `FalseSharing`    | Two threads on cores 0 and 4 increment two counters in one line, then in two lines. | One line: 54 K L1 fills, all ended by the other core, 8 bytes used each. Two lines: 2 fills. |
| `DeepRecursion`   | 4001 nested calls. | 4001 complete calls, maximum depth 4006. |
| `LongJump`        | A `longjmp` out of 65 nested calls, then a normal call. | 65 calls of `JumpDeep`, 1 return mismatch, and 1 complete call after the jump. |
| `AllocationChurn` | 256 tracked blocks freed and 256 new blocks with another tag at the same addresses. | Each tag gets its touched bytes. The memory view reports 12 KB of shared bytes. |
| `TagBuffer`       | 4 tracked blocks that get their tag texts from one reused buffer. | Each tag gets the 256 bytes of its block. |
| `ThreadExit`      | A traced thread that exits before the capture ends. | The capture completes, with the data of the thread. |
| `InstructionCount` | A function of 1000 NOP instructions and a RET. | 1002 instructions: MSVC puts one more NOP at the function start. Each instruction counts one time. |

Cache checks
------------

The three programs in `Examples/CacheChecks` run functions whose memory accesses are known
exactly. Each function uses its own page-aligned blocks, so most expected values are exact
counts: fills, used bytes, written bytes, per-call lines, and the touched bytes of each tracked
block. CTest runs each program for each CPU model (`CheckBasic_jaguar` ... `CheckSharedArray_ryzen5_5600`).

The functions get their loop constants from parameters. A constant in the code is a vector in the
read-only data of the program, and its line counts for the function too.

`CheckBasic` has one function for each access pattern:

| Function             | Accesses | Expected |
|----------------------|----------|----------|
| `ReadAll`            | all bytes of 128 lines | 128 fills, 100 % |
| `ReadOneBytePerLine` | 1 byte of each of 256 lines | 256 fills, 1.56 % |
| `WriteHalfLines`     | four 8-byte stores in each of 128 lines | 50 %, 4096 written bytes, 512 writes |
| `IncrementAll`       | read and write of all bytes of 64 lines | 100 %, 4096 written bytes |
| `ReadIds`            | 4 of each 32 bytes | 12.5 % |
| `SumRangeTwice`      | two calls of `SumRange` read the same 64 lines | `SumRange`: 64 fills, 2 calls. `SumRangeTwice`: 64 lines for each call, no own lines |
| `StackOnly`          | a 2 KB stack buffer | no data fills, no per-call lines, about 32 stack fills |

`CheckCacheModel` checks the cache model and the decoder:

| Function             | Accesses | Expected |
|----------------------|----------|----------|
| `SumWords`           | two calls read 64 KB | 1024 memory fills, 2048 L1 fills: LRU replaces each line before the second call |
| `SetConflict`        | one line more than the L1 ways in one L1 set, 10 rounds | 8 ways: 9 memory fills, 90 L1 fills. 12 ways (`i5_12600`): 13 and 130 |
| `StraddleReads`      | 64 8-byte loads across line boundaries | 65 lines, 512 used bytes, 64 misses |
| `StraddleSimd`       | 32 16-byte loads across line boundaries | 33 lines, 512 used bytes |
| `PrefetchUnused`     | prefetch of 32 lines | 32 unused prefetches, no per-call lines |
| `PrefetchThenRead`   | prefetch, then 4 bytes of each line | 32 fills, 128 used bytes, no misses |
| `RepCopy`, `RepFill` | `REP MOVSB` of 4096 bytes, `REP STOSQ` of 512 quadwords | one traced instruction and one access for each iteration |
| `AtomicIncrements`   | `LOCK XADD` on 64 lines | 256 used and written bytes |
| `BitTests`, `BitTestsNegative` | `BT` with a register bit offset, also negative | the dword of the bit, in the bitmap |
| `IndexedGather`      | one word of 256 lines in the order of an index table | 264 lines |
| `TouchLines`         | two calls read 1 byte of each line of 3 MB | Jaguar: 98304 memory fills. Models with an L3: 49152, because the L3 keeps the lines that the L2 replaces |

`CheckSharedArray` has callers and callees that use the same lines:

| Function | Accesses | Expected |
|----------|----------|----------|
| `OuterPass`, `ReadTail` | the caller reads bytes 0-7 and writes bytes 8-11, the callee (through a function pointer) reads bytes 48-63 | the caller gets the fill with 28 used bytes. Own density 18.75 %, inclusive 43.75 % |
| `ProcessEdges`, `ProcessMiddle` | the caller reads the first and the last 80 bytes, the callee the bytes between | the caller gets 4 fills with all bytes used, the callee 60 |
| `RecursiveSum` | halves of 16 KB down to one line | 511 calls, 4.5 lines per call |
| `VisitAll` | two visitors read two parts of each entity through virtual calls | the first visitor gets the fills, with 24 used bytes |
| `ChaseInterior` | pointers into the middle of the entities, a read 48 bytes before the pointer | 16 used bytes of each line |
| `GlobalTable` | RIP-relative reads of a global array | all bytes in the table |
| `ShiftArray` | `memmove` of 4096 bytes 8 bytes up | 65 lines in the call; `memmove` gets the fills |
| `SharedReader`, `SharedWriter` | cores 0, 1 and 4 read 64 lines, then core 4 writes them | 128 memory fills (one in each cluster), 64 invalidated memory fills and 128 invalidated L1 fills |

The workers call `SharedReader` through `ReadJob`, which ends with a tail call (`JMP`). The checks
expect 3 calls of `SharedReader`: see "Per-call data density" in [Metrics](Metrics.md).

RaylibSwarm
-----------

The swarm example needs raylib. Set `CACHESIM_RAYLIB_DIR` to a raylib source tree, then
configure CMake again:

```
cmake -S . -B build -DCACHESIM_RAYLIB_DIR=C:/raylib/raylib
cmake --build build --config Release --target RaylibSwarm
```

The program moves 6000 agents, sorts them into a grid of 16-pixel cells, and pushes apart the
agents of each cell. The same update runs on three layouts of the agent data:

| Layout  | Data |
|---------|------|
| `aos`   | One 128-byte struct for each agent: position, velocity, color, health, name, inventory. |
| `soa`   | One array for each field. |
| `split` | A 16-byte hot struct (position and velocity) and a cold struct for the other fields. |

Keys in the window: `1`, `2` and `3` select the layout. `C` captures the next update. `+` and
`-` change the number of agents. Without a window:

```
RaylibSwarm --headless --layout soa --frames 22 --capture-frame 20 --output swarm_soa.csim
```

Results of one update with 6000 agents (Jaguar):

| Layout  | Memory fills | Utilization | Wasted   | L1 fills | L1 utilization |
|---------|--------------|-------------|----------|----------|----------------|
| `aos`   | 6851         | 34.2 %      | 288.6 KB | 34.6 K   | 18.2 %         |
| `soa`   | 2352         | 99.6 %      | 644 B    | 21.6 K   | 27.9 %         |
| `split` | 2349         | 99.7 %      | 452 B    | 17.6 K   | 34.6 %         |

The integration reads and writes 16 bytes of each agent. With `aos`, it uses 25 % of each
fetched line. With `soa` and `split`, it uses all bytes.

The per-call view shows a second effect. `ResolveCell` reads the agents of one cell, and the
agents of a cell are at random indices:

| Layout  | Lines per call | Density per call |
|---------|----------------|------------------|
| `aos`   | 8.8            | 11.9 %           |
| `soa`   | 14.2           | 7.4 %            |
| `split` | 8.8            | 11.9 %           |

With `soa`, each agent needs a line for each field, so a call touches more lines and uses less
of each line. The `split` layout is the best for both the linear integration and the random
access of the cells.

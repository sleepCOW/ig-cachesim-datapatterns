Metrics
=======

This page defines the numbers of the reports and tells how CacheSim measures them. All numbers
come from a simulation. CacheSim does not read hardware counters. To find out if a finding costs
time on a real CPU, see [Verify findings on the real CPU](Counters.md).

Fills and residencies
---------------------

* A **fill** is a 64-byte line that the simulated cache loads.
* A **residency** is the time from the fill until the line leaves the cache. A line leaves the
  cache when the cache replaces it, when another core writes it, or when the capture ends.
* During a residency, CacheSim keeps a 64-bit mask for the line. Each bit is one byte that an
  instruction read or wrote.
* When the residency ends, its used bytes count for the **node** that caused the fill. A node is
  an instruction address with its call path.

The reports show two fill levels:

| Level    | A fill is                                     | The residency lasts while |
|----------|-----------------------------------------------|---------------------------|
| `memory` | a line that comes from DRAM                   | Jaguar: the L2 of the module holds the line. Models with an L3: an L2 or the L3 of the core complex holds the line. |
| `l1`     | a line that comes into the L1 data cache of one core | that L1 holds the line. |

Stack lines and instruction fetches are not data fills. The reports count them separately.
All cache levels use true LRU replacement.

Fetch utilization
-----------------

| Number               | Definition |
|----------------------|------------|
| `utilization`        | used bytes / (fills × 64). 1.0 means that the program used every fetched byte. |
| `wasted_bytes`       | fills × 64 − used bytes: bandwidth and cache space for bytes that nobody used. |
| `used_bytes_per_fill`| distribution of the used bytes of each fill, 0 to 64: min, p10, p25, p50, p75, p90, p99, max, mode and mean. |
| `written_bytes`      | bytes that the program wrote during the residencies. |
| `unused_prefetches`  | lines that a prefetch instruction loaded and that nobody used. |
| `byte_use`           | for each byte offset 0 to 63: the share of the memory fills that used this byte. |

A fill counts for the instruction that caused the fill, also when other code uses the line later.
For example, function A loads a line and function B reads the other bytes of the line. Then the
fill of A gets the bytes of B too.

`byte_use` shows the hot fields of data that is 64-byte aligned. The text report draws it as a
strip of 32 characters, 2 bytes for each character:

```
#  50 % or more of the fills use these bytes
+  10 % or more
.  some fills
_  no fill
```

The two levels tell different things. The `ColumnWalkPow2` case of the EdgeCases example reads
a matrix column by column. Its rows are 4096 bytes apart, so all rows go into the same L1 set:

| Level  | Utilization | Reason |
|--------|-------------|--------|
| memory | 100 %       | The L2 keeps all rows, so each line from DRAM is fully used. |
| l1     | 6.25 %      | The L1 set has 8 ways for 64 rows. Each L1 fill serves one 4-byte read. |

Per-call data density
---------------------

A call starts at the first instruction after a `CALL`. It ends when the stack pointer becomes
higher than at the start of the call: at the return, or at a `longjmp` out of the call.

A tail call also starts a call. In a tail call, a function jumps (`JMP`) to another function
after it removed its stack frame. The compiler makes tail calls from calls at the end of a
function, and Control Flow Guard sends each indirect call through a jump. The call of the target
ends at the same return as the call of the jumping function, so the jumping function contains the
lines of its target, as with a `CALL`.

* Windows: CacheSim finds the change of the function with the unwind data of the modules. It does
  not find a jump between two leaf functions without a stack frame that are next to each other
  in the code. Then the target is part of the call of the jumping function.
* Linux: CacheSim does not find tail calls.

For each call, CacheSim collects the distinct data lines that the call touched and the bytes
that it read or wrote in them:

* `lines`: the lines that the call touched, with its callees.
* `density`: used bytes / (lines × 64).
* `self_density`: the same for the instructions of the function itself, without the callees.

Over all calls of a function, the reports give:

| Number                  | Definition |
|-------------------------|------------|
| `calls`                 | complete calls in the capture. |
| `partial_calls`         | calls that started before the capture or did not end before its end. They are not in the other numbers. |
| `instructions_per_call` | mean number of instructions of the function itself in a call, without callees. |
| `lines_per_call`        | mean number of lines that a call touched. `max_lines_per_call` is the maximum. |
| `density_per_call`      | distribution of the density over the calls: min, p10, p25, p50, p75, p90, max and mode. |
| `density`               | used bytes of all calls / (lines of all calls × 64). |
| `unused_bytes_per_call` | mean bytes in the touched lines that a call did not use. |

Per-call density does not use the cache model. It shows the layout of the data that one call
needs. Fetch utilization also shows the behavior of the cache: evictions, set conflicts, and
the reuse of lines between calls. In the column walk above, the per-call density is 100 %.

Stack lines are not counted. A recursive function has one call for each level. The capture
also counts `return_mismatches`: frames that ended without their own return, for example
after a `longjmp`, and `tail_calls`: the calls that a tail call started.

Sharing between cores
---------------------

`invalidated_fills` counts the fills that ended because another core wrote the line.

* Jaguar: a write removes the line from the L1 caches of the other cores and from the L2 of the
  other module.
* Models with an L3: a write removes the line from the other cores of the core complex and from
  the other core complex, if the CPU has one.

The used bytes of these fills tell the cause:

* Few used bytes: the cores write different bytes of one line. This is **false sharing**.
  Put the data of each core in its own line.
* Many used bytes: the cores use the same data, for example a lock or a shared counter.
  This is true sharing.

In the `FalseSharingLoop` case of the EdgeCases example, two threads on cores 0 and 4 increment
two 8-byte counters in one line. The capture has 54 K L1 fills that the other core ended, each
with 8 used bytes. With one line for each counter, the same work has 2 fills.

Memory view
-----------

For each touched 4 KB page, the capture counts for each of its 64 lines: reads, writes, the
mask of touched bytes, and memory fills. The reports give the touched memory to owners:

* tracked allocations, by tag (see [Capture](Capture.md))
* module images: globals, constants and code of the program and its DLLs
* the stacks of the traced threads
* untracked memory: all other memory

| Number          | Definition |
|-----------------|------------|
| `allocated_bytes` | size of the allocations, module or stack of the owner. |
| `touched_bytes` | bytes of the owner that any access touched during the capture. |
| `touched_share` | touched bytes / allocated bytes: how much of the owned memory the capture used. |
| `lines`         | lines with touched bytes of the owner, and lines that it owns. |
| `density`       | touched bytes / (lines × 64): how much of each touched line the capture used. |
| `reads`, `writes`, `memory_fills` | counters of the lines that the owner owns. |

The counters are per line, and one line can hold bytes of two owners. The owner with the most
touched bytes in a line gets the counters of the line. Each owner counts the line in `lines`.

`shared_touched_bytes` counts touched bytes that belong to more than one tag. This occurs when
the program frees a tracked block and allocates a block with another tag at the same address
during one capture. The counters have no time, so these bytes count for both tags.

The HTML report draws a heat map of the touched pages. Each cell is one line. The color shows
the accesses, the touched bytes or the memory fills of the line.

Limits of the numbers
---------------------

* **Byte granularity.** An access to one bit counts the whole byte. A test of one flag bit in a
  4-byte word counts 1 to 4 bytes, as the compiler loads them.
* **No time in the masks.** A byte that the program reads 100 times counts one time.
* **No hardware prefetcher.** A real CPU loads more lines for a stream. The model loads only the
  lines that instructions touch, and the lines of software prefetches.
* **Counts, not cycles.** A fill from DRAM and a fill from the L2 count the same in the
  utilization numbers. Use the hit and miss counters for the cost of the misses.

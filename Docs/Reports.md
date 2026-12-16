Reports
=======

`CacheSimReport` reads a capture and writes reports as text, Markdown, JSON or HTML. It does not
need Qt. The library behind it is `Analysis/`.

Commands
--------

```
CacheSimReport <capture.csim> [command] [argument] [options]
```

| Command           | Output |
|-------------------|--------|
| `summary`         | Capture totals, the used-bytes histogram, sharing between cores, calls, memory, and the top functions. This is the default. |
| `top`             | Ranked list of functions. |
| `function <name>` | One function: fill statistics, used-bytes histograms, the bytes used in a line, per-call data, source lines and call paths. `<name>` is the full name or a unique part of it. |
| `lines <name>`    | Source of one function with the numbers of each line. |
| `tree`            | Call tree with the fill numbers of each node and its callees. |
| `calls`           | Per-call data density of all functions. |
| `memory`          | Touched memory by owner, and the tracked allocations with the most accesses. |
| `compare <other>` | Changes from this capture (the base) to another capture: totals, functions and memory owners. See "Compare two captures". |
| `export`          | Full reports in files: `--html <file>`, `--json <file>`, `--md <file>`. |
| `resolve`         | Resolves the symbols and stores them in the capture. |

| Option                   | Effect |
|--------------------------|--------|
| `--format text\|md\|json` | Output format. The default is text. |
| `--level memory\|l1`      | Fill level of the utilization numbers. The default is memory. |
| `--sort <key>`           | Order of the function lists: `wasted` (default), `fills`, `util`, `fetched`, `instructions`, `misses`, `prefetch`, `invalidated`. In `compare`, the change of this number gives the order. |
| `--limit <n>`            | Rows in rankings. The default is 25. |
| `--depth <n>`            | Depth of the call tree. The default is 14. |
| `--min-share <percent>`  | Call tree: hides the nodes below this share of the fetched bytes. The default is 0.5. |
| `--min-fills <n>`        | `util` sort: ignores functions with fewer fills. The default is 16. |
| `--call-sort <key>`      | `calls` view: `unused` (default), `calls`, `density`, `lines`. |
| `--min-calls <n>`        | `calls` view: ignores functions with fewer complete calls. The default is 1. |
| `--out <file>`           | Writes the output to a file. |
| `--no-source`            | Does not read source files. |
| `--symbols <dir>`        | Adds a folder with PDB files. You can use the option more than one time. |
| `--symbol-server`        | Also downloads PDB files from the Microsoft symbol server. |
| `--resolve`              | Resolves the symbols again, also when the capture has stored symbols. |
| `--no-write`             | Does not store the resolved symbols in the capture. |

The header of the text reports gives the share of the instructions and memory fills in code with
source lines. If code without source lines has 5 % or more of the instructions or memory fills, a
warning names its modules. For this code the PDB has only public symbols: the line views are empty,
and a function name can be the name of the nearest public symbol before the code. Build the module
with full debug information, or load its full PDB with `--symbols <dir>` and `--resolve`.

Examples:

```
CacheSimReport game.csim
CacheSimReport game.csim top --level l1 --sort util --limit 40
CacheSimReport game.csim function UpdateParticles
CacheSimReport game.csim calls --call-sort density
CacheSimReport game.csim summary --sort invalidated
CacheSimReport game.csim memory --format md --out memory.md
CacheSimReport game.csim export --html game.html --json game.json --md game.md
CacheSimReport before.csim compare after.csim
CacheSimReport before.csim compare after.csim --level l1 --sort invalidated --format json
```

Compare two captures
--------------------

`CacheSimReport <base> compare <current>` shows how the numbers changed from the base capture to
the current capture, for example after a data layout change. It has three parts:

* **Totals**: memory and L1 fills, utilization and wasted bytes, fills that another core ended,
  instructions, and the per-call density.
* **Functions**: the functions of both captures, with the largest change first. `--sort` selects
  the number whose change gives the order, and `--level` selects the fill level.
* **Memory owners**: the owners of the memory view, with the largest change of the touched bytes
  first.

Functions match by name. Memory owners match by kind and name. Thread stacks match by their
simulated core, because thread IDs change from run to run. The status of a row is `both`, `new`
(only in the current capture) or `gone` (only in the base capture). A renamed function is `gone`
and `new`.

A change is the current value minus the base value. A change of a utilization or a density is in
percentage points (`pts`).

The report starts with warnings when the captures are less comparable:

* The captures use different CPU models.
* Only one capture counts each instruction one time. The other capture comes from CacheSim 4423c3e
  or earlier, and its instruction, read and write counts can be two times too high.
* The instruction counts differ by more than 10 %: the captures did different work. Then compare
  ratios, such as the utilization, and the per-call numbers.
* The decoder coverage of a capture is below 99.9 %.
* The captures traced different numbers of threads, or only one has per-call data.

Two captures of the same deterministic program give the same numbers. For a good compare, keep
the model, the input, the captured frame and the thread cores the same.

Symbols
-------

CacheSimReport finds the PDB files with DbgHelp. It looks next to each module, in the folders of
`--symbols`, and in `_NT_SYMBOL_PATH`. `--symbol-server` adds the Microsoft symbol server for
the system DLLs. This needs a network connection.

After the first run, CacheSimReport stores the resolved symbols in the capture. Later runs are
faster, and they work on a computer without the PDB files. The original CacheSimUI also reads
the stored symbols. `--no-write` keeps the capture unchanged.

HTML report
-----------

`export --html <file>` writes one HTML file with all data and scripts in it. It needs no server
and no network. It has these tabs:

| Tab         | Content |
|-------------|---------|
| Overview    | Totals, the used-bytes histogram, the functions with the most wasted bytes, calls, memory, and sharing between cores. |
| Functions   | Sortable table of all functions with a filter. Click a function for its details: histograms, the bytes used in a line, source lines and call paths. |
| Per call    | Per-call data density of all functions, with the distribution of each function. |
| Call tree   | Graph of the call tree. The width shows the selected metric with callees. The color shows the utilization. Click a node to zoom in. |
| Memory      | Touched memory by owner, and the heat map of the touched pages. Click an owner to show only its pages. |
| Definitions | The definitions of all numbers. |

The **Copy summary** button copies a short Markdown summary of the capture, for example to paste
into a bug report or into a chat with an AI agent. The **Theme** button selects a light or a
dark theme.

JSON for scripts and AI agents
------------------------------

`--format json` and `export --json` write JSON with the schema `cachesim-report/1`. All views
have these keys:

* `schema`: always `"cachesim-report/1"`.
* `view`: `summary`, `top`, `function`, `lines`, `tree`, `calls`, `memory`, `compare` or `full`.
* `capture`: an object with the capture information in the `summary` and `full` views. In the
  other views, the path of the capture file. The `compare` view has `base` and `current`
  objects in its place.

The `summary` and `full` views also have `definitions`: a short text for each number.
An AI agent can read the definitions and the data from the same file.

The `full` view (`export --json`) has these keys:

| Key           | Content |
|---------------|---------|
| `capture`     | `file`, `format_version`, `model`, `cache` (sizes and ways of each level), `start_time`, `duration_seconds`, `instructions`, `instructions_counted_once` (false for captures of CacheSim 4423c3e and earlier), `threads`, `decoder` (coverage and unknown instructions), `accesses`, `symbols` (`instructions_with_lines`, `memory_fills_with_lines`, and `without_lines`: the code without source lines for each module). |
| `definitions` | Text for each number. |
| `totals`      | `memory` and `l1` fill objects, `instructions`, `l2_data_misses`, `calls` (complete, partial, paths, max_depth, return_mismatches, tail_calls, density). |
| `functions`   | The functions, sorted by wasted bytes. The top functions also have `histogram_memory`, `histogram_l1`, `byte_use`, `lines` (source lines) and `call_paths`. |
| `tree`        | The call tree: `name`, `instructions`, `self_instructions`, `memory`, `l1` and `children` for each node. |
| `memory`      | `touched_pages`, `touched_bytes`, `shared_touched_bytes`, `regions` (owners) and `allocations`. |

A fill object (`memory` or `l1`) has `fills`, `fetched_bytes`, `used_bytes`, `utilization`,
`wasted_bytes`, `written_bytes`, `unused_prefetches`, `stack_fills`, `invalidated_fills` and
`used_bytes_per_fill`. The totals also have `used_bytes_histogram`: 65 counts for 0 to 64 used
bytes.

A `calls` object of a function has `calls`, `partial_calls`, `instructions_per_call`,
`lines_per_call`, `max_lines_per_call`, `density`, `self_density`, `unused_bytes`,
`unused_bytes_per_call` and `density_per_call`.

The `compare` view has these keys:

| Key               | Content |
|-------------------|---------|
| `base`, `current` | The capture objects of the two captures. |
| `level`, `sort`   | The options that ranked the functions. |
| `warnings`        | Texts about conditions that make the captures less comparable. Empty when there are none. |
| `totals`          | `base`, `current` and `change`. Each side has `instructions`, the `memory` and `l1` fill objects and `calls`. `change` has `instructions`, `memory`, `l1` and `call_density`. |
| `function_counts` | `both`, `new` and `gone`. |
| `functions`       | `rank`, `name`, `module`, `file`, `line`, `status`, `base`, `current` and `change` of each function. A side is `null` when the capture does not have the function. `change` has `instructions`, `memory`, `l1`, `calls`, `call_density` and `lines_per_call`. |
| `memory`          | When both captures have a memory view: `base_touched_bytes`, `current_touched_bytes`, `touched_bytes_change`, and `regions` with `name`, `kind`, `status`, `base`, `current` and `change`. |

A change of a fill object has `fills`, `fetched_bytes`, `used_bytes`, `wasted_bytes`,
`utilization`, `invalidated_fills` and `unused_prefetches`. A change of a ratio is `null` when a
side has no data.

Changes to `cachesim-report/1` only add keys. A change that removes or renames a key needs a new
schema name.

The [agent guide](../.claude/skills/cachesim/SKILL.md) tells an AI agent the full workflow: how to
check a capture, which commands answer which questions, how to find the cause of a number, how to
compare two captures, and how to report the result. Claude Code loads it as the `cachesim` skill.

A prompt for an AI agent can be as short as this:

```
Run `CacheSimReport game.csim export --json game.json`. Read game.json. Find the three functions
that waste the most memory bandwidth, explain the data layout problem of each, and propose a
layout change. Use the definitions in the file.
```

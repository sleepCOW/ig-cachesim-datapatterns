Counter tools
=============

Tools to verify CacheSim findings on a real CPU: do the memory accesses of a captured range cause stalls in the
pipeline? Read [Verify findings on the real CPU](../../Docs/Counters.md) for the rule and the method.

| Folder or file | Content | Status |
|----------------|---------|--------|
| [`AMD/`](AMD/README.md) | AMD Zen under Windows with AMD uProf: the pause and resume shim, the run script, the analysis scripts | Done. Validated on Zen 3. |
| [`Intel/`](Intel/README.md) | Intel Core under Windows with Intel VTune: the ITT task shim, the run script, the analysis scripts | Done. Validated on Raptor Lake. |
| `CounterSession.h` | The counter session for C++ programs without the Unreal hooks. One header. | Done. The VTune part is validated. The uProf part is not tested yet. |
| `counters_common.py` | Shared functions of the vendor scripts | Done. |
| Windows PMC trace (ETW) | Exact counts of each execution for any x64 CPU, with administrator rights | To be done. No folder yet. |
| `counters_frames.py` | Time and core cycles of each execution, from a counter session file (`*.counters.csv`) | Done. Any CPU. |
| `cachesim_parts.py` | Function-to-part map from a CacheSim call tree, for the part split of the measured samples | Done. Any CPU. |

The vendor tools are not in the repository. Each vendor page tells what to install and where to get it.

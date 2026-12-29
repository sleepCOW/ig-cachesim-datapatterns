# Starts a program under Intel VTune Profiler, one time for each event preset, and writes the reports for vtune_scope.py.
#
# The program must mark the range with a counter session that uses CacheSimVTune.dll: the Unreal hooks with
# -CacheSimCounters=<N> -CacheSimCountersVTune=<path of CacheSimVTune.dll>, or Tools/Counters/CounterSession.h.
# The collection starts paused, and the counter session starts and stops it.
#
# In -ProgramArgs, "{out}" is the folder of the run, <OutDir>\<preset>_run<n>. Give it to the program as the folder of the
# counters file.
#
# The hardware presets need an administrator shell. The preset "time" does not. An agent that has no administrator
# rights gives this command to the user, who runs it. The analysis (vtune_scope.py) needs no administrator rights.
#
# Example:
#   .\run_vtune.ps1 -OutDir D:\Counters -Preset ipc,core,stall,memory,fills,latency -Runs 2 -Program D:\Build\Game.exe `
#       -ProgramArgs "-CacheSimCounters=3000", "-CacheSimCountersVTune=D:\CacheSim\build\bin\Release\CacheSimVTune.dll", "-CacheSimOut={out}"
#
# See README.md in this folder for the presets, the tools and the limits.
param(
    [Parameter(Mandatory = $true)][string]$OutDir,
    [Parameter(Mandatory = $true)][string]$Program,
    [string[]]$ProgramArgs = @(),
    [ValidateSet("time", "ipc", "core", "stall", "memory", "fills", "front", "latency", "custom")][string[]]$Preset = @("core"),
    # Only with -Preset custom: a VTune event list, for example "CPU_CLK_UNHALTED.THREAD:sa=2000003,L1D.REPLACEMENT:sa=20011".
    [string]$Events = "",
    # Number of runs of each preset.
    [ValidateRange(1, 20)][int]$Runs = 1,
    # A folder with the PDB files, when they are not next to the modules.
    [string]$SymbolDir = "",
    [string]$VTuneDir = "C:\Program Files (x86)\Intel\oneAPI\vtune\latest"
)

$ErrorActionPreference = "Stop"
$Cli = Join-Path $VTuneDir "bin64\vtune.exe"
if (-not (Test-Path $Cli)) {
    throw "vtune.exe is not in $VTuneDir\bin64. Install Intel VTune Profiler (https://www.intel.com/content/www/us/en/developer/tools/oneapi/vtune-profiler.html) or give -VTuneDir."
}
if (-not (Test-Path $Program)) {
    throw "$Program does not exist."
}
$Program = (Resolve-Path $Program).Path
$OutDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutDir)

$Identity = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
$IsAdministrator = $Identity.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $IsAdministrator -and ($Preset | Where-Object { $_ -ne "time" })) {
    throw "VTune needs administrator rights for the hardware events. Run this command in an administrator PowerShell. Only -Preset time works without them."
}
if ($env:PROCESSOR_IDENTIFIER -notmatch "GenuineIntel") {
    throw "This is not an Intel CPU ($env:PROCESSOR_IDENTIFIER). See Docs/Counters.md for the other vendors."
}

# The events exist on Golden Cove and Raptor Cove, the performance cores of the 12th to 14th generation Core CPUs.
# Each preset fits in the counters of one core, so VTune does not multiplex the events. The sampling intervals ("sa")
# are not round numbers, because a loop can keep step with a round number. They give about 15 samples or less for each
# millisecond of a range that misses often: more samples make the range slower.
$Cycles = "CPU_CLK_UNHALTED.THREAD:sa=2000003,INST_RETIRED.ANY:sa=2000003"
$Presets = @{
    # Cycles and instructions only: the lowest overhead.
    "ipc"     = $Cycles
    # Issue slots by cause: back end, memory part of the back end, front end, bad speculation.
    "core"    = "$Cycles,TOPDOWN.SLOTS_P:sa=10000003,TOPDOWN.BACKEND_BOUND_SLOTS:sa=5000011,TOPDOWN.MEMORY_BOUND_SLOTS:sa=5000011,IDQ_BUBBLES.CORE:sa=1000003,TOPDOWN.BAD_SPEC_SLOTS:sa=1000003"
    # Execution stalls while a demand load misses the L1, the L2 or the L3, and stalls on a full store buffer.
    "stall"   = "$Cycles,MEMORY_ACTIVITY.STALLS_L1D_MISS:sa=2000003,MEMORY_ACTIVITY.STALLS_L2_MISS:sa=2000003,MEMORY_ACTIVITY.STALLS_L3_MISS:sa=2000003,EXE_ACTIVITY.BOUND_ON_STORES:sa=1000003"
    # Retired loads by source. Precise: each sample has the exact address of the load.
    "memory"  = "$Cycles,MEM_LOAD_RETIRED.FB_HIT:sa=50021,MEM_LOAD_RETIRED.L2_HIT:sa=20011,MEM_LOAD_RETIRED.L3_HIT:sa=20011,MEM_LOAD_RETIRED.L3_MISS:sa=10007"
    # Lines, not loads: L1D fills, all L2 misses, data reads that leave the L2 (with prefetches), demand data reads that leave the L2.
    "fills"   = "$Cycles,L1D.REPLACEMENT:sa=100003,L2_RQSTS.MISS:sa=100003,OFFCORE_REQUESTS.DATA_RD:sa=100003,OFFCORE_REQUESTS.DEMAND_DATA_RD:sa=50021"
    # Front end: stalls on instruction cache misses, retired branches and branch mispredictions.
    "front"   = "$Cycles,ICACHE_DATA.STALLS:sa=100003,ICACHE_TAG.STALLS:sa=100003,BR_MISP_RETIRED.ALL_BRANCHES:sa=20011,BR_INST_RETIRED.ALL_BRANCHES:sa=400009"
    # Miss latency: the sum over the cycles of the L1D load misses in flight, the completed load misses, the cycles with
    # full fill buffers, and the page walks of loads. PENDING / L1_MISS_ANY is the mean latency of a miss. The precise latency
    # events (MEM_TRANS_RETIRED.LOAD_LATENCY_GT_*) give no samples under a hypervisor.
    "latency" = "$Cycles,L1D_PEND_MISS.PENDING:sa=2000003,MEM_LOAD_COMPLETED.L1_MISS_ANY:sa=100003,L1D_PEND_MISS.FB_FULL:sa=200003,DTLB_LOAD_MISSES.WALK_ACTIVE:sa=200003"
}
if (($Preset -contains "custom") -and -not $Events) {
    throw "No events. Give -Events with -Preset custom."
}
$Presets["custom"] = $Events

function Invoke-VTune([string[]]$Arguments, [string]$Log) {
    # VTune writes progress to stderr. Windows PowerShell makes an error record of each stderr line.
    $ErrorActionPreference = "Continue"
    & $Cli @Arguments 2>&1 | ForEach-Object { "$_" } | Set-Content -Encoding utf8 $Log
    if ($LASTEXITCODE -ne 0) {
        throw "vtune failed (exit code $LASTEXITCODE). See $Log."
    }
}

foreach ($Name in $Preset) {
    for ($Run = 1; $Run -le $Runs; ++$Run) {
        $RunDir = Join-Path $OutDir "${Name}_run$Run"
        if (Test-Path $RunDir) {
            throw "$RunDir exists. Give a new -OutDir."
        }
        New-Item -ItemType Directory -Force $RunDir | Out-Null
        $Result = Join-Path $RunDir "vtune"

        if ($Name -eq "time") {
            $Collect = @("-collect", "hotspots", "-knob", "sampling-mode=sw")
        }
        else {
            $Collect = @("-collect-with", "runsa", "-knob", "event-config=$($Presets[$Name])", "-knob", "enable-user-tasks=true")
        }
        # The default finalization ("fast") drops samples, so the counts need "full".
        $Collect += @("-start-paused", "-finalization-mode=full", "-data-limit=0", "-no-summary", "-return-app-exitcode", "-result-dir", $Result)
        if ($SymbolDir) {
            $Collect += @("-search-dir", $SymbolDir)
        }
        $Collect += @("--", $Program) + ($ProgramArgs | ForEach-Object { $_.Replace("{out}", $RunDir) })
        "`"$Cli`" $($Collect -join ' ')" | Set-Content -Encoding utf8 (Join-Path $RunDir "command_line.txt")
        Invoke-VTune $Collect (Join-Path $RunDir "vtune_collect.log")

        $ReportName = if ($Name -eq "time") { "hotspots" } else { "hw-events" }
        Invoke-VTune @("-report", $ReportName, "-result-dir", $Result, "-group-by", "thread-id,task,function",
            # CacheSimReport gives the code of an inlined function to the function that contains it.
            "-inline-mode", "off", "-format", "csv", "-csv-delimiter", "tab",
            "-report-output", (Join-Path $RunDir "events.csv")) (Join-Path $RunDir "vtune_report.log")

        $Counters = Get-ChildItem $RunDir -Filter *.counters.csv | Select-Object -First 1
        if ($Counters) {
            "Run: $RunDir"
        }
        else {
            Write-Warning "No *.counters.csv in $RunDir. Give the program {out} as the folder of the counters file."
        }
    }
}
"Next: python -I vtune_scope.py <folder of a run> --json <out.json>"

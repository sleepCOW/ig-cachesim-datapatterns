# Starts a program under AMD uProf with one event preset and translates the session for uprof_scope.py.
#
# The program must resume and pause the collection at the ends of the range. In an Unreal game, the game code
# starts a counter session (Docs/Unreal.md), and the hooks resume and pause uProf when the command line has
# -CacheSimCounters=<N> -CacheSimCountersUProf=<path of CacheSimUProf.dll>. Give these options in -ProgramArgs.
# The collection starts paused, so only the range gives samples.
#
# Example:
#   .\run_uprof.ps1 -OutDir D:\Counters\core_run1 -Preset core -Program D:\Build\Game.exe `
#       -ProgramArgs @("-CacheSimCounters=3000", "-CacheSimCountersUProf=D:\CacheSim\build\bin\Release\CacheSimUProf.dll", "-CacheSimOut=D:\Counters\core_run1")
#
# See README.md in this folder for the presets, the tools and the limits.
param(
    [Parameter(Mandatory = $true)][string]$OutDir,
    [Parameter(Mandatory = $true)][string]$Program,
    [string[]]$ProgramArgs = @(),
    [ValidateSet("ipc", "core", "memory", "stall", "front", "ibs", "custom")][string]$Preset = "core",
    # Only with -Preset custom: AMDuProfCLI event options, for example @("-e", "event=pmcx076,user=1,os=0,interval=500000").
    [string[]]$Events = @(),
    # Call stacks for the part split. They make the range much slower: do not use the totals of such a run.
    [switch]$CallStacks,
    [string]$UProfDir = "C:\Program Files\AMD\AMDuProf"
)

$ErrorActionPreference = "Stop"
$Cli = Join-Path $UProfDir "bin\AMDuProfCLI.exe"
if (-not (Test-Path $Cli)) {
    throw "AMDuProfCLI.exe is not in $UProfDir\bin. Install AMD uProf (https://www.amd.com/en/developer/uprof.html) or give -UProfDir."
}

# The presets use the event codes and unit masks of AMD Family 19h (Zen 3). Other families can have other unit masks.
$Info = & $Cli info --system 2>&1 | Out-String
$Family = if ($Info -match "Family\s*:\s*(0x[0-9a-fA-F]+)") { $Matches[1] } else { "?" }
$Model = if ($Info -match "Model\s*:\s*(0x[0-9a-fA-F]+)") { $Matches[1] } else { "?" }
if ($Info -match "Hypervisor Enabled\s*:\s*Yes") {
    Write-Warning "A hypervisor runs (for example VBS or Hyper-V). IBS does not work, and the PMC events can be wrong."
}
$ModelValue = if ($Model -ne "?") { [Convert]::ToInt32($Model.Substring(2), 16) } else { -1 }
if ($Preset -ne "custom" -and ($Family -ne "0x19" -or $ModelValue -lt 0x20 -or $ModelValue -gt 0x2F)) {
    Write-Warning "CPU family $Family model $Model. The presets are validated on family 0x19 model 0x20 to 0x2F (Zen 3). Check the events in $UProfDir\bin\Data\Events (README.md, 'Other AMD families')."
}

$Presets = @{
    # Cycles and instructions only: the lowest overhead.
    "ipc"    = @("-e", "event=pmcx076,user=1,os=0,interval=1000000", "-e", "event=pmcx0c0,user=1,os=0,interval=1000000")
    # Cycles, instructions, dispatch stalls (resources, tokens), op queue empty, L2 misses of data requests.
    "core"   = @("-e", "event=pmcx076,user=1,os=0,interval=500000", "-e", "event=pmcx0c0,user=1,os=0,interval=500000",
                 "-e", "event=pmcx0ae,umask=0xf7,user=1,os=0,interval=250000", "-e", "event=pmcx0af,umask=0x2f,user=1,os=0,interval=250000",
                 "-e", "event=pmcx0a9,user=1,os=0,interval=100000", "-e", "event=pmcx064,umask=0x08,user=1,os=0,interval=25000")
    # Demand fills of the L1 data cache by source (L2, L3 of the CCX, other CCX, DRAM), all fills, cycles.
    "memory" = @("-e", "event=pmcx043,umask=0x01,user=1,os=0,interval=25000", "-e", "event=pmcx043,umask=0x02,user=1,os=0,interval=25000",
                 "-e", "event=pmcx043,umask=0x04,user=1,os=0,interval=25000", "-e", "event=pmcx043,umask=0x08,user=1,os=0,interval=25000",
                 "-e", "event=pmcx044,umask=0x5f,user=1,os=0,interval=25000", "-e", "event=pmcx076,user=1,os=0,interval=1000000")
    # Stall causes: load queue, store queue, integer registers, retire queue, integer schedulers, and cycles.
    "stall"  = @("-e", "event=pmcx0ae,umask=0x02,user=1,os=0,interval=100000", "-e", "event=pmcx0ae,umask=0x04,user=1,os=0,interval=100000",
                 "-e", "event=pmcx0ae,umask=0x01,user=1,os=0,interval=100000", "-e", "event=pmcx0af,umask=0x20,user=1,os=0,interval=100000",
                 "-e", "event=pmcx0af,umask=0x0f,user=1,os=0,interval=100000", "-e", "event=pmcx076,user=1,os=0,interval=1000000")
    # Front end: instruction cache misses, op cache misses, branch mispredictions, branches, ITLB walks, cycles.
    "front"  = @("-e", "event=pmcx18e,umask=0x18,user=1,os=0,interval=25000", "-e", "event=pmcx28f,umask=0x04,user=1,os=0,interval=25000",
                 "-e", "event=pmcx0c3,user=1,os=0,interval=25000", "-e", "event=pmcx0c2,user=1,os=0,interval=250000",
                 "-e", "event=pmcx085,umask=0x07,user=1,os=0,interval=25000", "-e", "event=pmcx076,user=1,os=0,interval=1000000")
    # IBS op samples: one sample for each 100,000 dispatched ops.
    "ibs"    = @("-e", "event=ibs-op,interval=100000,ibsop-count-control=1")
}
$EventArgs = if ($Preset -eq "custom") { $Events } else { $Presets[$Preset] }
if ($EventArgs.Count -eq 0) {
    throw "No events. Give -Events with -Preset custom."
}
if ($CallStacks) {
    $EventArgs += @("--call-graph", "1:392:user:fpo")
}

$SessionRoot = Join-Path $OutDir "uprof"
New-Item -ItemType Directory -Force $SessionRoot | Out-Null
$CollectArgs = @("collect", "--start-paused") + $EventArgs + @("-o", $SessionRoot, $Program) + $ProgramArgs
"`"$Cli`" $($CollectArgs -join ' ')" | Set-Content -Encoding utf8 (Join-Path $OutDir "command_line.txt")
& $Cli @CollectArgs *> (Join-Path $OutDir "uprof_collect.log")
if ($LASTEXITCODE -ne 0) {
    throw "AMDuProfCLI collect failed (exit code $LASTEXITCODE). See $OutDir\uprof_collect.log."
}

$Session = Get-ChildItem $SessionRoot -Directory | Sort-Object LastWriteTime | Select-Object -Last 1
& $Cli report -i $Session.FullName --report-output (Join-Path $Session.FullName "report.csv") --cutoff 200 *> (Join-Path $OutDir "uprof_report.log")
if ($LASTEXITCODE -ne 0) {
    throw "AMDuProfCLI report failed (exit code $LASTEXITCODE). See $OutDir\uprof_report.log."
}
"Session: $($Session.FullName)"
"Next: python -I uprof_scope.py `"$($Session.FullName)`" <counters.csv of this run> --json <out.json>"

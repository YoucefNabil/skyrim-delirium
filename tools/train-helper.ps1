# Automated Skyrim Delirium balance helper trainer:
#   - Trains on flat + rough/slopes + stairs + ice with terrain lookahead probes (OBS=61)
#   - Automatically anneals LR/sigma on stagnation and stops cleanly on plateau
#   - Validates the best checkpoint on 320 brand-new unseen holdout scenes & 40 unseen worlds
#   - Auto-deploys skyrim_balance.helper + delirium_physics.dll + SkyrimDeliriumCore.dll when holdout beats baseline
#
# Examples:
#   .\tools\train-helper.ps1                  # resume or start v3, train until plateau, auto-deploy
#   .\tools\train-helper.ps1 -Fresh           # wipe v3 checkpoints and start fresh
#   .\tools\train-helper.ps1 -Hours 3.0       # raise wall-clock safety cap (default 2.0 h)
#   .\tools\train-helper.ps1 -NoDeploy        # train & validate without copying to MO2 mod folders
param(
	[string]$Prefix = 'v3',
	[int]$Threads = 12,
	[int]$Pairs = 48,
	[int]$Scenes = 32,
	[int]$Patience = 60,
	[int]$Drops = 2,
	[double]$Hours = 2.0,
	[double]$MinDelta = 0.015,
	[switch]$Fresh,
	[switch]$NoBuild,
	[switch]$NoDeploy,
	[string[]]$ModFolders = @(
		'G:\Nordic Souls\mods\Skyrim Delirium',
		'G:\Nordic Souls\mods\Skyrim Delirium - GTA IV-style physical hit reactions 2'
	)
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$pathsFile = Join-Path $root 'paths.local.json'
$local = if (Test-Path $pathsFile) { Get-Content $pathsFile -Raw | ConvertFrom-Json } else { $null }
$delirium = if ($local -and $local.delirium) { $local.delirium } else { 'G:\_CLAUDE\gta iv\delirium-physics' }

$trainDir = Join-Path $root 'local\train'
New-Item -ItemType Directory -Force -Path $trainDir | Out-Null
$outPrefix = Join-Path $trainDir $Prefix
$logFile = "$outPrefix.log"

if ($Fresh) {
	foreach ($ext in '.helper', '.best.helper', '.state', '.report.csv', '.helper.live', '.holdout.txt', '.log') {
		$f = "$outPrefix$ext"
		if (Test-Path $f) { Remove-Item $f -Force }
	}
	Write-Host "Cleared previous checkpoints for prefix '$Prefix'"
}

if (-not $NoBuild) {
	Write-Host 'Building delirium_physics.dll (release)...'
	Push-Location $delirium
	cargo build --release -p delirium-sdk
	if ($LASTEXITCODE -ne 0) { Pop-Location; throw 'delirium-sdk build failed' }
	Pop-Location

	Write-Host 'Building train.exe (release)...'
	Push-Location (Join-Path $root 'fit-test')
	cargo build --release --example train
	if ($LASTEXITCODE -ne 0) { Pop-Location; throw 'train build failed' }
	Pop-Location
}

$env:THREADS = "$Threads"
$env:PAIRS = "$Pairs"
$env:SCENES = "$Scenes"
$env:PATIENCE = "$Patience"
$env:DROPS = "$Drops"
$env:HOURS = "$Hours"
$env:MIN_DELTA = "$MinDelta"

$trainExe = Join-Path $root 'fit-test\target\release\examples\train.exe'
$charJson = Join-Path $root 'plugin\data\skyrim_character.json'
$rigTxt = Join-Path $root 'plugin\data\skyrim_character_rig.txt'
$tracksDir = Join-Path $root 'local\tracks'

Write-Host "Starting automated plateau training -> $outPrefix (log: $logFile)"
& $trainExe $charJson $rigTxt $tracksDir $outPrefix 2>&1 | Tee-Object -FilePath $logFile -Append
$trainCode = $LASTEXITCODE

if ($trainCode -eq 2) {
	Write-Warning 'Training finished, but unseen holdout did NOT beat baseline. Skipping auto-deploy.'
	exit 2
}
if ($trainCode -ne 0) {
	throw "train.exe exited with code $trainCode"
}

$best = "$outPrefix.best.helper"
if (-not (Test-Path $best)) {
	$best = "$outPrefix.helper"
}
if (-not (Test-Path $best)) {
	throw "No trained helper file found at $best"
}

$repoHelper = Join-Path $root 'plugin\data\skyrim_balance.helper'
Copy-Item $best $repoHelper -Force
Write-Host "Copied winning helper -> $repoHelper"

if (-not $NoDeploy) {
	foreach ($mod in $ModFolders) {
		if (-not (Test-Path $mod)) { continue }
		$dstHelper = Join-Path $mod 'SKSE\Plugins\SkyrimDelirium\skyrim_balance.helper'
		Copy-Item $best $dstHelper -Force
		& (Join-Path $PSScriptRoot 'hotreload.ps1') -NoBuild -Mod $mod
		if ($LASTEXITCODE -ne 0) { throw "hotreload.ps1 failed for $mod" }
	}
	Write-Host 'Deployed skyrim_balance.helper + delirium_physics.dll + SkyrimDeliriumCore.dll.'
}

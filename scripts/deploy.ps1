# Stages the layer, its manifest and an OpenRemix runtime under _work/dist,
# and installs the Lua bridge as an unpacked mod in the BeamNG user folder.
#   scripts/deploy.ps1 [-Runtime] [-RuntimeDir <openremix folder>] [-RemixDll <newer remix.dll>]
# -Runtime repackages the current OpenRemix build (scripts/package_runtime.py)
# and replaces _work/dist/openremix with it.
param(
  [switch]$Runtime,
  [string]$RuntimeDir = "",
  [string]$RemixDll = "",
  [string]$UserDir = "$env:LOCALAPPDATA\BeamNG\BeamNG.drive\current"
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root '_work\dist'
New-Item -ItemType Directory -Force $dist | Out-Null
Copy-Item (Join-Path $root '_work\build\VkLayer_beampt.dll') $dist -Force
Copy-Item (Join-Path $root '_work\build\VkLayer_beampt.pdb') $dist -Force -ErrorAction SilentlyContinue
Copy-Item (Join-Path $root 'VkLayer_beampt.json') $dist -Force
$runtimeTarget = Join-Path $dist 'openremix'
if ($Runtime -or -not (Test-Path (Join-Path $runtimeTarget 'remix.dll'))) {
  if (-not $RuntimeDir) {
    $RuntimeDir = Join-Path $root '_work\runtime'
    if (Test-Path $RuntimeDir) { Remove-Item $RuntimeDir -Recurse -Force }
    python (Join-Path $PSScriptRoot 'package_runtime.py') --output $RuntimeDir
    if ($LASTEXITCODE -ne 0) { throw "packaging the OpenRemix runtime failed" }
  }
  if (-not (Test-Path (Join-Path $RuntimeDir 'remix.dll'))) { throw "no remix.dll in $RuntimeDir" }
  if (Test-Path $runtimeTarget) { Remove-Item $runtimeTarget -Recurse -Force }
  Write-Host "copying the OpenRemix runtime from $RuntimeDir"
  robocopy $RuntimeDir $runtimeTarget /E /NFL /NDL /NJH /NJS /XF *.log | Out-Null
}
if ($RemixDll) {
  Copy-Item $RemixDll (Join-Path $runtimeTarget 'remix.dll') -Force
  Write-Host "remix.dll replaced by $RemixDll"
}
# BeamPT's default OpenRemix settings, installed on a first run (remix_host.cpp).
$defaults = Join-Path $dist 'openremix-defaults'
if (Test-Path $defaults) { Remove-Item $defaults -Recurse -Force }
Copy-Item (Join-Path $root 'config\openremix') $defaults -Recurse -Force
$mod = Join-Path $UserDir 'mods\unpacked\beampt'
New-Item -ItemType Directory -Force $mod | Out-Null
Copy-Item (Join-Path $root 'mod\beampt\*') $mod -Recurse -Force
Write-Host "layer: $dist"
Write-Host "lua bridge mod: $mod"

exit 0

# Starts BeamNG.drive on its Vulkan renderer with the BeamPT layer enabled.
#   scripts/launch.ps1 [-KeepGameDraws] [-Validation] [extra game args]
param(
  [switch]$KeepGameDraws,
  [switch]$Validation,
  [string]$Game = "C:\Program Files (x86)\Steam\steamapps\common\BeamNG.drive",
  [Parameter(ValueFromRemainingArguments = $true)] [string[]]$GameArgs
)
$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root '_work\dist'
if (-not (Test-Path (Join-Path $dist 'VkLayer_beampt.dll'))) { throw "run scripts/deploy.ps1 first" }
$env:VK_ADD_LAYER_PATH = $dist
$layers = 'VK_LAYER_BEAMPT_openremix'
if ($Validation) { $layers = "VK_LAYER_KHRONOS_validation:$layers" }
$env:VK_INSTANCE_LAYERS = $layers
$env:VK_LOADER_LAYERS_ENABLE = ($layers -replace ':', ',')
$env:BEAMPT_GAME_DRAWS = if ($KeepGameDraws) { '1' } else { '0' }
$exe = Join-Path $Game 'Bin64\BeamNG.drive.x64.exe'
# No empty entries: BeamNG exits at once on an empty argument.
$gameArgList = @('-gfx', 'vk') + @($GameArgs | Where-Object { $_ })
Write-Host "$exe $($gameArgList -join ' ')"
Start-Process -FilePath $exe -ArgumentList $gameArgList -WorkingDirectory $Game
Write-Host "log: $(Join-Path $dist 'beampt.log')"

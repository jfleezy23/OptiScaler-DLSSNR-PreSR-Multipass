param([string]$OutputDirectory = (Join-Path $PSScriptRoot 'build'), [string]$BaselineRevision)
$ErrorActionPreference = 'Stop'
$nrRepo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null

function Read-Production([string]$Path) {
    if ($BaselineRevision) {
        $text = (& git -C $nrRepo show "${BaselineRevision}:$Path") -join "`n"
        if ($LASTEXITCODE) { throw "Cannot read baseline: $Path" }
        return $text
    }
    Get-Content -Raw -LiteralPath (Join-Path $nrRepo $Path)
}
function Get-Method([string]$Text, [string]$Signature) {
    $start = $Text.IndexOf($Signature)
    if ($start -lt 0) { throw "Missing production method: $Signature" }
    $body = $Text.IndexOf('{', $start)
    $depth = 1
    $end = $body + 1
    while ($depth -gt 0 -and $end -lt $Text.Length) {
        if ($Text[$end] -eq '{') { ++$depth }
        if ($Text[$end] -eq '}') { --$depth }
        ++$end
    }
    if ($body -lt 0 -or $depth -ne 0) { throw 'Unbalanced production method.' }
    $Text.Substring($start, $end - $start)
}
$modelsPath = 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Models.cpp'
$runPath = 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Run.cpp'
$statusPath = 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Status.cpp'
$resourcesPath = 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Resources.cpp'
$menuPath = 'OptiScaler/dlssnr/DlssNr_Menu.cpp'
$models = Read-Production $modelsPath
$run = Read-Production $runPath
$status = Read-Production $statusPath
$resources = Read-Production $resourcesPath
$menu = Read-Production $menuPath
$methods = (Get-Method $models 'bool DlssNr_Dx12::State::PrepareRunModels(') + "`n" +
    (Get-Method $models 'auto DlssNr_Dx12::State::TuningMatchesFeature(') + "`n" +
    (Get-Method $status 'auto DlssNr_Dx12::State::RetryAfterFailure()') + "`n" +
    (Get-Method $resources 'auto DlssNr_Dx12::State::ReleaseSurfacesIfFormatChanged(') + "`n" +
    (Get-Method $resources 'auto DlssNr_Dx12::State::ReleaseResources()') + "`n" +
    (Get-Method $status 'auto DlssNr_Dx12::State::Publish()')
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'production-methods.inc'), $methods)

# Execute the exact production Run admission and PrepareRunModels early-return gates.
# GPU/capture/guide setup between them and encoding/evaluation after them are not executed.
$entry = $run.IndexOf('if (evaluatedModel)')
$entryEnd = $run.IndexOf('ID3D12Resource* target = output;', $entry)
$call = $run.IndexOf('if (!PrepareRunModels(')
$callEnd = $run.IndexOf('// The parameter adapter', $call)
if ($entry -lt 0 -or $entryEnd -lt 0 -or $call -lt 0 -or $callEnd -lt 0) {
    throw 'Missing production Run admission/preparation gates.'
}
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'run-admission.inc'), $run.Substring($entry, $entryEnd-$entry))
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'run-preparation.inc'), $run.Substring($call, $callEnd-$call))
$resolve = $run.IndexOf('else if (!spatial && workScale > 1.0f && nr.superDown')
$resolveEnd = $run.IndexOf('bool enlargementReady', $resolve)
if ($resolve -lt 0 -or $resolveEnd -lt 0) { throw 'Missing production optional downsample/resolve selection.' }
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'run-optional-resolve.inc'), $run.Substring($resolve, $resolveEnd-$resolve))
# Execute the actual running-status interval between existing tooltip and timing blocks.
# It is empty on the pre-fix revision; do not manufacture a Retry button for the negative control.
$menuStart = $menu.IndexOf('"runs.\nCompare FPS to check the effect on game performance.");')
if ($menuStart -lt 0) { throw 'Missing running-status tooltip anchor.' }
$menuStart = $menu.IndexOf(';', $menuStart) + 1
$menuEnd = $menu.IndexOf('if (ms.has_value())', $menuStart)
if ($menuEnd -lt 0) { throw 'Missing running-status timing anchor.' }
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'menu-running-fallback.inc'), $menu.Substring($menuStart, $menuEnd-$menuStart))
$manifest = @($modelsPath, $runPath, $statusPath, $resourcesPath, $menuPath | ForEach-Object {
    $text = Read-Production $_
    $bytes = [Text.Encoding]::UTF8.GetBytes($text)
    [pscustomobject]@{ path = $_; revision = $(if ($BaselineRevision) { $BaselineRevision } else { 'working-tree' }); extractedTextSHA256 = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)) }
})
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'source-manifest.json'), ($manifest | ConvertTo-Json -Depth 4))

$nrVs = & "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$nrVs) { throw 'Visual Studio C++ tools required.' }
$nrBuild = @"
@echo off
call "$nrVs/Common7/Tools/VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
if errorlevel 1 exit /b 1
cl /nologo /std:c++20 /EHsc /W4 /WX /I"$OutputDirectory" /Fo"$OutputDirectory/AllocationTests.obj" /Fe"$OutputDirectory/AllocationTests.exe" "$PSScriptRoot/AllocationTests.cpp"
"@
[IO.File]::WriteAllText((Join-Path $OutputDirectory 'build.cmd'), $nrBuild)
& (Join-Path $OutputDirectory 'build.cmd') | Tee-Object -FilePath (Join-Path $OutputDirectory 'build.log')
if ($LASTEXITCODE) { throw 'Working Scale allocation fixture did not compile.' }
& (Join-Path $OutputDirectory 'AllocationTests.exe') | Tee-Object -FilePath (Join-Path $OutputDirectory 'results.log')
exit $LASTEXITCODE

param(
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [string]$ProductionRoot = (Join-Path $PSScriptRoot '../..')
)
$ErrorActionPreference = 'Stop'
$production = (Resolve-Path -LiteralPath $ProductionRoot).Path
$build = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -Path $build -ItemType Directory -Force | Out-Null
$nr = Join-Path $production 'OptiScaler/shaders/dlssnr'
function Copy-ProductionMethod([string]$Source, [string]$Signature, [string]$Output, [bool]$Optional = $false) {
    $text = Get-Content -Raw -LiteralPath (Join-Path $nr $Source)
    $start = $text.IndexOf($Signature, [StringComparison]::Ordinal)
    if ($start -lt 0) {
        if (!$Optional) { throw "Missing production signature: $Signature" }
        [IO.File]::WriteAllText((Join-Path $build $Output), '')
        return
    }
    $end = $text.IndexOf('{', $start) + 1
    $depth = 1
    while ($depth -ne 0 -and $end -lt $text.Length) {
        if ($text[$end] -eq '{') { ++$depth }
        if ($text[$end] -eq '}') { --$depth }
        ++$end
    }
    if ($depth -ne 0) { throw "Unbalanced production method: $Signature" }
    [IO.File]::WriteAllText((Join-Path $build $Output), $text.Substring($start, $end - $start))
}
Copy-ProductionMethod 'DlssNr_Dx12.cpp' 'bool DlssNr_Dx12::ProcessSeam(' 'seam-under-test.inc'
Copy-ProductionMethod 'DlssNr_Dx12_Resources.cpp' 'void DlssNr_Dx12::State::MaintainInactiveResources(' 'idle-under-test.inc' $true
Copy-ProductionMethod 'DlssNr_Dx12_Resources.cpp' 'void DlssNr_Dx12::State::RetireModelResources(' 'retire-under-test.inc' $true
Copy-ProductionMethod 'DlssNr_Dx12_Resources.cpp' 'auto DlssNr_Dx12::State::ParkNrResource(' 'park-under-test.inc'
$vs = 'C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools'
Import-Module "$vs/Common7/Tools/Microsoft.VisualStudio.DevShell.dll"
Enter-VsDevShell -VsInstallPath $vs -SkipAutomaticLocation -DevCmdArguments '-arch=x64 -host_arch=x64 -vcvars_ver=14.44.35207 -winsdk=10.0.26100.0' | Out-Null
if ($env:VCToolsVersion -ne '14.44.35207' -or $env:WindowsSDKVersion.TrimEnd('\') -ne '10.0.26100.0') {
    throw 'Unexpected compiler or SDK version.'
}
$trackerBoundary = Join-Path $PSScriptRoot '../nr_cpu_submission_audit'
$trackerSource = Join-Path $production 'OptiScaler/dlssnr'
& cl.exe /nologo /std:c++20 /EHsc /W4 /WX "/I$build" "/I$trackerSource" "/I$trackerBoundary" `
    "$PSScriptRoot/IdleReclaimTests.cpp" "$trackerSource/DlssNr_GpuLifetime.cpp" "/Fo:$build/" "/Fe:$build/IdleReclaimTests.exe" ole32.lib |
    Tee-Object -FilePath "$build/build.log"
if ($LASTEXITCODE) { throw 'Fixture compilation failed.' }
& "$build/IdleReclaimTests.exe" | Tee-Object -FilePath "$build/results.log"
exit $LASTEXITCODE

param(
    [Parameter(Mandatory=$true)][string]$OutputDirectory,
    [string]$BaselineRevision
)
$ErrorActionPreference = 'Stop'
$nrRepo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$OutputDirectory = (Resolve-Path -LiteralPath $OutputDirectory).Path
function Read-Production([string]$Path) {
    if ($BaselineRevision) {
        $text = (& git -C $nrRepo show "${BaselineRevision}:$Path") -join "`n"
        if ($LASTEXITCODE) { throw "Cannot read baseline $Path" }
        return $text
    }
    Get-Content -Raw -LiteralPath (Join-Path $nrRepo $Path)
}
function Extract([string]$Text, [string]$Signature, [switch]$Declaration) {
    $start = $Text.IndexOf($Signature)
    if ($start -lt 0) { throw "Missing production signature: $Signature" }
    $open = $Text.IndexOf('{', $start)
    $end = $open + 1; $depth = 1
    while ($depth -gt 0 -and $end -lt $Text.Length) {
        if ($Text[$end] -eq '{') { ++$depth }
        if ($Text[$end] -eq '}') { --$depth }
        ++$end
    }
    if ($depth -ne 0) { throw "Unbalanced production signature: $Signature" }
    if ($Declaration) { $end = $Text.IndexOf(';', $end) + 1 }
    $Text.Substring($start, $end - $start)
}
$paths = @(
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_DenoiseFirst.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_State.h',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Status.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Upscaler_Dx12.h',
    'OptiScaler/dlssnr/DlssNr_Menu.cpp',
    'OptiScaler/dlssnr/DlssNr_Status.h'
)
$source = @{}
$manifest = foreach ($path in $paths) {
    $source[$path] = Read-Production $path
    $bytes = [Text.Encoding]::UTF8.GetBytes($source[$path])
    [pscustomobject]@{ path=$path; revision=$(if ($BaselineRevision) {$BaselineRevision} else {'working-tree'}); extractedTextSHA256=[Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes)) }
}
$denoise = $source[$paths[0]]
$methods = ''
foreach ($name in @('Say','Cancel','RetireCurrent','Idle','ReleaseResources','Allocate','Before','After')) {
    $methods += (Extract $denoise "auto DlssNr_Dx12::State::DenoiseFirstContext::$name(") + "`n"
}
$methods += (Extract $source[$paths[2]] 'auto DlssNr_Dx12::State::Publish()')
$helpers = ''
foreach ($name in @('unsigned UInt(', 'float Float(', 'const char* StepName(', 'const char* KernelName(', 'ID3D12Resource* CreateColorStandIn(')) {
    $helpers += (Extract $denoise $name) + "`n"
}
$flags = [regex]::Match($denoise, 'constexpr unsigned kRebuildFlags[\s\S]*?;')
if (!$flags.Success) { throw 'Missing rebuild flags' }
$helpers += $flags.Value
$privateTypes = ''
foreach ($name in @('PrivateUpscalerCreateDx12','PrivateUpscalerResourceDx12','PrivateRrInputsDx12','PrivateUpscalerFrameDx12')) {
    $privateTypes += (Extract $source[$paths[3]] "struct $name" -Declaration) + "`n"
}
# The interval is empty of recovery actions on the baseline. Do not synthesize a button there.
$menuStart = $source[$paths[4]].IndexOf('ImGui::TextWrapped("Denoise first:')
$menuEnd = $source[$paths[4]].IndexOf('ImGui::Spacing();', $menuStart)
if ($menuStart -lt 0 -or $menuEnd -lt $menuStart) { throw 'Missing denoise menu status interval' }
$test = Get-Content -Raw -LiteralPath "$PSScriptRoot/DenoiseFirstTests.cpp.in"
$test = $test.Replace('// @PRIVATE_TYPES@', $privateTypes).
    Replace('// @CONTEXT@', (Extract $source[$paths[1]] 'struct DenoiseFirstContext' -Declaration)).
    Replace('// @HELPERS@', $helpers).
    Replace('// @METHODS@', $methods).
    Replace('// @MENU@', $source[$paths[4]].Substring($menuStart, $menuEnd-$menuStart))
[IO.File]::WriteAllText("$OutputDirectory/DenoiseFirstTests.cpp", $test)
# Use the revision's actual status structure, including its defaulted fields.
[IO.File]::WriteAllText("$OutputDirectory/DlssNr_Status.h", $source[$paths[5]])
[IO.File]::WriteAllText("$OutputDirectory/source-manifest.json", ($manifest | ConvertTo-Json -Depth 4))
$nrVs = & "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe" -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (!$nrVs) { throw 'Visual Studio C++ tools unavailable' }
$build = @"
@echo off
call "$nrVs/Common7/Tools/VsDevCmd.bat" -arch=x64 -host_arch=x64 >nul
if errorlevel 1 exit /b 2
cl /nologo /std:c++20 /EHsc /W4 /WX /I"$nrRepo" /I"$OutputDirectory" "$OutputDirectory/DenoiseFirstTests.cpp" /Fe:"$OutputDirectory/DenoiseFirstTests.exe" /Fo:"$OutputDirectory/DenoiseFirstTests.obj"
"@
[IO.File]::WriteAllText("$OutputDirectory/build.cmd", $build)
& "$OutputDirectory/build.cmd" 2>&1 | Tee-Object -FilePath "$OutputDirectory/build.log"
if ($LASTEXITCODE) { throw 'Denoise-first CPU fixture compilation failed' }
& "$OutputDirectory/DenoiseFirstTests.exe" 2>&1 | Tee-Object -FilePath "$OutputDirectory/results.log"
exit $LASTEXITCODE

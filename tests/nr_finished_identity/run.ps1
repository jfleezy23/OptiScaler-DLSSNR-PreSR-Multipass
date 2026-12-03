param(
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'build'),
    [string]$VisualStudioPath = 'C:/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools',
    [string]$ProductionSourceDirectory = ''
)
$ErrorActionPreference = 'Stop'
$nrRepo = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$nrSource = if ($ProductionSourceDirectory) { (Resolve-Path -LiteralPath $ProductionSourceDirectory).Path } else { $nrRepo }
$nrBuild = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $nrBuild -Force | Out-Null
function Read-Production([string]$RelativePath) {
    Get-Content -Raw -LiteralPath (Join-Path $nrSource $RelativePath)
}
function Write-Region([string]$Source, [string]$Start, [string]$End, [string]$Name) {
    $nrStart = $Source.IndexOf($Start, [StringComparison]::Ordinal)
    if ($nrStart -lt 0) { throw "Missing region start: $Name" }
    $nrEnd = $Source.IndexOf($End, $nrStart, [StringComparison]::Ordinal)
    if ($nrEnd -lt 0) { throw "Missing region end: $Name" }
    [IO.File]::WriteAllText((Join-Path $nrBuild $Name), $Source.Substring($nrStart, $nrEnd - $nrStart))
}
function Write-Method([string]$Source, [string]$Signature, [string]$Name) {
    $nrStart = $Source.IndexOf($Signature, [StringComparison]::Ordinal)
    if ($nrStart -lt 0) { throw "Missing method: $Signature" }
    $nrBody = $Source.IndexOf('{', $nrStart)
    $nrDepth = 1
    $nrEnd = $nrBody + 1
    while ($nrDepth -gt 0 -and $nrEnd -lt $Source.Length) {
        if ($Source[$nrEnd] -eq '{') { ++$nrDepth }
        if ($Source[$nrEnd] -eq '}') { --$nrDepth }
        ++$nrEnd
    }
    if ($nrDepth -ne 0) { throw "Unbalanced method: $Signature" }
    [IO.File]::WriteAllText((Join-Path $nrBuild $Name), $Source.Substring($nrStart, $nrEnd - $nrStart))
}
$nrCompose = Read-Production 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_FinishedCompose.cpp'
Write-Region $nrCompose '    LateContext::Slot* latest = nullptr;' '    auto& slot = *latest;' 'finished-selection.inc'
$nrLate = Read-Production 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Late.cpp'
foreach ($nrMethod in @('Arm', 'Finished', 'ReadyForHandoff', 'Say', 'DiscardUnsubmitted')) {
    Write-Method $nrLate "auto DlssNr_Dx12::State::LateContext::$nrMethod(" "late-$nrMethod.inc"
}
Write-Region $nrLate '    Slot* next = nullptr;' '    if (!next)' 'late-acquire-ring.inc'
$nrCaptureStart = $nrLate.IndexOf('auto DlssNr_Dx12::State::LateContext::Capture(', [StringComparison]::Ordinal)
$nrCapture = $nrLate.Substring($nrCaptureStart)
Write-Region $nrCapture '    auto* next = Acquire(cmd);' '    slot.residualOnly = false;' 'late-capture-admission.inc'
Write-Region $nrCapture '    frame.SubmissionEpoch = ::State::Instance().frameCount;' '    Arm(slot, cmd);' 'late-source-identity.inc'
$nrClock = Read-Production 'OptiScaler/shaders/dlssnr/DlssNr_Dx12.cpp'
# Historical source snapshots predate the DX11 ticket methods. Keep their selection
# regressions runnable and extract these methods only when the ticket API exists.
$nrTicket = $nrClock.Contains('uint64_t DlssNr_Dx12::TakeDx11Finished(')
[IO.File]::WriteAllText((Join-Path $nrBuild 'dx11-ticket-available.inc'), "#define NR_DX11_TICKET $([int]$nrTicket)`n")
if ($nrTicket) {
    Write-Method $nrClock 'void DlssNr_Dx12::BeginDx11Finished(' 'dx11-ticket-begin.inc'
    Write-Method $nrClock 'void DlssNr_Dx12::CompleteDx11Finished(' 'dx11-ticket-complete.inc'
    Write-Method $nrClock 'uint64_t DlssNr_Dx12::TakeDx11Finished(' 'dx11-ticket-take.inc'
    $nrReset = 'bool DlssNr_Dx12::ResetStaleDx11Presentation('
    if ($nrClock.Contains($nrReset)) {
        Write-Method $nrClock $nrReset 'dx11-ticket-reset.inc'
    } else {
        [IO.File]::WriteAllText((Join-Path $nrBuild 'dx11-ticket-reset.inc'), '')
    }
    Write-Region $nrClock 'std::atomic<uint64_t> dx11PresentationGeneration' '// Only unresolved work' 'dx11-generation-state.inc'
    Write-Region $nrClock 'uint64_t Dx11FinishedPresentationGeneration()' 'uint64_t TakeDx11FinishedPicture(' 'dx11-generation-api.inc'
    foreach ($nrMethod in @('Cancel', 'Presentation')) {
        Write-Method $nrLate "auto DlssNr_Dx12::State::LateContext::$nrMethod(" "late-$nrMethod.inc"
    }
}
$nrClockStart = $nrClock.IndexOf('    // Denoise first owns the ordinary seams', [StringComparison]::Ordinal)
$nrClock = $nrClock.Substring($nrClockStart)
Write-Region $nrClock '    if (beforeUpscale)' '    if (special)' 'source-sequence-seam.inc'
$nrEvaluate = Read-Production 'OptiScaler/upscalers/IFeature_Dx12.cpp'
Write-Region $nrEvaluate '    if (!interop)' '    if (timingQueue == nullptr)' 'evaluate-stamp.inc'
$nrWrapped = Read-Production 'OptiScaler/wrapped/wrapped_swapchain.cpp'
$nrStart = $nrWrapped.LastIndexOf('        _frameCounter++;', [StringComparison]::Ordinal)
$nrEnd = $nrWrapped.IndexOf('        if (State::Instance().currentFG', $nrStart, [StringComparison]::Ordinal)
if ($nrStart -lt 0 -or $nrEnd -lt 0) { throw 'Wrapped Present counter extraction failed.' }
[IO.File]::WriteAllText((Join-Path $nrBuild 'wrapped-present-advance.inc'), $nrWrapped.Substring($nrStart, $nrEnd - $nrStart))
$nrInputs = @(
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_FinishedCompose.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_Late.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_DeferredSr.cpp',
    'OptiScaler/shaders/dlssnr/DlssNr_Dx12_State.h',
    'OptiScaler/shaders/dlssnr/DlssNr_Common.h',
    'OptiScaler/dlssnr/DlssNr_GpuLifetime.cpp',
    'OptiScaler/upscalers/IFeature_Dx12.cpp',
    'OptiScaler/wrapped/wrapped_swapchain.cpp'
)
$nrInputs | ForEach-Object { Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $nrSource $_) } |
    Format-Table -AutoSize | Out-String -Width 300 | Set-Content -LiteralPath (Join-Path $nrBuild 'production-inputs.sha256.txt')
$nrBoundary = Join-Path $nrRepo 'tests/nr_cpu_timing_audit'
if (!(Test-Path -LiteralPath (Join-Path $VisualStudioPath 'Common7/Tools/VsDevCmd.bat'))) {
    throw 'Canonical Visual Studio BuildTools path is unavailable; pass -VisualStudioPath explicitly.'
}
$nrCommand = @"
@echo off
call "$VisualStudioPath/Common7/Tools/VsDevCmd.bat" -arch=x64 -host_arch=x64 -vcvars_ver=14.44.35207 -winsdk=10.0.26100.0 >nul
if errorlevel 1 exit /b 1
cl /nologo /std:c++20 /EHsc /W4 /I"$nrBuild" /I"$nrBoundary" /I"$nrRepo/OptiScaler" /Fo"$nrBuild/FinishedIdentityTests.obj" /Fe"$nrBuild/FinishedIdentityTests.exe" "$PSScriptRoot/FinishedIdentityTests.cpp" ole32.lib
"@
[IO.File]::WriteAllText((Join-Path $nrBuild 'build.cmd'), $nrCommand)
& (Join-Path $nrBuild 'build.cmd') | Tee-Object -FilePath (Join-Path $nrBuild 'build.log')
if ($LASTEXITCODE) { throw 'Finished identity fixture did not compile; this is not RED evidence.' }
& (Join-Path $nrBuild 'FinishedIdentityTests.exe') | Tee-Object -FilePath (Join-Path $nrBuild 'results.log')
exit $LASTEXITCODE

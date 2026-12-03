param([string]$OutputDirectory = (Join-Path $PSScriptRoot 'build'), [string]$BaselineRevision,
      [ValidateRange(0, 1000000)][int]$BenchmarkIterations = 0)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
function Extract-ProductionMethod($sourcePath, $signature, $outputPath) {
$source = Read-Production $sourcePath
$start = $source.IndexOf($signature, [StringComparison]::Ordinal)
if ($start -lt 0) { throw 'Production method was not found.' }
$body = $source.IndexOf('{', $start)
$depth = 1
$end = $body + 1
while ($depth -gt 0 -and $end -lt $source.Length) {
    if ($source[$end] -eq '{') { ++$depth }
    if ($source[$end] -eq '}') { --$depth }
    ++$end
}
if ($depth -ne 0) { throw 'Unbalanced production method braces.' }
# Mechanical build generation of the actual method, not a copied ownership algorithm.
[IO.File]::WriteAllText($outputPath, $source.Substring($start, $end - $start))
}
function Read-Production([string]$Path) {
    if ($BaselineRevision) {
        $relative = [IO.Path]::GetRelativePath($repo, $Path).Replace('\', '/')
        $text = (& git -C $repo show "${BaselineRevision}:$relative") -join "`n"
        if ($LASTEXITCODE) { throw "Cannot read baseline: $relative" }
        return $text
    }
    Get-Content -Raw -LiteralPath $Path
}
$build = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $build -Force | Out-Null
. (Join-Path $PSScriptRoot '../nr_model_slots/model-range-fixture.ps1')
Write-ModelRangeFixture (Read-Production (Join-Path $repo 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_ModelState.h')) $build
$stateHeader = Read-Production (Join-Path $repo 'OptiScaler/shaders/dlssnr/DlssNr_Dx12_State.h')
$probeStart = $stateHeader.IndexOf('    struct LightingHistoryProbe', [StringComparison]::Ordinal)
$probeText = ''
if ($probeStart -ge 0) {
    $probeEnd = $stateHeader.IndexOf('    } lightingHistoryProbe;', $probeStart, [StringComparison]::Ordinal)
    if ($probeEnd -lt $probeStart) { throw 'Incomplete production lighting diagnostic.' }
    $probeText = $stateHeader.Substring($probeStart, $probeEnd + '    } lightingHistoryProbe;'.Length - $probeStart)
}
[IO.File]::WriteAllText((Join-Path $build 'lighting-probe-under-test.inc'), $probeText)
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedQueue.cpp') `
    'auto DlssNr_Dx12::State::BeginFinishedPictureSubmission(' (Join-Path $build 'state-method-under-test.inc')
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedQueue.cpp') `
    'void DlssNr_Dx12::State::PrepareFinishedPictureReplay(' (Join-Path $build 'state-replay-under-test.inc')
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedQueue.cpp') `
    'void DlssNr_Dx12::State::QuarantineFinishedPictureSubmission(' (Join-Path $build 'state-quarantine-under-test.inc')
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_Enlarge.cpp') `
    'void DlssNr_Dx12::State::CollectEnlargers(' (Join-Path $build 'enlarger-collector-under-test.inc')
foreach ($method in @('Arm', 'Cancel', 'Finished', 'ReadyForHandoff', 'DiscardUnsubmitted', 'Presentation')) {
    Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_Late.cpp') `
        "auto DlssNr_Dx12::State::LateContext::$method(" (Join-Path $build "late-$method-under-test.inc")
}
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedQueue.cpp') `
    'auto DlssNr_Dx12::State::FinishedPictureResetCommandList(' (Join-Path $build 'state-reset-under-test.inc')
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedQueue.cpp') `
    'auto DlssNr_Dx12::State::WaitForFinishedPicture(' (Join-Path $build 'state-wait-under-test.inc')
Extract-ProductionMethod (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12.cpp') `
    'bool DlssNr_Dx12::ReadyToDestroy(' (Join-Path $build 'owner-ready-under-test.inc')
# Compile the complete selection region, stopping before resource allocation/dispatch.
# The CPU fixture provides the device, config and frame inputs; selection stays production code.
$compose = Read-Production (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_FinishedCompose.cpp')
$selectionStart = $compose.IndexOf('    LateContext::Slot* latest = nullptr;', [StringComparison]::Ordinal)
$selectionEnd = $compose.IndexOf('    auto& slot = *latest;', $selectionStart, [StringComparison]::Ordinal)
if ($selectionStart -lt 0 -or $selectionEnd -lt 0) { throw 'Production composition selection was not found.' }
[IO.File]::WriteAllText((Join-Path $build 'late-selection-under-test.inc'),
    $compose.Substring($selectionStart, $selectionEnd - $selectionStart))
$closeStart = $compose.IndexOf('    if (FAILED(cmd->Close()))', [StringComparison]::Ordinal)
$imageStart = $compose.IndexOf('    auto* cmd = slot.commands.Get();', [StringComparison]::Ordinal)
$imageEnd = $compose.IndexOf('    if (holdFinished)', $imageStart, [StringComparison]::Ordinal)
if ($imageStart -lt 0 -or $imageEnd -lt 0) { throw 'Composition image recording region was not found.' }
[IO.File]::WriteAllText((Join-Path $build 'late-image-under-test.inc'),
    $compose.Substring($imageStart, $imageEnd - $imageStart))
$closeEnd = $compose.IndexOf('    ID3D12CommandList* lists[]', $closeStart, [StringComparison]::Ordinal)
if ($closeStart -lt 0 -or $closeEnd -lt 0) { throw 'Production composition close handling was not found.' }
[IO.File]::WriteAllText((Join-Path $build 'late-close-under-test.inc'),
    $compose.Substring($closeStart, $closeEnd - $closeStart))
$late = Read-Production (Join-Path $repo 'OptiScaler\shaders\dlssnr\DlssNr_Dx12_Late.cpp')
$acquireStart = $late.IndexOf('    Slot* next = nullptr;', [StringComparison]::Ordinal)
$acquireEnd = $late.IndexOf('    if (!next)', $acquireStart, [StringComparison]::Ordinal)
if ($acquireStart -lt 0 -or $acquireEnd -lt 0) { throw 'Production acquisition selection was not found.' }
[IO.File]::WriteAllText((Join-Path $build 'late-acquire-under-test.inc'),
    $late.Substring($acquireStart, $acquireEnd - $acquireStart))
$boundary = Join-Path $repo 'tests\nr_cpu_timing_audit'
$benchmarkFlags = @()
if ($BenchmarkIterations) { $benchmarkFlags = @('/O2', "/DNR_SLOT_BENCHMARK_ITERATIONS=$BenchmarkIterations") }
& cl.exe /nologo /std:c++20 /EHsc /W4 @benchmarkFlags "/I$build" "/I$boundary" "/I$repo\OptiScaler" `
    "/Fo$build\StateSubmissionTests.obj" "/Fe$build\StateSubmissionTests.exe" (Join-Path $PSScriptRoot 'StateSubmissionTests.cpp') ole32.lib
if ($LASTEXITCODE -ne 0) { throw 'State allocation regression compilation failed.' }
& (Join-Path $build 'StateSubmissionTests.exe')
exit $LASTEXITCODE

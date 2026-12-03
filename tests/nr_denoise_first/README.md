# Denoise-first CPU regression

Run with PowerShell 7 and installed Visual Studio C++ Build Tools:

```powershell
./tests/nr_denoise_first/run.ps1 -OutputDirectory C:/path/outside/repository
./tests/nr_denoise_first/run.ps1 -OutputDirectory C:/path/baseline -BaselineRevision d606b53c
```

The runner mechanically extracts the complete production denoise-first context
declaration, Before/After, allocation, cancellation and retirement methods,
private create/frame structures, status publication and menu recovery interval.
It executes those bodies against deterministic COM/GPU/NGX/capture/ImGui
boundaries. The production active-extent helper and frame/constants header are
included directly. A source manifest accompanies every run.

Coverage: initial/stable/private re-entry history, caller/game failure resets,
inactive gaps, zero/missing/partial/explicit render extents, padded logical output
and output-only resize, retirement, bounded final copy, unsupported layouts and
offsets, healthy ordinary fallback with failed private creation, explicit Retry
visibility and recovery without automatic retry.

The fixtures record private create/evaluate arguments, NR metadata, resource
states and copy rectangles; they do not execute any vendor feature, shader, GPU,
game or full ImGui-to-render event loop. RR guide availability and NR success
are boundary assumptions. Exact submission/discard/quarantine, actual guide
validation and model-ownership failure behavior are separately covered by the
existing private-creation, private-seam, guide and lifetime suites. Passing CPU
tests is not proof of Witcher quality or an issue #25 flicker/hang fix.

The brace scanner must be updated if unmatched braces appear in extracted
comments/string literals. Generated files, binaries and logs stay in the chosen
output directory, never in the contribution.

# Ordinary NR working-input allocation regression

Run from PowerShell 7 with Visual Studio C++ Build Tools installed:

```powershell
./tests/nr_working_scale_allocation/run.ps1 -OutputDirectory ./artifacts/nr-allocation
```

`-BaselineRevision d2ac71f21b2ae581efe4b16ddee20164622cedfc` exercises the
unfixed source with the same assertions; allocation-failure checks must fail.

The runner mechanically extracts complete production `PrepareRunModels`,
`TuningMatchesFeature`, and `RetryAfterFailure` methods. It also executes the
unchanged `Run` admission and preparation-return gates, without duplicating
their conditions in the fixture. Failure injection distinguishes the work-size
output from the required work-size input, so the latter alone fails.

Coverage: reduced and supersampled input failure, suppressed frame retries,
explicit Retry and fresh-owner recovery, native/rounded-native extents, spatial
mode, successful scaled inputs, and optional multipass fallback. Failure of the
required input must prevent model preparation and downstream admission.

Optional supersampling coverage executes production format-cache swap/stash,
teardown, Retry, allocation and filtered-versus-ordinary resolve selection.
Failure stays local to its active/cached format; NR continues using the existing
shader fallback. Tests cover format bouncing/eviction, active/cached Retry,
resize/placement/teardown/fresh-owner recovery and successful texture reuse.
Production status publication and the running-status menu interval are executed
against value/UI boundary doubles: optional fallback keeps NR running, offers a
reachable explicit Retry, never auto-retries, and hides the warning when healthy,
on native Vulkan or when ordinary supersampling is inactive. This does not
execute the entire menu or the UI-to-render control consumer; the existing
history-controls suite covers control-request consumption.
`-BaselineRevision e58e0a52` fails the optional retry assertions while retaining
the preceding required-input fix.
`-BaselineRevision db2cd1aa` fails three status/Retry reachability assertions.

GPU allocation, model creation and downstream encoding/evaluation are replaced
by CPU boundary doubles. The intervening guide/capture/shader setup and GPU
execution are not tested. The real cache method is now executed against CPU
resource descriptors; the older standalone format-bouncing suite remains a
duplicated model control. Passing these tests
does not establish driver stability, image quality or game performance.

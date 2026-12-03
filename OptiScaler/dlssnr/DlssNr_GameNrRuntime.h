#pragma once
#include <nvsdk_ngx.h>

// Game feature-18 handles are keyed by pointer, before numeric-id/FG dispatch. Both the NVIDIA driver and the
// direct runtime can own them. The caller retains the ordinary NGX GPU-idle requirements for release/shutdown.
namespace DlssNr::GameNr
{
using EvaluateFunction = NVSDK_NGX_Result (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                              const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFunction = NVSDK_NGX_Result (*)(NVSDK_NGX_Handle*);
NVSDK_NGX_Result CreateDirect(ID3D12GraphicsCommandList*, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
void RegisterDriver(NVSDK_NGX_Handle*, EvaluateFunction, ReleaseFunction, const NVSDK_NGX_Parameter*);
bool Owns(const NVSDK_NGX_Handle*);
NVSDK_NGX_Result Evaluate(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, NVSDK_NGX_Parameter*,
                          PFN_NVSDK_NGX_ProgressCallback);
NVSDK_NGX_Result Release(NVSDK_NGX_Handle*);
void Preload(ID3D12Device*);
// Remember Windows feature-18 driver refusals by adapter; capability queries may precede NGX initialization.
void ObserveDriverRequirements(IDXGIAdapter*, unsigned int result, unsigned int supportBits, bool onWine);
// Call only after successful final NGX shutdown, not initialization or a failed shutdown attempt.
void OnSessionShutdown();
bool Active();
// Feature-release failure preserves ownership and retained modules for retry. Runtime Shutdown1 policy is
// owned by CompatibilityRuntime; this result does not report its destructor-only shutdown status.
bool Shutdown();
} // namespace DlssNr::GameNr

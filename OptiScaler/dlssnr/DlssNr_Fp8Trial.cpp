#include "pch.h"
#include "DlssNr_Fp8Trial.h"
#include "DlssNr_NgxDiagnostics.h"
#include "../../standalone/NrCapture/nvfp4/NrFp8.h"
#include <Config.h>
#include <Logger.h>
#include <Util.h>
#include <misc/IdentifyGpu.h>
#include <algorithm>
#include <array>

namespace DlssNr::Fp8
{
namespace
{
constexpr unsigned int TwoPassInOneSet = 5;

struct QualifiedAssets
{
    std::filesystem::path runtime, weights;
    std::array<HANDLE, 3> files { INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE };

    QualifiedAssets()
    {
        try
        {
            const auto bin = Util::ExePath().parent_path();
            const auto runtimePath = bin / L"nvngx_dlssnr.dll";
            weights = bin / L"OptiScaler" / L"nvfp4" / L"fp8";
            const std::array paths { runtimePath, weights / L"fp8_set5.txt", weights / L"fp8_set5.bin" };
            constexpr std::array hashes {
                "CDFA6C1EC784867182164C7836F324F087B5C9F374D0C9FE46F54999FEABF3ED",
                "4AA05A1DF932BE06782208ADFEAAB5B64141B8A0AF2B6601BF5B4066BC599190",
                "349A9665F25322F51E140659100DC00F8774E6E526AA22D265FF2D3592606BD5"
            };

            // Prevent replacement or writes between verification, runtime creation and first upload.
            for (size_t i = 0; i < paths.size(); ++i)
            {
                files[i] = CreateFileW(paths[i].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (files[i] == INVALID_HANDLE_VALUE || NgxDiagnostics::Sha256File(paths[i]) != hashes[i])
                {
                    LOG_ERROR("DLSS-NR FP8: cannot qualify {}", paths[i].string());
                    CloseFiles();
                    return;
                }
            }
            NrFp8::Enable({ weights });
            if (NrFp8::SetComplete(TwoPassInOneSet))
                runtime = runtimePath;
            else
            {
                LOG_ERROR("DLSS-NR FP8: set 5 manifest is incomplete");
                CloseFiles();
            }
        }
        catch (const std::exception& error)
        {
            LOG_ERROR("DLSS-NR FP8: cannot qualify assets: {}", error.what());
            CloseFiles();
        }
    }

    ~QualifiedAssets() { CloseFiles(); }

    void CloseFiles()
    {
        for (auto& file : files)
        {
            if (file == INVALID_HANDLE_VALUE)
                continue;
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }
};
} // namespace

bool SelectedAtStartup()
{
    // The runtime caches CUDA entry points. Menu edits take effect in the next process.
    static const bool selected = Config::Instance()->DlssNrExperimentalFp8TwoPass.value_or_default();
    return selected;
}

void* WrapNvapi(unsigned int id, void* original)
{
    return SelectedAtStartup() ? NrFp8::WrapNvapi(id, original) : original;
}

const std::filesystem::path& QualifiedRuntime(ID3D12Device* device)
{
    static const std::filesystem::path unavailable;
    const auto luid = device->GetAdapterLuid();
    if (!std::ranges::any_of(IdentifyGpu::getAllGpus(),
                            [&](const auto& gpu)
                            {
                                return IsEqualLUID(gpu.luid, luid) && gpu.vendorId == VendorId::Nvidia &&
                                       gpu.deviceId == 0x2684 && !gpu.usesVkd3dProton;
                            }))
    {
        LOG_ERROR("DLSS-NR FP8: the D3D12 device is outside the RTX 4090 trial");
        return unavailable;
    }

    static const QualifiedAssets assets;
    return assets.runtime;
}

bool Arm(ID3D12GraphicsCommandList* commands)
{
    try
    {
        NrFp8::UseSet(TwoPassInOneSet, commands);
        return true;
    }
    catch (const std::exception& error)
    {
        LOG_ERROR("DLSS-NR FP8: could not arm set 5: {}", error.what());
        return false;
    }
}

bool Finish(ID3D12GraphicsCommandList* commands)
{
    std::string reason;
    if (NrFp8::EndEvaluation(commands, &reason))
        return true;
    LOG_ERROR("DLSS-NR FP8: discarded an unmatched evaluation: {}", reason);
    return false;
}
} // namespace DlssNr::Fp8

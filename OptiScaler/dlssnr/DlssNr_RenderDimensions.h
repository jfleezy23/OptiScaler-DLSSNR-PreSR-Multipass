#pragma once

#include <nvsdk_ngx_params.h>
#include <shaders/dlssnr/DlssNr_ActiveColor.h>

namespace DlssNr
{
// Read only: the game's evaluate dictionary need not contain the feature's creation dimensions.
// The caller supplies its own feature extent, never a process-global "current feature".
inline void ResolveNrRenderDimensions(const NVSDK_NGX_Parameter* parameters, unsigned int& width, unsigned int& height,
                                      ColorExtent featureExtent = {})
{
    width = height = 0;
    if (parameters)
    {
        parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &width);
        parameters->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &height);
        if (width == 0 || height == 0)
        {
            unsigned int fallback = 0;
            if (parameters->Get(NVSDK_NGX_Parameter_Width, &fallback) == NVSDK_NGX_Result_Success)
                width = fallback;
            if (parameters->Get(NVSDK_NGX_Parameter_Height, &fallback) == NVSDK_NGX_Result_Success)
                height = fallback;
        }
    }
    // An unresolved partial explicit size remains invalid; do not silently replace it.
    if (width == 0 && height == 0 && featureExtent.width != 0 && featureExtent.height != 0)
    {
        width = featureExtent.width;
        height = featureExtent.height;
    }
}
} // namespace DlssNr

#include "pch.h"

#include "RCAS_Common.h"

namespace
{
template <typename Constants> void FillMotionMapping(Constants& constants)
{
    const bool valid = constants.MotionWidth > 0 && constants.MotionHeight > 0 && constants.OutputWidth > 0 &&
                       constants.OutputHeight > 0;
    const bool sameExtent =
        valid && constants.MotionWidth == constants.OutputWidth && constants.MotionHeight == constants.OutputHeight;
    constants.DynamicSharpenEnabled = valid && Config::Instance()->MotionSharpnessEnabled.value_or_default();
    constants.DisplaySizeMV = sameExtent;
    constants.MotionTextureScaleX = 1.0f;
    constants.MotionTextureScaleY = 1.0f;
    if (valid && !sameExtent)
    {
        constants.MotionTextureScaleX = static_cast<float>(constants.MotionWidth) / constants.OutputWidth;
        constants.MotionTextureScaleY = static_cast<float>(constants.MotionHeight) / constants.OutputHeight;
    }
}
} // namespace

void RCAS_Common::FillMotionConstants(InternalConstants& OutConstants, const RcasConstants& InConstants)
{
    if (Config::Instance()->ContrastEnabled.value_or_default())
        OutConstants.Contrast = Config::Instance()->Contrast.value_or_default();
    else
        OutConstants.Contrast = 0.0f;

    OutConstants.Sharpness = InConstants.Sharpness;
    OutConstants.MvScaleX = InConstants.MvScaleX;
    OutConstants.MvScaleY = InConstants.MvScaleY;

    FillMotionMapping(OutConstants);
    OutConstants.MotionSharpness = Config::Instance()->MotionSharpness.value_or_default();
    OutConstants.Debug = Config::Instance()->MotionSharpnessDebug.value_or_default() ? 1 : 0;
    OutConstants.Threshold = Config::Instance()->MotionThreshold.value_or_default();
    OutConstants.ScaleLimit = Config::Instance()->MotionScaleLimit.value_or_default();
}

void RCAS_Common::FillMotionConstants(InternalConstantsDA& OutConstants, const RcasConstants& InConstants)
{
    OutConstants.Sharpness = InConstants.Sharpness * 2.0f;
    OutConstants.MvScaleX = InConstants.MvScaleX;
    OutConstants.MvScaleY = InConstants.MvScaleY;

    FillMotionMapping(OutConstants);
    OutConstants.Debug = Config::Instance()->MotionSharpnessDebug.value_or_default() ? 3 : 0;
    OutConstants.MotionSharpness = Config::Instance()->MotionSharpness.value_or_default();
    OutConstants.MotionThreshold = Config::Instance()->MotionThreshold.value_or_default();
    OutConstants.MotionScaleLimit = Config::Instance()->MotionScaleLimit.value_or_default();

    OutConstants.DepthIsLinear = InConstants.DepthIsLinear ? 1 : 0;
    OutConstants.DepthIsReversed = InConstants.DepthIsReversed ? 1 : 0;
    OutConstants.DepthScale =
        Config::Instance()->DADepthScale.value_or(OutConstants.DepthIsLinear == 0 ? 35.0f : 250.0f);
    OutConstants.DepthBias =
        Config::Instance()->DADepthBias.value_or(OutConstants.DepthIsLinear == 0 ? 0.001f : 0.0015f);

    OutConstants.DepthLinearA = InConstants.CameraNear * InConstants.CameraFar;
    OutConstants.DepthLinearB = InConstants.CameraFar;
    OutConstants.DepthLinearC = InConstants.CameraFar - InConstants.CameraNear;

    OutConstants.DepthTextureScale =
        OutConstants.OutputWidth > 0 ? static_cast<float>(OutConstants.DepthWidth) / OutConstants.OutputWidth : 1.0f;
    OutConstants.ClampOutput = Config::Instance()->DAClampOutput.value_or(InConstants.IsHdr) ? 0 : 1;
}

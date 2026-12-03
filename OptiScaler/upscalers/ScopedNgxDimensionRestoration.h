#pragma once

#include <nvsdk_ngx_params.h>

// Preserve only dimensions readable on entry; missing keys must not become invented zeros.
class ScopedNgxDimensionRestoration
{
  private:
    NVSDK_NGX_Parameter* _parameters;
    unsigned int _width = 0;
    unsigned int _height = 0;
    unsigned int _outWidth = 0;
    unsigned int _outHeight = 0;
    bool _hasWidth = false;
    bool _hasHeight = false;
    bool _hasOutWidth = false;
    bool _hasOutHeight = false;

  public:
    explicit ScopedNgxDimensionRestoration(NVSDK_NGX_Parameter* parameters) : _parameters(parameters)
    {
        if (_parameters)
        {
            _hasWidth = _parameters->Get(NVSDK_NGX_Parameter_Width, &_width) == NVSDK_NGX_Result_Success;
            _hasHeight = _parameters->Get(NVSDK_NGX_Parameter_Height, &_height) == NVSDK_NGX_Result_Success;
            _hasOutWidth = _parameters->Get(NVSDK_NGX_Parameter_OutWidth, &_outWidth) == NVSDK_NGX_Result_Success;
            _hasOutHeight = _parameters->Get(NVSDK_NGX_Parameter_OutHeight, &_outHeight) == NVSDK_NGX_Result_Success;
        }
    }

    ScopedNgxDimensionRestoration(const ScopedNgxDimensionRestoration&) = delete;
    ScopedNgxDimensionRestoration& operator=(const ScopedNgxDimensionRestoration&) = delete;

    ~ScopedNgxDimensionRestoration()
    {
        if (_parameters)
        {
            if (_hasWidth)
                _parameters->Set(NVSDK_NGX_Parameter_Width, _width);
            if (_hasHeight)
                _parameters->Set(NVSDK_NGX_Parameter_Height, _height);
            if (_hasOutWidth)
                _parameters->Set(NVSDK_NGX_Parameter_OutWidth, _outWidth);
            if (_hasOutHeight)
                _parameters->Set(NVSDK_NGX_Parameter_OutHeight, _outHeight);
        }
    }
};

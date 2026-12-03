#pragma once

#include <filesystem>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;

namespace DlssNr::Fp8
{
bool SelectedAtStartup();
void* WrapNvapi(unsigned int id, void* original);
const std::filesystem::path& QualifiedRuntime(ID3D12Device* device);
bool Arm(ID3D12GraphicsCommandList* commands);
bool Finish(ID3D12GraphicsCommandList* commands);
} // namespace DlssNr::Fp8

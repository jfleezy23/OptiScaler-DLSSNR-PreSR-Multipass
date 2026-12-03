#pragma once

// Named NR appearance/route profiles, adapted from janblade F5 v0.1.34
// (61c97d6479b5ff99d47806cdd1eab0e6868b502c). The explicit visitor keeps this
// private lane's exposure/lighting and pass overrides without copying global config.
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace DlssNrProfiles
{
inline constexpr std::size_t kMaxFileBytes = 64 * 1024;
inline constexpr std::size_t kMaxNameLength = 48;
inline constexpr const wchar_t* kFolderName = L"NRProfiles";

inline std::string Lower(std::string_view text)
{
    std::string result(text);
    for (char& c : result)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    return result;
}
struct NoCaseLess
{
    bool operator()(const std::string& a, const std::string& b) const { return Lower(a) < Lower(b); }
};
using Section = std::map<std::string, std::string, NoCaseLess>;

inline std::string Trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r");
    return first == value.npos ? "" : std::string(value.substr(first, value.find_last_not_of(" \t\r") - first + 1));
}
inline std::optional<std::string> SanitiseName(std::string_view typed)
{
    const auto name = Trim(typed);
    if (name.empty() || name.size() > kMaxNameLength || name.front() == '.' || name.back() == '.')
        return {};
    for (char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' ||
              c == '_' || c == '.'))
            return {};
    const auto base = Lower(Trim(name.substr(0, name.find('.'))));
    if (base == "con" || base == "prn" || base == "aux" || base == "nul" ||
        (base.size() == 4 && (base.substr(0, 3) == "com" || base.substr(0, 3) == "lpt") && base[3] >= '1' &&
         base[3] <= '9'))
        return {};
    return name;
}

// Only appearance and NR routes belong here. Enabled/toggle, comparison/inspection,
// game graphics, display, MFG and diagnostics are intentionally not visited.
template <typename C, typename F> void VisitFields(C& c, F&& f)
{
    f("RunBeforeSR", c.DlssNrRunBeforeSr, 0, 1);
    f("FinishedPicture", c.DlssNrFinishedPicture, 0, 1);
    f("HdrTransfer", c.DlssNrHdrTransfer, 0, 1);
    f("DeferredDLSS", c.DlssNrDeferredDlss, 0, 1);
    f("PrivateUpscaler", c.DlssNrPrivateUpscaler, 0, 3);
    f("ResidualAcrossRR", c.DlssNrResidualAcrossRr, 0, 1);
    f("ResidualAcrossRRBlend", c.DlssNrResidualAcrossRrBlend, 0.01, 1);
    f("DenoiseFirst", c.DlssNrDenoiseFirst, 0, 1);
    f("DenoiseFirstStep", c.DlssNrDenoiseFirstStep, 0, 2);
    f("DenoiseFirstEdit", c.DlssNrDenoiseFirstEdit, 0, 1);
    f("DenoiseFirstKernel", c.DlssNrDenoiseFirstKernel, 0, 2);
    f("DenoiseFirstShift", c.DlssNrDenoiseFirstShift, 0, 1);
    f("DenoiseFirstFlipJitter", c.DlssNrDenoiseFirstFlipJitter, 0, 1);
    f("DenoiseFirstNeighbourhoodClamp", c.DlssNrDenoiseFirstNeighbourhoodClamp, 0, 1);
    f("DenoiseFirstFireflyGuard", c.DlssNrDenoiseFirstFireflyGuard, 0, 1);
    f("Preset", c.DlssNrPreset, 0, 3);
    f("Intensity", c.DlssNrIntensity, 0, 2);
    f("Style", c.DlssNrStyle, 0, 2);
    f("LocalStructure", c.DlssNrLocalStructure, 0, 2);
    f("LocalTone", c.DlssNrLocalTone, 0, 2);
    f("SkinStructure", c.DlssNrSkinStructure, -1, 2);
    f("AutoMask", c.DlssNrAutoMask, 0, 1);
    f("SkinProtection", c.DlssNrSkinProtection, 0, 1);
    f("SkinDetail", c.DlssNrSkinDetail, 0, 1);
    f("SkinColour", c.DlssNrSkinColour, 0, 1);
    f("EnvironmentDetail", c.DlssNrEnvironmentDetail, 0, 1);
    f("EnvironmentColour", c.DlssNrEnvironmentColour, 0, 1);
    f("UnlockPasses", c.DlssNrUnlockPasses, 0, 1);
    f("TransferStrength", c.DlssNrTransferStrength, 0, 2);
    f("ColourStrength", c.DlssNrColourStrength, 0, 4);
    f("ReversibleMode", c.DlssNrReversibleMode, 0, 4);
    f("MaxRatio", c.DlssNrMaxRatio, 1, 8);
    f("Transfer", c.DlssNrTransfer, 0, 12);
    f("SuperiorScalingPreset", c.DlssNrSuperiorScalingPreset, 1, 11);
    f("WorkingScale", c.DlssNrWorkingScale, 0.25, 2);
    f("DetailReuse", c.DlssNrDetailReuse, 0, 1);
    f("DetailReuseInterval", c.DlssNrDetailReuseInterval, 2, 3);
    f("DetailReuseSpread", c.DlssNrDetailReuseSpread, 0, 3);
    f("SpatialCompression", c.DlssNrSpatialCompression, 0, 1);
    f("SpatialCenterX", c.DlssNrSpatialCenterX, 1, 99.5);
    f("SpatialCenterY", c.DlssNrSpatialCenterY, 1, 99.5);
    f("SpatialWorkX", c.DlssNrSpatialWorkX, 1, 100);
    f("SpatialWorkY", c.DlssNrSpatialWorkY, 1, 100);
    f("SpatialOffsetX", c.DlssNrSpatialOffsetX, -100, 100);
    f("SpatialOffsetY", c.DlssNrSpatialOffsetY, -100, 100);
    f("SpatialShiftX", c.DlssNrSpatialShiftX, -100, 100);
    f("SpatialShiftY", c.DlssNrSpatialShiftY, -100, 100);
    f("ScalingDownscaler", c.DlssNrScalingDownscaler, 0, 7);
    f("Passes", c.DlssNrPasses, 1, 30);
    // WhitePointScale is this lane's scene-to-model divisor, not display paper white.
    f("WhitePointScale", c.DlssNrWhitePointScale, 0.25, 2000);
    f("ReplaceDetailStrength", c.DlssNrReplaceDetailStrength, 0, 2);
    f("ResidualConfidenceSensitivity", c.DlssNrResidualConfidenceSensitivity, 0, 2);
    f("WhitePointSource", c.DlssNrWhitePointSource, 0, 3);
    f("WhitePointTrim", c.DlssNrWhitePointTrim, 0.001, 1000);
    f("AutoExposureTrim", c.DlssNrAutoExposureTrim, 0.001, 1000);
    f("AutoExposureHighlightProtection", c.DlssNrAutoExposureHighlightProtection, 0, 100);
    f("ExposureTrimAnchors", c.DlssNrExposureTrimAnchors, 0, 0);
    f("AutoExposureTrimAnchors", c.DlssNrAutoExposureTrimAnchors, 0, 0);
    for (unsigned i = 0; i < std::size(c.DlssNrPassOverrides); ++i)
    {
        auto& pass = c.DlssNrPassOverrides[i];
        const auto prefix = "Pass" + std::to_string(i + 2);
        if (i < 2)
            f(prefix + "Preset", pass.preset, 0, 3);
        f(prefix + "Style", pass.style, 0, 2);
        f(prefix + "Intensity", pass.intensity, 0, 2);
        f(prefix + "LocalStructure", pass.structure, 0, 2);
        f(prefix + "LocalTone", pass.tone, 0, 2);
        f(prefix + "SkinStructure", pass.skin, -1, 2);
        f(prefix + "AutoMask", pass.autoMask, 0, 1);
    }
}

template <typename C> Section Capture(const C& config)
{
    Section result;
    VisitFields(config,
                [&](const std::string& key, const auto& option, double, double)
                {
                    using T = typename std::remove_cvref_t<decltype(option)>::value_type;
                    std::ostringstream text;
                    text.imbue(std::locale::classic());
                    if (!option.has_value())
                        text << "auto";
                    else if constexpr (std::is_enum_v<T>)
                        text << static_cast<unsigned>(option.value());
                    else if constexpr (std::is_floating_point_v<T>)
                        text << std::setprecision(std::numeric_limits<T>::max_digits10) << option.value();
                    else if constexpr (std::is_same_v<T, bool>)
                        text << (option.value() ? "true" : "false");
                    else
                        text << option.value();
                    result.emplace(key, text.str());
                });
    return result;
}

// Preserve optional/inherited and volatile state exactly for a single-session undo,
// including pre-existing values that the stricter import validator would reject.
template <typename C> std::function<void()> Snapshot(C& config)
{
    std::vector<std::function<void()>> restore;
    VisitFields(config, [&](const std::string&, auto& option, double, double)
                { restore.emplace_back([&option, saved = option] { option = saved; }); });
    return [restore = std::move(restore)]
    {
        for (const auto& field : restore)
            field();
    };
}

inline bool ValidAnchors(const std::string& value)
{
    if (value.size() > 511)
        return false;
    std::istringstream text(value);
    text.imbue(std::locale::classic());
    unsigned count = 0;
    while (text >> std::ws && !text.eof())
    {
        float point, trim;
        char colon;
        if (++count > 8 || !(text >> point >> colon >> trim) || colon != ':' || !std::isfinite(point) || point <= 0 ||
            !std::isfinite(trim) || trim < 0.001f || trim > 1000)
            return false;
    }
    return true;
}

template <typename T> bool Decode(const std::string& text, double lo, double hi, std::optional<T>& value)
{
    value.reset();
    if (Lower(text) == "auto")
        return true;
    if constexpr (std::is_same_v<T, std::string>)
    {
        if (!ValidAnchors(text))
            return false;
        value = text;
    }
    else if constexpr (std::is_same_v<T, bool>)
    {
        const auto lower = Lower(text);
        if (lower != "true" && lower != "false" && lower != "1" && lower != "0")
            return false;
        value = lower == "true" || lower == "1";
    }
    else
    {
        std::istringstream input(text);
        input.imbue(std::locale::classic());
        double number;
        if constexpr (std::is_floating_point_v<T>)
        {
            lo = static_cast<T>(lo);
            hi = static_cast<T>(hi);
        }
        if (!(input >> number) || !(input >> std::ws).eof() || !std::isfinite(number) || number < lo || number > hi)
            return false;
        if constexpr (!std::is_floating_point_v<T>)
            if (std::trunc(number) != number)
                return false;
        value = static_cast<T>(number);
    }
    return true;
}

template <typename C> bool Validate(const C& config, const Section& values, std::string& error)
{
    bool valid = true;
    VisitFields(config,
                [&](const std::string& key, const auto& option, double lo, double hi)
                {
                    const auto found = values.find(key);
                    if (found == values.end())
                        return;
                    using T = typename std::remove_cvref_t<decltype(option)>::value_type;
                    std::optional<T> parsed;
                    bool accepted = Decode(found->second, lo, hi, parsed);
                    if constexpr (std::is_same_v<T, uint32_t>)
                    {
                        if (parsed && key == "Transfer")
                            accepted = accepted && (*parsed <= 4 || *parsed == 11 || *parsed == 12);
                        if (parsed && key == "SuperiorScalingPreset")
                            accepted = accepted && (*parsed == 1 || *parsed == 11);
                        if (parsed && key == "WhitePointSource")
                            accepted = accepted && (*parsed == 0 || *parsed == 1 || *parsed == 3);
                    }
                    if (!accepted)
                    {
                        error = "Invalid NR profile value: " + key;
                        valid = false;
                    }
                });
    return valid;
}

template <typename C> bool Apply(C& config, const Section& values, std::string& error)
{
    // Validate the complete candidate before assigning even one live option.
    if (!Validate(config, values, error))
        return false;
    VisitFields(config,
                [&](const std::string& key, auto& option, double lo, double hi)
                {
                    using T = typename std::remove_cvref_t<decltype(option)>::value_type;
                    std::optional<T> parsed;
                    if (const auto found = values.find(key); found != values.end())
                        Decode(found->second, lo, hi, parsed);
                    option = std::move(parsed);
                });
    return true;
}

inline bool IsLink(const std::filesystem::path& path)
{
    std::error_code ec;
    const auto type = std::filesystem::symlink_status(path, ec).type();
    if (ec)
        return false;
#ifdef _MSC_VER
    if (type == std::filesystem::file_type::junction)
        return true;
#endif
    return type == std::filesystem::file_type::symlink;
}
inline std::optional<std::filesystem::path> Path(const std::filesystem::path& folder, std::string_view name)
{
    const auto clean = SanitiseName(name);
    if (!clean || *clean != name || IsLink(folder))
        return {};
    const auto path = folder / (*clean + ".ini");
    return IsLink(path) ? std::nullopt : std::optional(path);
}
inline std::vector<std::string> List(const std::filesystem::path& folder)
{
    std::vector<std::string> result;
    if (IsLink(folder))
        return result;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
    {
        if (!it->is_regular_file(ec) || IsLink(it->path()))
            continue;
        const auto wide = it->path().filename().wstring();
        if (std::any_of(wide.begin(), wide.end(), [](wchar_t c) { return c < 32 || c > 126; }))
            continue;
        std::string filename;
        for (wchar_t c : wide)
            filename.push_back(static_cast<char>(c));
        const auto name = filename.substr(0, filename.size() > 4 ? filename.size() - 4 : 0);
        if (filename.size() > 4 && Lower(filename.substr(filename.size() - 4)) == ".ini" && SanitiseName(name) == name)
            result.push_back(name);
    }
    std::sort(result.begin(), result.end());
    return result;
}
inline bool Save(const std::filesystem::path& folder, std::string_view name, const Section& values, bool overwrite,
                 std::string& error)
{
    const auto path = Path(folder, name);
    std::error_code ec;
    if (!path || (!overwrite && std::filesystem::exists(*path, ec)))
    {
        error = "Invalid profile name, unsafe path, or profile already exists.";
        return false;
    }
    std::filesystem::create_directories(folder, ec);
    if (ec)
    {
        error = "Could not create NR profile folder.";
        return false;
    }
    std::ofstream output(*path, std::ios::binary | std::ios::trunc);
    output << "[Profile]\nVersion=1\n\n[DlssNr]\n";
    for (const auto& [key, value] : values)
        output << key << '=' << value << '\n';
    output.close();
    if (!output)
    {
        error = "Could not write NR profile.";
        return false;
    }
    return true;
}
template <typename C>
std::optional<Section> Load(const std::filesystem::path& folder, std::string_view name, const C& config,
                            std::string& error)
{
    const auto fail = [&]() -> std::optional<Section>
    {
        error = "Invalid, oversized or unreadable NR profile.";
        return {};
    };
    const auto path = Path(folder, name);
    std::error_code ec;
    if (!path || std::filesystem::file_size(*path, ec) > kMaxFileBytes || ec)
        return fail();
    std::ifstream file(*path, std::ios::binary);
    std::string bytes(kMaxFileBytes + 1, '\0');
    file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (file.bad() || file.gcount() > static_cast<std::streamsize>(kMaxFileBytes))
        return fail();
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    if (bytes.starts_with("\xef\xbb\xbf"))
        bytes.erase(0, 3);
    if (bytes.find('\0') != std::string::npos)
        return fail();
    std::istringstream lines(bytes);
    std::string line, section;
    Section settings;
    bool version = false;
    while (std::getline(lines, line))
    {
        line = Trim(line);
        if (line.empty() || line.front() == ';' || line.front() == '#')
            continue;
        if (line.front() == '[' && line.back() == ']')
        {
            section = Lower(Trim(std::string_view(line).substr(1, line.size() - 2)));
            continue;
        }
        const auto equals = line.find('=');
        if (equals == line.npos)
            return fail();
        const auto key = Trim(std::string_view(line).substr(0, equals));
        const auto value = Trim(std::string_view(line).substr(equals + 1));
        if (key.empty())
            return fail();
        if (section == "profile" && Lower(key) == "version")
        {
            if (version || value != "1")
                return fail();
            version = true;
        }
        if (section == "dlssnr" && !settings.emplace(key, value).second)
            return fail();
    }
    if (!version || settings.empty())
        return fail();
    const auto known = Capture(config);
    if (std::none_of(settings.begin(), settings.end(), [&](const auto& entry) { return known.contains(entry.first); }))
        return fail();
    if (!Validate(config, settings, error))
        return {};
    return settings;
}
} // namespace DlssNrProfiles

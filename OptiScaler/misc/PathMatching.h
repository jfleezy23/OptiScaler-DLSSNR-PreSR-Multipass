#pragma once

#include <windows.h>

#include <filesystem>

namespace PathMatching
{
inline std::filesystem::path WithoutLongPrefix(const std::filesystem::path& path)
{
    const auto& text = path.native();
    if (text.size() >= 8 && CompareStringOrdinal(text.c_str(), 8, L"\\\\?\\UNC\\", 8, TRUE) == CSTR_EQUAL)
        return std::filesystem::path(L"\\\\" + text.substr(8));

    if (text.size() >= 7 && text.starts_with(L"\\\\?\\") && text[5] == L':' && text[6] == L'\\')
        return std::filesystem::path(text.substr(4));

    return path;
}

inline std::filesystem::path Normalize(const std::filesystem::path& path)
{
    std::error_code ec;
    // Resolve real junctions and short names before comparing; a lexical prefix can escape through a junction.
    auto normalized = std::filesystem::weakly_canonical(path, ec);
    if (ec)
    {
        normalized = std::filesystem::absolute(path, ec);
        if (ec)
            return {};
    }

    return WithoutLongPrefix(normalized).lexically_normal();
}

// Windows DLL discovery uses case-insensitive components, and requires a descendant rather than equality.
inline bool IsStrictSubpath(const std::filesystem::path& path, const std::filesystem::path& base)
{
    if (path.empty() || base.empty())
        return false;

    const auto normalizedPath = Normalize(path);
    const auto normalizedBase = Normalize(base);
    if (normalizedPath.empty() || normalizedBase.empty())
        return false;

    auto current = normalizedPath.begin();
    for (const auto& component : normalizedBase)
    {
        if (component.empty())
            continue;

        if (current == normalizedPath.end() ||
            CompareStringOrdinal(current->c_str(), -1, component.c_str(), -1, TRUE) != CSTR_EQUAL)
            return false;

        ++current;
    }

    for (; current != normalizedPath.end(); ++current)
    {
        if (!current->empty())
            return true;
    }

    return false;
}
} // namespace PathMatching

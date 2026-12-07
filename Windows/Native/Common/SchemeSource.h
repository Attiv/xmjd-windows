#pragma once

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <string_view>

namespace xmjd::win {
struct SchemeSourceDirectory {
    std::filesystem::path path;
    std::size_t schemaCount = 0;
};

inline std::optional<SchemeSourceDirectory> resolveExternalSchemeSource(const std::filesystem::path& configured,
                                                                       const std::filesystem::path& dataRoot) {
    if (!configured.is_absolute() || !dataRoot.is_absolute()) return std::nullopt;
    std::error_code ec;
    const auto source = std::filesystem::canonical(configured, ec);
    if (ec || !std::filesystem::is_directory(source, ec) ||
        !std::filesystem::is_regular_file(source / L"default.yaml", ec)) return std::nullopt;
    const auto owned = std::filesystem::weakly_canonical(dataRoot, ec);
    if (ec) return std::nullopt;
    const auto overlap = std::mismatch(source.begin(), source.end(), owned.begin(), owned.end(),
        [](const auto& lhs, const auto& rhs) {
            return CompareStringOrdinal(lhs.c_str(), -1, rhs.c_str(), -1, TRUE) == CSTR_EQUAL;
        });
    if (overlap.first == source.end() || overlap.second == owned.end()) return std::nullopt;
    std::size_t schemas = 0;
    constexpr std::wstring_view suffix = L".schema.yaml";
    for (std::filesystem::directory_iterator it(source, ec), end; it != end && !ec; it.increment(ec)) {
        const auto name = it->path().filename().wstring();
        if (name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0 &&
            it->is_regular_file(ec)) ++schemas;
    }
    if (ec || schemas == 0) return std::nullopt;
    return SchemeSourceDirectory{source, schemas};
}
} // namespace xmjd::win

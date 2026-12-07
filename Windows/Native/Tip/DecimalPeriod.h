#pragma once

#include <cstdint>

namespace xmjd::tip {
inline constexpr bool isDecimalDigit(wchar_t preceding) noexcept {
    return preceding >= L'0' && preceding <= L'9';
}

// A period within an active Rime composition (for example a calculator
// expression) or as part of a shortcut still belongs to the engine.
inline constexpr bool mayPassDecimalPeriod(std::uint32_t key, bool composing, bool modified) noexcept {
    return key == '.' && !composing && !modified;
}
} // namespace xmjd::tip

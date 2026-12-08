#pragma once
/* Copyright (c) 2026 R2 Rationality OÜ (info at r2rationality dot com) */

#include <charconv>
#include <turbo/common/error.hpp>

namespace turbo {
    template<typename T>
    T from_text(const std::string_view str)
    {
        T value;
        const auto [ptr, ec] = std::from_chars(str.data(), str.data() + str.size(), value);
        if (ec != std::errc() || ptr != str.data() + str.size()) [[unlikely]]
            throw error{"failed to parse {} from '{}'", str, typeid(T).name()};
        return value;
    }
}

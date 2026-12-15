#pragma once
/* Copyright (c) 2022-2023 Alex Sierkov (alex dot sierkov at gmail dot com)
 * Copyright (c) 2024-2025 R2 Rationality OÜ (info at r2rationality dot com) */

#include <cmath>
#include <filesystem>
#include <random>
#include <source_location>
#include <type_traits>
#include <utility>
#define BOOST_UT_DISABLE_MODULE 1
#include <boost/ut.hpp>
// file and logger are included as a convenience as most unit tests require that functionality.
#include "file.hpp"
#include "format.hpp"
#include "logger.hpp"

namespace turbo {
    using boost::ut::expect;
    using boost::ut::fatal;
    using boost::ut::nothrow;
    using boost::ut::suite;
    using boost::ut::throws;
    using boost::ut::literals::operator""_test;

    inline file::tmp_directory test_directory(const std::string_view prefix)
    {
        std::random_device random;
        for (;;) {
            const auto name = fmt::format("{}-{:08x}", prefix, random());
            if (std::filesystem::create_directory(std::filesystem::temp_directory_path() / name))
                return file::tmp_directory { name };
        }
    }

    namespace detail {
        template<typename X, typename Y>
        constexpr bool expect_equal_values(const X &x, const Y &y)
        {
            if constexpr (
                std::is_integral_v<X> && std::is_integral_v<Y>
                && !std::is_same_v<std::remove_cv_t<X>, bool>
                && !std::is_same_v<std::remove_cv_t<Y>, bool>)
                return std::cmp_equal(x, y);
            else
                return x == y;
        }
    }

    struct test_printer: boost::ut::printer {
        template<class T>
        test_printer& operator<<(T &&t) {
            if constexpr (std::is_convertible_v<T, std::span<const uint8_t>>) {
                std::cerr << fmt::format("{}", t);
            } else {
                std::cerr << std::forward<T>(t);
            }
            return *this;
        }

        test_printer& operator<<(const std::string_view sv) {
            std::cerr << sv;
            return *this;
        }
    };

    struct test_config {
        static auto &runner()
        {
            static boost::ut::runner<boost::ut::reporter<test_printer>> instance;
            return instance;
        }

        decltype(auto) on(auto &&event) const
        {
            return runner().on(std::forward<decltype(event)>(event));
        }

        void operator=(const boost::ut::options &options)
        {
            runner() = options;
        }

        bool run(boost::ut::run_cfg config = {}) const
        {
            return runner().run(config);
        }
    };

    template<typename T>
    void expect_close(const T &exp, const T &act, T eps=1e-4, const boost::ut::reflection::source_location &loc=boost::ut::reflection::source_location::current())
    {
        if (exp) {
            const auto e = std::fabs(act - exp) / std::fabs(exp);
            expect(e <= eps, loc) << [&] { return fmt::format("relative error {} exceeds eps {} for exp={} act={}", e, eps, exp, act); };
        } else {
            const auto d = std::fabs(act - exp);
            expect(d <= eps, loc) << [&] { return fmt::format("absolute error {} exceeds eps {} for exp={} act={}", d, eps, exp, act); };
        }
    }

    template<typename X, typename Y>
    bool expect_equal(const X &x, const Y &y, const std::source_location &loc=std::source_location::current())
    {
        const auto res = detail::expect_equal_values(x, y);
        expect(res, loc) << [&] { return fmt::format("{} != {}", x, y); };
        return res;
    }

    template<typename X, typename Y>
    bool expect_equal(const X &x, const Y &y, const std::string_view name, const std::source_location &loc=std::source_location::current())
    {
        const auto res = detail::expect_equal_values(x, y);
        expect(res, loc) << [&] { return fmt::format("{}: {} != {}", name, x, y); };
        return res;
    }
}

template <class... Ts>
inline turbo::test_config boost::ut::cfg<boost::ut::override, Ts...>;

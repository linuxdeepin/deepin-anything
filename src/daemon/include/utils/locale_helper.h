// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef ANYTHING_LOCALE_HELPER_H_
#define ANYTHING_LOCALE_HELPER_H_

#include <clocale>
#include <cstdlib>
#include <exception>
#include <locale>
#include <string>

#include "common/anything_fwd.hpp"

ANYTHING_NAMESPACE_BEGIN

struct locale_check_result {
    bool fell_back = false;
    std::string fallback_locale;
    std::string error_message;
};

// Verify that std::locale("") succeeds before any Boost.Filesystem / Lucene++
// call triggers boost::filesystem::path::codecvt().
//
// In Boost.Filesystem 1.67, both path::codecvt() and path::imbue() lazily
// initialize a function-local static std::locale("") on first use. If LC_ALL,
// LANG, or any individual LC_* variable in the environment names a locale that
// is missing or invalid on the system, libstdc++ throws std::runtime_error
// ("locale::facet::_S_create_c_locale name not valid").
//
// When that happens, override LC_ALL with the first valid UTF-8 fallback locale
// (falling back to "C" as a last resort) so both C++ std::locale("") and C
// setlocale(LC_ALL, "") succeed cleanly.
inline locale_check_result ensure_valid_locale() {
    locale_check_result result;

    try {
        (void)std::locale("");
        return result;
    } catch (const std::exception& e) {
        result.fell_back = true;
        result.error_message = e.what();
    }

    static constexpr const char* kFallbackLocales[] = {
        "C.UTF-8",
        "en_US.UTF-8",
        "zh_CN.UTF-8",
        "C"
    };

    for (const char* candidate : kFallbackLocales) {
        try {
            (void)std::locale(candidate);
            if (setenv("LC_ALL", candidate, 1) != 0) {
                continue;
            }
            if (std::setlocale(LC_ALL, candidate) == nullptr) {
                continue;
            }
            // Verify std::locale("") now succeeds with the overridden environment.
            (void)std::locale("");
            result.fallback_locale = candidate;
            return result;
        } catch (const std::exception&) {
            // Try next fallback candidate.
        }
    }

    // Ultimate fallback: "C" is guaranteed by the C++ standard to exist.
    (void)setenv("LC_ALL", "C", 1);
    (void)std::setlocale(LC_ALL, "C");
    result.fallback_locale = "C";
    return result;
}

ANYTHING_NAMESPACE_END

#endif // ANYTHING_LOCALE_HELPER_H_

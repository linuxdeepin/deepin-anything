// Copyright (C) 2026 UOS Technology Co., Ltd.
// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for ensure_valid_locale() and Boost.Filesystem / Lucene++
// initialization under invalid environment locales.
//
// Because boost::filesystem::path::codecvt() caches its locale in a
// function-local static variable on first call, each test case that exercises
// Boost/Lucene++ runs in a forked child process with a fresh process state.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <locale>
#include <stdexcept>
#include <string>

#include <glib.h>

#include "lucene++/LuceneHeaders.h"
#include "lucene++/FSDirectory.h"
#include "lucene++/FileUtils.h"
#include "lucene++/StringUtils.h"

#include "utils/locale_helper.h"

namespace {

bool is_locale_available(const char* name) {
    try {
        (void)std::locale(name);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool is_utf8_locale_name(const std::string& name) {
    return name.find("UTF-8") != std::string::npos ||
           name.find("utf8") != std::string::npos;
}

int run_in_child(const std::function<int()>& fn) {
    pid_t pid = fork();
    g_assert_cmpint(pid, >=, 0);
    if (pid == 0) {
        int code = 99;
        try {
            code = fn();
        } catch (...) {
            code = 98;
        }
        _exit(code);
    }

    int status = 0;
    g_assert_cmpint(waitpid(pid, &status, 0), ==, pid);
    g_assert_true(WIFEXITED(status));
    return WEXITSTATUS(status);
}

// Sanity check: confirm that without ensure_valid_locale(), an invalid LC_ALL
// reproduces the exact Lucene::FSDirectory::open() -> boost::filesystem::path::codecvt()
// std::runtime_error seen in production crashes.
void test_invalid_lc_all_reproduces_crash_without_fix(void) {
    int rc = run_in_child([]() {
        setenv("LC_ALL", "nonexistent_locale_xyz.UTF-8", 1);
        try {
            (void)Lucene::FSDirectory::open(Lucene::StringUtils::toUnicode("/tmp"));
            return 1; // Expected exception was not thrown
        } catch (const std::runtime_error&) {
            return 0; // Reproduced expected std::runtime_error
        }
    });
    g_assert_cmpint(rc, ==, 0);
}

// Invalid LC_ALL: ensure_valid_locale() falls back cleanly and Lucene++ works.
void test_invalid_lc_all_recovers(void) {
    int rc = run_in_child([]() {
        setenv("LC_ALL", "nonexistent_locale_xyz.UTF-8", 1);
        setenv("LC_CTYPE", "", 1);
        setenv("LANG", "", 1);
        auto res = anything::ensure_valid_locale();
        if (!res.fell_back || !res.succeeded || res.fallback_locale.empty() ||
            res.error_message.empty()) {
            return 1;
        }
        const char* lc_all = std::getenv("LC_ALL");
        if (!lc_all || std::string(lc_all) != res.fallback_locale) {
            return 2;
        }
        auto dir = Lucene::FSDirectory::open(Lucene::StringUtils::toUnicode("/tmp"));
        if (!dir) {
            return 3;
        }
        dir->close();
        return 0;
    });
    g_assert_cmpint(rc, ==, 0);
}

// Invalid LANG with empty LC_ALL: ensure_valid_locale() falls back cleanly.
void test_invalid_lang_recovers(void) {
    int rc = run_in_child([]() {
        setenv("LC_ALL", "", 1);
        setenv("LC_CTYPE", "", 1);
        setenv("LANG", "nonexistent_lang_xyz.UTF-8", 1);
        auto res = anything::ensure_valid_locale();
        if (!res.fell_back || !res.succeeded || res.fallback_locale.empty()) {
            return 1;
        }
        auto dir = Lucene::FSDirectory::open(Lucene::StringUtils::toUnicode("/tmp"));
        if (!dir) {
            return 2;
        }
        dir->close();
        return 0;
    });
    g_assert_cmpint(rc, ==, 0);
}

// Valid LANG but invalid individual LC_TIME: std::locale("") fails unless LC_ALL
// overrides it; ensure_valid_locale() recovers and preserves the valid LANG.
void test_invalid_lc_time_recovers(void) {
    int rc = run_in_child([]() {
        const char* valid_lang = is_locale_available("C.UTF-8") ? "C.UTF-8" : "C";
        setenv("LC_ALL", "", 1);
        setenv("LC_CTYPE", "", 1);
        setenv("LANG", valid_lang, 1);
        setenv("LC_TIME", "nonexistent_time_xyz.UTF-8", 1);
        auto res = anything::ensure_valid_locale();
        if (!res.fell_back || !res.succeeded || res.fallback_locale != valid_lang) {
            return 1;
        }
        auto dir = Lucene::FSDirectory::open(Lucene::StringUtils::toUnicode("/tmp"));
        if (!dir) {
            return 2;
        }
        dir->close();
        return 0;
    });
    g_assert_cmpint(rc, ==, 0);
}

// Valid non-C locale (when available) is preserved without modification.
void test_valid_locale_preserved(void) {
    int rc = run_in_child([]() {
        const char* target = "C";
        if (is_locale_available("C.UTF-8")) {
            target = "C.UTF-8";
        } else if (is_locale_available("en_US.UTF-8")) {
            target = "en_US.UTF-8";
        }
        setenv("LC_ALL", target, 1);
        auto res = anything::ensure_valid_locale();
        if (res.fell_back || !res.succeeded) {
            return 1;
        }
        const char* lc_all = std::getenv("LC_ALL");
        if (!lc_all || std::strcmp(lc_all, target) != 0) {
            return 2;
        }
        auto dir = Lucene::FSDirectory::open(Lucene::StringUtils::toUnicode("/tmp"));
        if (!dir) {
            return 3;
        }
        dir->close();
        return 0;
    });
    g_assert_cmpint(rc, ==, 0);
}

// Non-ASCII UTF-8 directory path works with Lucene::FileUtils::fileExists after
// fallback from an invalid locale. Independently checks host UTF-8 availability
// so a regression to "C" does not pass silently.
void test_utf8_path_after_fallback(void) {
    int rc = run_in_child([]() {
        const bool host_has_utf8 = is_locale_available("C.UTF-8") ||
                                   is_locale_available("en_US.UTF-8") ||
                                   is_locale_available("zh_CN.UTF-8");

        setenv("LC_ALL", "nonexistent_locale_xyz.UTF-8", 1);
        setenv("LC_CTYPE", "", 1);
        setenv("LANG", "", 1);
        auto res = anything::ensure_valid_locale();
        if (!res.fell_back || !res.succeeded) {
            return 1;
        }
        if (!host_has_utf8) {
            return 0;
        }
        if (!is_utf8_locale_name(res.fallback_locale)) {
            return 4; // Regression: fell back to non-UTF-8 locale despite UTF-8 availability
        }

        std::string tmp_dir = "/tmp/deepin_anything_测试_" + std::to_string(getpid());
        std::error_code ec;
        std::filesystem::create_directory(tmp_dir, ec);
        if (ec) {
            return 2;
        }
        bool exists = false;
        try {
            exists = Lucene::FileUtils::fileExists(Lucene::StringUtils::toUnicode(tmp_dir));
        } catch (...) {
            std::filesystem::remove_all(tmp_dir, ec);
            throw;
        }
        std::filesystem::remove_all(tmp_dir, ec);
        return exists ? 0 : 3;
    });
    g_assert_cmpint(rc, ==, 0);
}

} // namespace

int main(int argc, char* argv[]) {
    g_test_init(&argc, &argv, nullptr);

    g_test_add_func("/locale_helper/invalid_lc_all_reproduces_without_fix",
                    test_invalid_lc_all_reproduces_crash_without_fix);
    g_test_add_func("/locale_helper/invalid_lc_all_recovers",
                    test_invalid_lc_all_recovers);
    g_test_add_func("/locale_helper/invalid_lang_recovers",
                    test_invalid_lang_recovers);
    g_test_add_func("/locale_helper/invalid_lc_time_recovers",
                    test_invalid_lc_time_recovers);
    g_test_add_func("/locale_helper/valid_locale_preserved",
                    test_valid_locale_preserved);
    g_test_add_func("/locale_helper/utf8_path_after_fallback",
                    test_utf8_path_after_fallback);

    return g_test_run();
}

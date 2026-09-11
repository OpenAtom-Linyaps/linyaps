/*
 * SPDX-FileCopyrightText: 2022 - 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include "transform_old_exec.h"

#include <string_view>

std::vector<std::string> transformOldExec(int argc, char **argv) noexcept
{
    if (argv == nullptr || argc <= 1) {
        return {};
    }

    // Everything after the first explicit `--` belongs to the guest program
    // and must be forwarded unchanged. Only a legacy `--exec` before that
    // separator (or any `--exec` when there is no separator) is rewritten.
    int firstSeparatorIndex = -1;
    for (int i = 1; i < argc; ++i) {
        if (argv[i] != nullptr && std::string_view(argv[i]) == "--") {
            firstSeparatorIndex = i;
            break;
        }
    }

    std::vector<std::string> res;
    res.reserve(static_cast<std::size_t>(argc) - 1U);

    // Iterate backwards: CLI::App::parse(std::vector) expects reverse order.
    for (int i = argc - 1; i > 0; --i) {
        if (argv[i] == nullptr) {
            continue;
        }
        const std::string_view arg{ argv[i] };
        const bool isLegacySeparator =
          arg == "--exec" && (firstSeparatorIndex == -1 || i < firstSeparatorIndex);
        if (isLegacySeparator) {
            res.emplace_back("--");
        } else {
            res.emplace_back(arg);
        }
    }

    return res;
}

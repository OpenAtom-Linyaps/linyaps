// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/api/types/v1/RepositoryCacheLayersItem.hpp"

#include <algorithm>
#include <array>
#include <string_view>

namespace linglong::repo {

// Preference order when both module names occur in one reference.
inline constexpr std::array<const char *, 2> primaryModuleNames{ "binary", "runtime" };

constexpr bool isPrimaryModule(std::string_view module) noexcept
{
    for (const auto *name : primaryModuleNames) {
        if (module == name) {
            return true;
        }
    }
    return false;
}

inline std::string_view moduleName(const api::types::v1::RepositoryCacheLayersItem &layer) noexcept
{
    return layer.info.packageInfoV2Module;
}

constexpr std::string_view moduleName(std::string_view name) noexcept
{
    return name;
}

template <typename Iterator>
Iterator findPrimaryModule(Iterator first, Iterator last)
{
    for (const auto *name : primaryModuleNames) {
        auto it = std::find_if(first, last, [name](const auto &item) {
            return moduleName(item) == name;
        });
        if (it != last) {
            return it;
        }
    }
    return last;
}

// Match the former OSTree ADD_FILES order. Earlier modules win file conflicts.
// Return true if a primary module was placed first.
template <typename View>
bool orderModules(View &view)
{
    std::sort(view.begin(), view.end(), [](const auto &left, const auto &right) {
        return moduleName(left) < moduleName(right);
    });
    auto main = findPrimaryModule(view.begin(), view.end());
    if (main == view.end()) {
        return false;
    }
    std::iter_swap(view.begin(), main);
    return true;
}

} // namespace linglong::repo

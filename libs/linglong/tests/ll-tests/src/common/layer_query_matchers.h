// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include <gmock/gmock.h>

#include "linglong/repo/layer_query.h"

namespace linglong::test {

inline auto availableLayers()
{
    return testing::Truly([](const repo::LayerQuery &query) {
        const auto &filter = query.filter();
        return filter && filter->state == repo::LayerState::Ready && filter->deleted == false;
    });
}

inline auto dependencyLayers()
{
    return testing::AllOf(availableLayers(), testing::Truly([](const repo::LayerQuery &query) {
                              const auto &filter = query.filter();
                              return filter && !filter->id && !filter->kind
                                && filter->modules == std::set<std::string>{ "binary", "runtime" };
                          }));
}

inline auto deletedLayers()
{
    return testing::Truly([](const repo::LayerQuery &query) {
        const auto &filter = query.filter();
        return filter && !filter->state && filter->deleted == true;
    });
}

} // namespace linglong::test

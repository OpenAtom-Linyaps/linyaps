// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#pragma once

#include "linglong/package/reference.h"
#include "linglong/repo/layer_utils.h"
#include "linglong/repo/repo_cache.h"

#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace linglong::repo {

// Conditions are conjunctive. An omitted field adds no constraint, and a conflicting
// condition makes the query unsatisfiable instead of weakening an earlier constraint.
class LayerQuery
{
public:
    [[nodiscard]] static LayerQuery all() { return LayerQuery(repoCacheQuery{}); }

    [[nodiscard]] static LayerQuery available()
    {
        return LayerQuery({ .deleted = false, .state = LayerState::Ready });
    }

    LayerQuery &reference(const package::Reference &ref)
    {
        return id(ref.id)
          .channel(ref.channel)
          .version(ref.version.toString())
          .architecture(ref.arch.toString());
    }

    LayerQuery &id(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::id, std::move(value));
    }

    LayerQuery &repo(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::repo, std::move(value));
    }

    LayerQuery &channel(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::channel, std::move(value));
    }

    LayerQuery &version(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::version, std::move(value));
    }

    LayerQuery &architecture(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::architecture, std::move(value));
    }

    LayerQuery &kind(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::kind, std::move(value));
    }

    // Match any name in this list. Repeated calls intersect the allowed names.
    LayerQuery &modules(std::vector<std::string> values)
    {
        if (!conditions) {
            return *this;
        }
        std::set<std::string> names;
        for (auto &name : values) {
            if (!conditions->modules || conditions->modules->count(name)) {
                names.insert(std::move(name));
            }
        }
        if (names.empty()) {
            conditions.reset();
        } else {
            conditions->modules = std::move(names);
        }
        return *this;
    }

    LayerQuery &module(std::optional<std::string> value)
    {
        return value ? modules({ *value }) : *this;
    }

    // Filter only. Selecting a preferred primary requires a single-reference view.
    LayerQuery &primary()
    {
        return modules({ primaryModuleNames.begin(), primaryModuleNames.end() });
    }

    LayerQuery &commit(std::optional<std::string> value)
    {
        return add(&repoCacheQuery::commit, std::move(value));
    }

    LayerQuery &state(LayerState value)
    {
        return add(&repoCacheQuery::state, std::optional{ value });
    }

    LayerQuery &deleted(bool value)
    {
        return add(&repoCacheQuery::deleted, std::optional{ value });
    }

    [[nodiscard]] const std::optional<repoCacheQuery> &filter() const noexcept
    {
        return conditions;
    }

private:
    explicit LayerQuery(repoCacheQuery filter)
        : conditions(std::move(filter))
    {
    }

    template <typename T>
    LayerQuery &add(std::optional<T> repoCacheQuery::*field, std::optional<T> value)
    {
        if (!conditions || !value) {
            return *this;
        }
        auto &current = (*conditions).*field;
        if (current && current != value) {
            conditions.reset();
        } else {
            current = std::move(value);
        }
        return *this;
    }

    std::optional<repoCacheQuery> conditions;
};

} // namespace linglong::repo

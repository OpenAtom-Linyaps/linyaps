/*
 * SPDX-FileCopyrightText: 2023 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#pragma once

#include "linglong/utils/error/error.h"
#include "ytj/ytj.hpp"

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include <exception>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace linglong::utils::serialize {

template <typename T, typename Source>
error::Result<T> LoadYAML(Source &content)
{
    LINGLONG_TRACE("load yaml");
    try {
        YAML::Node node = YAML::Load(content);
        nlohmann::json json = ytj::to_json(node);
        return json.template get<T>();
    } catch (...) {
        auto exp = std::current_exception();
        return LINGLONG_ERR(exp);
    }
}

template <typename T>
error::Result<T> LoadYAMLFile(const std::filesystem::path &filename) noexcept
{
    LINGLONG_TRACE("load yaml from file");

    std::ifstream file_stream(filename);
    if (!file_stream.is_open()) {
        return LINGLONG_ERR("Failed to open file: " + filename.string());
    }

    return LoadYAML<T>(file_stream);
}

} // namespace linglong::utils::serialize

// SPDX-FileCopyrightText: 2025 - 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "linglong/utils/serialize/json.h"

#include <filesystem>
#include <string>

namespace fs = std::filesystem;

namespace {

class JsonTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        missingFile = fs::temp_directory_path() / "linglong-json-test-missing-file.json";
        std::error_code ec;
        fs::remove(missingFile, ec);
    }

    fs::path missingFile;
};

} // namespace

TEST_F(JsonTest, LoadJSONFileReportsThePathWhenTheFileCannotBeOpened)
{
    auto result = linglong::utils::serialize::LoadJSONFile<nlohmann::json>(missingFile);

    ASSERT_FALSE(result.has_value());
    // Without this the message is just "failed to open file", and the trace that
    // carries the path is only printed when LINYAPS_BACKTRACE is set.
    EXPECT_THAT(result.error().message(), ::testing::HasSubstr(missingFile.string()));
}

/*
 * SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include <gtest/gtest.h>

#include "linglong/api/types/v1/RepoConfigV2.hpp"
#include "linglong/repo/migrate.h"

#include <common/tempdir.h>
#include <ostree.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace linglong::repo;

namespace {

linglong::api::types::v1::RepoConfigV2 makeConfig()
{
    return linglong::api::types::v1::RepoConfigV2{
        .defaultRepo = "stable",
        .repos = { linglong::api::types::v1::Repo{ .name = "stable",
                                                   .priority = 0,
                                                   .url = "https://example.com/repo" } },
        .version = 2,
    };
}

} // namespace

TEST(MigrateVersionTest, ParsesTheThreeComponents)
{
    const auto v = detail::parseVersion("1.7.3");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(v->major, 1);
    EXPECT_EQ(v->minor, 7);
    EXPECT_EQ(v->patch, 3);
}

TEST(MigrateVersionTest, RejectsMalformedVersions)
{
    for (const auto *input : { "", "1", "1.7", "1.7.0.1", "1.7.x", "a.b.c" }) {
        EXPECT_FALSE(detail::parseVersion(input).has_value()) << "input: " << input;
    }
}

TEST(MigrateVersionTest, OrdersByComponentNotByLooseComparison)
{
    const auto threshold = detail::parseVersion("1.7.0");
    ASSERT_TRUE(threshold.has_value());

    const std::vector<std::pair<const char *, bool>> cases = {
        // A repo older than 1.7.0 must migrate.
        { "1.6.0", true },
        { "0.9.9", true },
        // Equal or newer must not.
        { "1.7.0", false },
        { "1.8.0", false },
        { "1.10.0", false },
        { "2.0.0", false },
        { "2.3.4", false },
        { "3.1.0", false },
        { "10.0.0", false },
    };

    for (const auto &[input, expected] : cases) {
        const auto from = detail::parseVersion(input);
        ASSERT_TRUE(from.has_value()) << "input: " << input;
        EXPECT_EQ(*from < *threshold, expected)
          << input << " < 1.7.0 should be " << (expected ? "true" : "false");
    }
}

TEST(MigrateVersionTest, ComparingPermutationsIsConsistent)
{
    // Whatever the pair is, exactly one of a<b, a==b, b<a holds.
    for (const auto *lhs : { "1.6.0", "1.7.0", "1.8.0", "2.0.0", "10.0.0" }) {
        for (const auto *rhs : { "1.6.0", "1.7.0", "1.8.0", "2.0.0", "10.0.0" }) {
            const auto a = detail::parseVersion(lhs);
            const auto b = detail::parseVersion(rhs);
            ASSERT_TRUE(a && b);
            const int holds = (*a < *b ? 1 : 0) + (*a == *b ? 1 : 0) + (*b < *a ? 1 : 0);
            EXPECT_EQ(holds, 1) << lhs << " vs " << rhs;
        }
    }
}

TEST(MigrateLayoutTest, AlreadyMigratedRefsAreNotOverwritten)
{
    TempDir dir;
    std::ofstream{ dir.path() / ".version" } << "1.5.0";

    auto repoPath = dir.path() / "repo";
    g_autoptr(GError) gErr = nullptr;
    g_autoptr(GFile) gf = g_file_new_for_path(repoPath.c_str());
    g_autoptr(OstreeRepo) repo = ostree_repo_new(gf);
    ASSERT_NE(repo, nullptr);
    ASSERT_TRUE(ostree_repo_create(repo, OSTREE_REPO_MODE_BARE, nullptr, &gErr))
      << (gErr ? gErr->message : "ostree_repo_create failed");

    const char *newRef = "main/org.test.new/1.0.0/x86_64/binary";
    const char *matching = "main/org.test.matching/1.0.0/x86_64/runtime";
    const char *conflict = "main/org.test.conflict/1.0.0/x86_64/develop";
    const char *unrelated = "org.test.aaa/main";
    const char *invalid = "other/metadata/1.0.0/unknown-arch/files";
    const std::string checksum(64, 'a');
    const std::string existing(64, 'b');

    ASSERT_TRUE(ostree_repo_prepare_transaction(repo, nullptr, nullptr, &gErr));
    for (const auto *ref : { newRef, matching, conflict, unrelated, invalid }) {
        ostree_repo_transaction_set_ref(repo, nullptr, ref, checksum.c_str());
    }
    ostree_repo_transaction_set_ref(repo, "stable", matching, checksum.c_str());
    ostree_repo_transaction_set_ref(repo, "stable", conflict, existing.c_str());
    ASSERT_TRUE(ostree_repo_commit_transaction(repo, nullptr, nullptr, &gErr)) << gErr->message;

    // Repeat before updating .version to exercise a retry after the layout was committed.
    for (int attempt = 0; attempt < 2; ++attempt) {
        SCOPED_TRACE(attempt);
        auto migrated = detail::migrateLegacyLayout(repo, dir.path(), makeConfig());
        ASSERT_TRUE(migrated) << migrated.error().message();

        g_autoptr(GHashTable) refs = nullptr;
        ASSERT_TRUE(ostree_repo_list_refs(repo, nullptr, &refs, nullptr, &gErr)) << gErr->message;
        const auto lookup = [&](const std::string &spec) {
            return static_cast<const char *>(g_hash_table_lookup(refs, spec.c_str()));
        };
        for (const auto *ref : { newRef, matching }) {
            EXPECT_EQ(lookup(ref), nullptr);
            EXPECT_STREQ(lookup(std::string("stable:") + ref), checksum.c_str());
        }
        EXPECT_STREQ(lookup(conflict), checksum.c_str());
        EXPECT_STREQ(lookup(std::string("stable:") + conflict), existing.c_str());
        for (const auto *ref : { unrelated, invalid }) {
            EXPECT_STREQ(lookup(ref), checksum.c_str());
            EXPECT_EQ(lookup(std::string("stable:") + ref), nullptr);
        }
    }
}

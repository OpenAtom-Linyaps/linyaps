// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gtest/gtest.h>

#include "common/tempdir.h"
#include "linglong/utils/cmd.h"
#include "linglong/utils/overlayfs.h"

#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace {

class OverlayFSTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        lower_dir = temp_dir.path() / "lower";
        upper_dir = temp_dir.path() / "upper";
        work_dir = temp_dir.path() / "work";
        merged_dir = temp_dir.path() / "rootfs";

        fs::create_directories(lower_dir);
        fs::create_directories(upper_dir);
        fs::create_directories(work_dir);
        fs::create_directories(merged_dir);
    }

    TempDir temp_dir;
    fs::path lower_dir;
    fs::path upper_dir;
    fs::path work_dir;
    fs::path merged_dir;
};

TEST_F(OverlayFSTest, FUSEModeEnforced)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    EXPECT_FALSE(overlay.isMounted()) << "Should not be mounted initially";

    EXPECT_EQ(overlay.getMode(), linglong::utils::OverlayMode::FUSE)
      << "FUSE mode should be enforced";
}

TEST_F(OverlayFSTest, KernelModeEnforced)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::Kernel);

    EXPECT_FALSE(overlay.isMounted()) << "Should not be mounted initially";

    EXPECT_EQ(overlay.getMode(), linglong::utils::OverlayMode::Kernel)
      << "Kernel mode should be enforced";
}

TEST_F(OverlayFSTest, IsMountedInitiallyFalse)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    EXPECT_FALSE(overlay.isMounted()) << "Should not be mounted immediately after construction";
}

TEST_F(OverlayFSTest, GetModeReturnsValidMode)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    auto mode = overlay.getMode();
    EXPECT_TRUE(mode == linglong::utils::OverlayMode::Kernel
                || mode == linglong::utils::OverlayMode::FUSE)
      << "getMode should return a valid OverlayMode";
}

TEST_F(OverlayFSTest, UnmountDoesNotCrashWhenNotMounted)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    EXPECT_FALSE(overlay.isMounted()) << "Should not be mounted initially";

    overlay.unmount();
    EXPECT_FALSE(overlay.isMounted())
      << "Should still not be mounted after unmount on unmounted OverlayFS";
}

TEST_F(OverlayFSTest, GetPathMethods)
{
    linglong::utils::OverlayFS overlay({ lower_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    EXPECT_EQ(overlay.upperDirPath(), upper_dir);
    EXPECT_EQ(overlay.mergedDirPath(), merged_dir);
}

TEST_F(OverlayFSTest, MultipleLowerDirs)
{
    fs::path lower2_dir = temp_dir.path() / "lower2";
    fs::create_directories(lower2_dir);

    linglong::utils::OverlayFS overlay({ lower_dir, lower2_dir },
                                       upper_dir,
                                       work_dir,
                                       merged_dir,
                                       linglong::utils::OverlayMode::FUSE);

    EXPECT_FALSE(overlay.isMounted()) << "Should not be mounted initially";

    auto mode = overlay.getMode();
    EXPECT_EQ(mode, linglong::utils::OverlayMode::FUSE) << "Specified mode should be preserved";
}

using linglong::utils::OverlayFS;
using linglong::utils::OverlayMode;

TEST(OverlayFSBackendTest, AutoPrefersKernelAndFallsBackToAvailableFuse)
{
    auto kernel = OverlayFS::resolveMode(OverlayMode::Kernel);
    auto fuse = OverlayFS::resolveMode(OverlayMode::FUSE);
    EXPECT_EQ(fuse.has_value(), linglong::utils::Cmd("fuse-overlayfs").exists());

    auto mode = OverlayFS::resolveMode(OverlayMode::Auto);
    ASSERT_EQ(mode.has_value(), kernel.has_value() || fuse.has_value());
    if (mode) {
        EXPECT_EQ(*mode, kernel ? OverlayMode::Kernel : OverlayMode::FUSE);
    }
    EXPECT_FALSE(OverlayFS::resolveMode(static_cast<OverlayMode>(42)));
}

TEST_F(OverlayFSTest, ReadOnlyModulesUseFirstLowerAndReleaseMount)
{
    const auto extra = temp_dir.path() / "extra";
    fs::create_directory(extra);
    std::ofstream(lower_dir / "same") << "primary";
    std::ofstream(extra / "same") << "extra";
    std::ofstream(extra / "other") << "secondary";
    {
        OverlayFS overlay({ lower_dir, extra },
                          std::nullopt,
                          std::nullopt,
                          merged_dir,
                          OverlayMode::Kernel);
        if (!overlay.mount()) {
            GTEST_SKIP() << "Read-only kernel overlay unavailable";
        }
        std::string contents;
        std::ifstream(merged_dir / "same") >> contents;
        EXPECT_EQ(contents, "primary");
        EXPECT_TRUE(fs::exists(merged_dir / "other"));
        // The runtime must be able to remount a bind in a child user namespace.
        auto options = linglong::utils::Cmd("findmnt").exec(
          { "-n", "-o", "VFS-OPTIONS", "--mountpoint", merged_dir.string() });
        ASSERT_TRUE(options.has_value()) << options.error().message();
        EXPECT_EQ(options->find("rw"), 0U) << *options;
        EXPECT_FALSE(std::ofstream(merged_dir / "new").is_open());
    }
    EXPECT_TRUE(fs::is_empty(merged_dir));
    EXPECT_TRUE(fs::exists(extra / "other"));
}

TEST_F(OverlayFSTest, FuseModuleMountIsolatesWritesAndReleasesScratchSpace)
{
    const auto extra = temp_dir.path() / "extra";
    fs::create_directory(extra);
    std::ofstream(lower_dir / "same") << "primary";
    std::ofstream(extra / "same") << "extra";
    std::ofstream(extra / "other") << "secondary";
    {
        OverlayFS overlay({ lower_dir, extra },
                          std::nullopt,
                          std::nullopt,
                          merged_dir,
                          OverlayMode::FUSE);
        if (!overlay.mount()) {
            GTEST_SKIP() << "FUSE overlay unavailable";
        }
        std::string contents;
        std::ifstream(merged_dir / "same") >> contents;
        EXPECT_EQ(contents, "primary");
        EXPECT_TRUE(fs::exists(merged_dir / "other"));
        // fuse-overlayfs 0.3 ignores ro. Its temporary upper must isolate any writes.
        std::ofstream(merged_dir / "new") << "temporary";
        std::ofstream(merged_dir / "same") << "changed";
    }
    EXPECT_TRUE(fs::is_empty(merged_dir));
    for (const auto &dir : { lower_dir, extra }) {
        EXPECT_FALSE(fs::exists(dir / "new"));
        std::string contents;
        std::ifstream(dir / "same") >> contents;
        EXPECT_EQ(contents, dir == lower_dir ? "primary" : "extra");
    }
}

} // namespace

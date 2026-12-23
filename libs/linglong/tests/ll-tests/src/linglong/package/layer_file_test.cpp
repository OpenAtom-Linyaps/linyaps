// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "common/tempdir.h"
#include "linglong/package/layer_file.h"

#include <QByteArray>
#include <QDataStream>
#include <QFile>
#include <QIODevice>
#include <QSharedPointer>

#include <cstdint>
#include <filesystem>
#include <fstream>

#include <fcntl.h>

using namespace linglong::package;

namespace {

constexpr auto VALID_META_JSON = R"({"info":{"id":"com.example.App"},"version":"1"})";

// Builds a layer archive on disk: magic number + meta size + meta JSON bytes.
void writeLayerArchive(const std::filesystem::path &path, const QByteArray &metaJson)
{
    QFile file(QString::fromStdString(path.string()));
    file.open(QIODevice::WriteOnly);
    file.write(magicNumber());

    QByteArray sizeBytes;
    QDataStream sizeStream(&sizeBytes, QIODevice::WriteOnly);
    sizeStream.setByteOrder(QDataStream::LittleEndian);
    sizeStream << quint32(metaJson.size());

    file.write(sizeBytes);
    file.write(metaJson);
    file.close();
}

// Writes a header that declares the full metadata size while only a prefix of
// that payload reaches the file, producing a genuine short read.
void writeShortLayerArchive(const std::filesystem::path &path,
                            const QByteArray &declaredMetaJson,
                            const QByteArray &writtenPayload)
{
    QFile file(QString::fromStdString(path.string()));
    file.open(QIODevice::WriteOnly);
    file.write(magicNumber());

    QByteArray sizeBytes;
    QDataStream sizeStream(&sizeBytes, QIODevice::WriteOnly);
    sizeStream.setByteOrder(QDataStream::LittleEndian);
    sizeStream << quint32(declaredMetaJson.size());

    file.write(sizeBytes);
    file.write(writtenPayload);
    file.close();
}

void writeLayerPrefix(const std::filesystem::path &path,
                      quint32 metadataLength,
                      const QByteArray &metadata = QByteArray())
{
    QFile file(QString::fromStdString(path.string()));
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    ASSERT_EQ(file.write(linglong::package::magicNumber()),
              linglong::package::magicNumber().size());

    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream << metadataLength;
    ASSERT_EQ(file.write(metadata), metadata.size());
}

} // namespace

class LayerFileTest : public ::testing::Test
{
protected:
    TempDir tempDir;
};

TEST_F(LayerFileTest, MagicNumberLayout)
{
    const auto &number = magicNumber();
    EXPECT_EQ(number.size(), 40);
    EXPECT_TRUE(number.startsWith("<<< deepin linglong layer archive >>>"));
}

TEST_F(LayerFileTest, NewFromValidPathAndReadMetaInfo)
{
    auto layerPath = tempDir.path() / "app.layer";
    const auto metaJson = QByteArray(VALID_META_JSON);
    writeLayerArchive(layerPath, metaJson);

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    // binaryDataOffset reads the meta size first (uncached path)...
    auto offset = (*layer)->binaryDataOffset();
    ASSERT_TRUE(offset.has_value());
    EXPECT_EQ(*offset, magicNumber().size() + sizeof(quint32) + metaJson.size());

    // ...then metaInfo() reuses the cached length from the current position.
    auto info = (*layer)->metaInfo();
    ASSERT_TRUE(info.has_value()) << info.error().message();
    EXPECT_EQ(info->version, "1");
    EXPECT_EQ(info->info.at("id").get<std::string>(), "com.example.App");
}

TEST_F(LayerFileTest, NewFromFileDescriptor)
{
    auto layerPath = tempDir.path() / "fd.layer";
    writeLayerArchive(layerPath, QByteArray(VALID_META_JSON));

    const int fd = ::open(layerPath.c_str(), O_RDONLY);
    ASSERT_GE(fd, 0);

    auto layer = LayerFile::New(fd);
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    auto info = (*layer)->metaInfo();
    ASSERT_TRUE(info.has_value());
}

TEST_F(LayerFileTest, NewRejectsInvalidMagicNumber)
{
    auto layerPath = tempDir.path() / "invalid_magic.layer";
    QFile file(QString::fromStdString(layerPath.string()));
    file.open(QIODevice::WriteOnly);
    file.write(QByteArray(40, 'x'));
    file.close();

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_FALSE(layer.has_value());
}

TEST_F(LayerFileTest, NewFromMissingPathFails)
{
    auto layerPath = tempDir.path() / "does_not_exist.layer";
    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_FALSE(layer.has_value());
    EXPECT_NE(layer.error().message(), "");
}

TEST_F(LayerFileTest, MetaInfoRejectsInvalidJson)
{
    auto layerPath = tempDir.path() / "bad_json.layer";
    writeLayerArchive(layerPath, QByteArray("this is not json"));

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_TRUE(layer.has_value());

    auto info = (*layer)->metaInfo();
    ASSERT_FALSE(info.has_value());
}

TEST_F(LayerFileTest, MetaInfoRejectsTruncatedPayload)
{
    auto layerPath = tempDir.path() / "truncated.layer";
    const auto metaJson = QByteArray(VALID_META_JSON);
    writeShortLayerArchive(layerPath, metaJson, metaJson.left(metaJson.size() / 2));

    const auto declaredSize =
      static_cast<std::uintmax_t>(magicNumber().size() + sizeof(quint32) + metaJson.size());
    ASSERT_LT(std::filesystem::file_size(layerPath), declaredSize);

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_TRUE(layer.has_value());

    auto offset = (*layer)->binaryDataOffset();
    ASSERT_TRUE(offset.has_value());
    EXPECT_EQ(static_cast<std::uintmax_t>(*offset), declaredSize);

    auto info = (*layer)->metaInfo();
    ASSERT_FALSE(info.has_value());
}

TEST_F(LayerFileTest, MetaInfoLengthFailsOnTruncatedHeader)
{
    auto layerPath = tempDir.path() / "short_header.layer";
    QFile file(QString::fromStdString(layerPath.string()));
    file.open(QIODevice::WriteOnly);
    file.write(magicNumber());
    file.close();

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_TRUE(layer.has_value());

    auto info = (*layer)->metaInfo();
    ASSERT_FALSE(info.has_value());
}

// LayerFile instances are always opened from a raw file descriptor, so the
// underlying QFile has no file name and saveTo() reports an error.
TEST_F(LayerFileTest, SaveToFailsForDescriptorBackedFile)
{
    auto layerPath = tempDir.path() / "source.layer";
    writeLayerArchive(layerPath, QByteArray(VALID_META_JSON));

    auto layer = LayerFile::New(QString::fromStdString(layerPath.string()));
    ASSERT_TRUE(layer.has_value());

    auto dest = tempDir.path() / "copied.layer";
    auto result = (*layer)->saveTo(QString::fromStdString(dest.string()));
    ASSERT_FALSE(result.has_value());
}

TEST_F(LayerFileTest, RejectsMetadataLengthAboveLimit)
{
    const auto path = tempDir.path() / "oversized.layer";
    writeLayerPrefix(path, 16U * 1024U * 1024U + 1U);

    auto layer = linglong::package::LayerFile::New(QString::fromStdString(path.string()));
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    auto metadata = (*layer)->metaInfo();
    ASSERT_FALSE(metadata.has_value());
    EXPECT_NE(metadata.error().message().find("exceeds limit"), std::string::npos);
}

TEST_F(LayerFileTest, RejectsTruncatedMetadataBeforeParsing)
{
    const auto path = tempDir.path() / "truncated.layer";
    writeLayerPrefix(path, 32, "{}");

    auto layer = linglong::package::LayerFile::New(QString::fromStdString(path.string()));
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    auto metadata = (*layer)->metaInfo();
    ASSERT_FALSE(metadata.has_value());
    EXPECT_NE(metadata.error().message().find("truncated"), std::string::npos);
}

TEST_F(LayerFileTest, RejectsEmptyMetadata)
{
    const auto path = tempDir.path() / "empty.layer";
    writeLayerPrefix(path, 0);

    auto layer = linglong::package::LayerFile::New(QString::fromStdString(path.string()));
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    auto metadata = (*layer)->metaInfo();
    ASSERT_FALSE(metadata.has_value());
    EXPECT_NE(metadata.error().message().find("empty"), std::string::npos);
}

TEST_F(LayerFileTest, ReadsMetadataWithinLimit)
{
    const auto path = tempDir.path() / "valid.layer";
    const auto encodedMetadata = QByteArray{ "{\"info\":{},\"version\":\"1\"}" };
    writeLayerPrefix(path, static_cast<quint32>(encodedMetadata.size()), encodedMetadata);

    auto layer = linglong::package::LayerFile::New(QString::fromStdString(path.string()));
    ASSERT_TRUE(layer.has_value()) << layer.error().message();

    auto metadata = (*layer)->metaInfo();
    ASSERT_TRUE(metadata.has_value()) << metadata.error().message();
    EXPECT_EQ(metadata->version, "1");
}

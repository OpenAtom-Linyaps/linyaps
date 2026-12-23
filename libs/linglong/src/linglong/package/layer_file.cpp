/*
 * SPDX-FileCopyrightText: 2022 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/package/layer_file.h"

#include "linglong/api/types/v1/Generators.hpp" // IWYU pragma: keep
#include "linglong/api/types/v1/LayerInfo.hpp"
#include "linglong/common/error.h"
#include "linglong/common/formatter.h"
#include "linglong/utils/error/error.h"
#include "linglong/utils/log/formatter.h" // IWYU pragma: keep
#include "linglong/utils/serialize/json.h"

#include <QDataStream>
#include <QFileInfo>

#include <fcntl.h>

namespace linglong::package {

using nlohmann::json;

LayerFile::~LayerFile()
{
    if (this->cleanup) {
        this->remove();
    }
}

utils::error::Result<QSharedPointer<LayerFile>> LayerFile::New(const QString &path) noexcept
{
    LINGLONG_TRACE("install layer file from path")
    auto fd = ::open(path.toLocal8Bit(), O_RDONLY);
    if (fd < 0) {
        return LINGLONG_ERR(
          fmt::format("failed to open {}: {}", path, common::error::errorString(errno)));
    }

    return New(fd);
}

utils::error::Result<QSharedPointer<LayerFile>> LayerFile::New(int fd) noexcept
{
    LINGLONG_TRACE("install layer file from file descriptor")

    struct helper : public LayerFile
    {
    };

    auto file = QSharedPointer<helper>::create();
    if (!file) {
        return LINGLONG_ERR("failed to create LayerFile object");
    }

    if (!file->open(fd, QIODevice::ReadOnly, FileHandleFlag::AutoCloseHandle)) {
        return LINGLONG_ERR("open layer failed");
    }

    const auto &number = magicNumber();
    if (file->read(number.size()) != number) {
        return LINGLONG_ERR("invalid magic number, this is not a layer");
    }

    return file;
}

void LayerFile::setCleanStatus(bool status) noexcept
{
    this->cleanup = status;
}

utils::error::Result<api::types::v1::LayerInfo> LayerFile::metaInfo() noexcept
{
    LINGLONG_TRACE("get layer file info");

    auto ret = this->metaInfoLength();
    if (!ret) {
        return LINGLONG_ERR(ret);
    }

    // The offset describes the declared layout even if the payload is incomplete.
    if (!this->isSequential()) {
        const auto fileSize = this->size();
        const auto currentPosition = this->pos();
        if (fileSize < 0 || currentPosition < 0 || currentPosition > fileSize
            || fileSize - currentPosition < static_cast<qint64>(*ret)) {
            return LINGLONG_ERR("layer metadata is truncated");
        }
    }

    auto rawData = this->read(qint64(*ret));
    if (rawData.size() != static_cast<qint64>(*ret)) {
        return LINGLONG_ERR("layer metadata is truncated");
    }

    auto layerInfo = utils::serialize::LoadJSON<api::types::v1::LayerInfo>(rawData.data());
    if (!layerInfo) {
        return LINGLONG_ERR(layerInfo);
    }

    return layerInfo;
}

utils::error::Result<quint32> LayerFile::metaInfoLength()
{
    LINGLONG_TRACE("read meta info length");

    if (metaInfoLengthValue > 0) {
        return metaInfoLengthValue;
    }

    QDataStream layerDataStream(this);

    layerDataStream.startTransaction();
    layerDataStream.setByteOrder(QDataStream::LittleEndian);
    quint32 length{};
    layerDataStream >> length;

    if (!layerDataStream.commitTransaction()) {
        return LINGLONG_ERR("unknown error.");
    }

    if (length == 0) {
        return LINGLONG_ERR("layer metadata is empty");
    }
    if (length > maxLayerMetaInfoLength) {
        return LINGLONG_ERR(
          fmt::format("layer metadata length {} exceeds limit {}", length, maxLayerMetaInfoLength));
    }

    metaInfoLengthValue = length;
    return metaInfoLengthValue;
}

utils::error::Result<quint32> LayerFile::binaryDataOffset() noexcept
{
    LINGLONG_TRACE("get binary data offset");

    auto size = this->metaInfoLength();
    if (!size) {
        return LINGLONG_ERR(size);
    }

    const auto &number = magicNumber();
    return number.size() + *size + sizeof(quint32);
}

utils::error::Result<void> LayerFile::saveTo(const QString &destination) noexcept
{
    LINGLONG_TRACE(fmt::format("save layer file to {}", destination.toStdString()));

    if (!this->copy(destination)) {
        return LINGLONG_ERR(this->errorString().toStdString());
    }

    return LINGLONG_OK;
}

} // namespace linglong::package

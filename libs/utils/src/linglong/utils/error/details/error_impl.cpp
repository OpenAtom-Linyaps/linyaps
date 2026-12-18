/*
 * SPDX-FileCopyrightText: 2023 UnionTech Software Technology Co., Ltd.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "linglong/utils/error/details/error_impl.h"

#include <fmt/format.h>

namespace linglong::utils::error::details {

auto ErrorImpl::message() const -> std::string
{
    if (backtrace) {
        std::string msg;
        for (const ErrorImpl *err = this; err != nullptr; err = err->cause.get()) {
            if (!msg.empty()) {
                msg += "\n";
            }

            auto trace_msg = err->_trace_msg;
            if (err->_msg) {
                trace_msg += ": " + *err->_msg;
            }

            msg += fmt::format("{}:{} {}", err->_file, err->_line, trace_msg);
        }
        return msg;
    }

    // Without LINYAPS_BACKTRACE keep the message short but not opaque: the outermost
    // message names the operation that failed, the innermost one explains why.
    const ErrorImpl *outer = nullptr;
    const ErrorImpl *inner = nullptr;
    for (const ErrorImpl *err = this; err != nullptr; err = err->cause.get()) {
        if (!err->_msg) {
            continue;
        }

        if (outer == nullptr) {
            outer = err;
        }
        inner = err;
    }

    if (outer == nullptr) {
        return {};
    }

    std::string msg = *outer->_msg;
    if (inner != outer && *inner->_msg != *outer->_msg) {
        msg += ": " + *inner->_msg;
    }

    return msg;
}

} // namespace linglong::utils::error::details

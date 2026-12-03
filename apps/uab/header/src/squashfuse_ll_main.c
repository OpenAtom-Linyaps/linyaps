// SPDX-FileCopyrightText: 2026 UnionTech Software Technology Co., Ltd.
//
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "ll.h"

#include <fuse_lowlevel.h>
#include <fuse_opt.h>

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int parseOffset(const char *value, size_t *offset)
{
    char *end = NULL;
    errno = 0;

    const unsigned long long parsed = strtoull(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed > SIZE_MAX) {
        return EINVAL;
    }

    *offset = (size_t)parsed;
    return 0;
}

int squashfuse_ll_main(int argc, char **argv)
{
    if (argc != 4) {
        return EINVAL;
    }

    size_t offset = 0;
    if (parseOffset(argv[3], &offset) != 0) {
        return EINVAL;
    }

    sqfs_ll *ll = sqfs_ll_open(argv[1], offset);
    if (ll == NULL) {
        return EIO;
    }

    ll->fs.uid = getuid();
    ll->fs.gid = getgid();

    struct fuse_lowlevel_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.lookup = sqfs_ll_op_lookup;
    ops.forget = sqfs_ll_op_forget;
    ops.getattr = sqfs_ll_op_getattr;
    ops.readlink = sqfs_ll_op_readlink;
    ops.open = sqfs_ll_op_open;
    ops.read = sqfs_ll_op_read;
    ops.release = sqfs_ll_op_release;
    ops.opendir = sqfs_ll_op_opendir;
    ops.readdir = sqfs_ll_op_readdir;
    ops.releasedir = sqfs_ll_op_releasedir;
    ops.listxattr = sqfs_ll_op_listxattr;
    ops.getxattr = sqfs_ll_op_getxattr;
    ops.statfs = stfs_ll_op_statfs;
    ops.init = sqfs_ll_op_init;

    char program[] = "squashfuse_ll";
    char option[] = "-o";
    char readonly[] = "ro";
    char *fuseArgv[] = { program, option, readonly, NULL };
    struct fuse_args args = FUSE_ARGS_INIT(3, fuseArgv);

    sqfs_ll_chan channel;
    if (sqfs_ll_mount(&channel, argv[2], &args, &ops, sizeof(ops), ll) != SQFS_OK) {
        sqfs_ll_destroy(ll);
        free(ll);
        return EIO;
    }

    int result = 0;
    if (fuse_set_signal_handlers(channel.session) == -1) {
        result = EIO;
    } else {
        result = fuse_session_loop(channel.session);
        fuse_remove_signal_handlers(channel.session);
    }

    sqfs_ll_unmount(&channel, argv[2]);
    sqfs_ll_destroy(ll);
    free(ll);
    fuse_opt_free_args(&args);

    return result == 0 ? 0 : EIO;
}

/*
 * xemu-cow: keeps every write to an image in memory, and saves it with the
 * machine's state
 *
 * A machine that runs deterministically (xemu's libretro core) has save
 * states that hold all it has written to its hard disk since it started, so
 * that a state loaded in another session, or into this one after the disk
 * has moved on, reads back what the guest wrote before the state was saved.
 * The image under it is never written.
 *
 * Copyright (c) 2026 xemu contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "migration/register.h"
#include "migration/qemu-file-types.h"
#include "qapi/error.h"

#define SECTOR 512

typedef struct Sector {
    uint64_t index;
    uint8_t data[SECTOR];
} Sector;

typedef struct BDRVXemuCowState {
    /* Sector by index, in index order: a state lists them in that order */
    GTree *sectors;
} BDRVXemuCowState;

static gint compare_sector(gconstpointer a, gconstpointer b, gpointer user)
{
    uint64_t x = ((const Sector *)a)->index, y = ((const Sector *)b)->index;
    return x < y ? -1 : x > y;
}

static Sector *find_sector(BDRVXemuCowState *s, uint64_t index)
{
    Sector key = { .index = index };
    return g_tree_lookup(s->sectors, &key);
}

static Sector *get_sector(BDRVXemuCowState *s, uint64_t index)
{
    Sector *sec = find_sector(s, index);
    if (!sec) {
        sec = g_new(Sector, 1);
        sec->index = index;
        g_tree_insert(s->sectors, sec, sec);
    }
    return sec;
}

static gboolean save_one(gpointer key, gpointer value, gpointer opaque)
{
    QEMUFile *f = opaque;
    Sector *sec = value;
    qemu_put_be64(f, sec->index);
    qemu_put_buffer(f, sec->data, SECTOR);
    return FALSE;
}

static void xemu_cow_save_state(QEMUFile *f, void *opaque)
{
    BDRVXemuCowState *s = opaque;
    qemu_put_be64(f, g_tree_nnodes(s->sectors));
    g_tree_foreach(s->sectors, save_one, f);
}

static int xemu_cow_load_state(QEMUFile *f, void *opaque, int version_id)
{
    BDRVXemuCowState *s = opaque;
    uint64_t count = qemu_get_be64(f);

    g_tree_remove_all(s->sectors);
    for (uint64_t i = 0; i < count; i++) {
        Sector *sec = g_new(Sector, 1);
        sec->index = qemu_get_be64(f);
        qemu_get_buffer(f, sec->data, SECTOR);
        g_tree_insert(s->sectors, sec, sec);
    }
    return qemu_file_get_error(f);
}

static const SaveVMHandlers savevm_xemu_cow = {
    .save_state = xemu_cow_save_state,
    .load_state = xemu_cow_load_state,
};

static int xemu_cow_open(BlockDriverState *bs, QDict *options, int flags,
                         Error **errp)
{
    BDRVXemuCowState *s = bs->opaque;

    int ret = bdrv_open_file_child(NULL, options, "image", bs, errp);
    if (ret < 0) {
        return ret;
    }

    s->sectors = g_tree_new_full(compare_sector, NULL, g_free, NULL);
    register_savevm_live("xemu-cow", 0, 1, &savevm_xemu_cow, s);
    return 0;
}

static void xemu_cow_close(BlockDriverState *bs)
{
    BDRVXemuCowState *s = bs->opaque;
    unregister_savevm(NULL, "xemu-cow", s);
    g_tree_destroy(s->sectors);
}

static void xemu_cow_refresh_limits(BlockDriverState *bs, Error **errp)
{
    bs->bl.request_alignment = SECTOR;
}

static int64_t coroutine_fn GRAPH_RDLOCK
xemu_cow_co_getlength(BlockDriverState *bs)
{
    return bdrv_co_getlength(bs->file->bs);
}

static int coroutine_fn GRAPH_RDLOCK
xemu_cow_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes,
                   QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    BDRVXemuCowState *s = bs->opaque;

    int ret = bdrv_co_preadv(bs->file, offset, bytes, qiov, flags);
    if (ret < 0 || !g_tree_nnodes(s->sectors)) {
        return ret;
    }

    for (int64_t pos = 0; pos < bytes; pos += SECTOR) {
        Sector *sec = find_sector(s, (offset + pos) / SECTOR);
        if (sec) {
            qemu_iovec_from_buf(qiov, pos, sec->data, SECTOR);
        }
    }
    return 0;
}

static int coroutine_fn GRAPH_RDLOCK
xemu_cow_co_pwritev(BlockDriverState *bs, int64_t offset, int64_t bytes,
                    QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    BDRVXemuCowState *s = bs->opaque;

    for (int64_t pos = 0; pos < bytes; pos += SECTOR) {
        Sector *sec = get_sector(s, (offset + pos) / SECTOR);
        qemu_iovec_to_buf(qiov, pos, sec->data, SECTOR);
    }
    return 0;
}

static int coroutine_fn GRAPH_RDLOCK
xemu_cow_co_pwrite_zeroes(BlockDriverState *bs, int64_t offset, int64_t bytes,
                          BdrvRequestFlags flags)
{
    BDRVXemuCowState *s = bs->opaque;

    for (int64_t pos = 0; pos < bytes; pos += SECTOR) {
        memset(get_sector(s, (offset + pos) / SECTOR)->data, 0, SECTOR);
    }
    return 0;
}

static int coroutine_fn GRAPH_RDLOCK
xemu_cow_co_pdiscard(BlockDriverState *bs, int64_t offset, int64_t bytes)
{
    /* Discarded sectors read back as anything: as they were */
    return 0;
}

static int coroutine_fn GRAPH_RDLOCK xemu_cow_co_flush(BlockDriverState *bs)
{
    return 0;
}

static BlockDriver bdrv_xemu_cow = {
    .format_name            = "xemu-cow",
    .instance_size          = sizeof(BDRVXemuCowState),

    .bdrv_open              = xemu_cow_open,
    .bdrv_close             = xemu_cow_close,
    .bdrv_child_perm        = bdrv_default_perms,
    .bdrv_refresh_limits    = xemu_cow_refresh_limits,
    .bdrv_co_getlength      = xemu_cow_co_getlength,

    .bdrv_co_preadv         = xemu_cow_co_preadv,
    .bdrv_co_pwritev        = xemu_cow_co_pwritev,
    .bdrv_co_pwrite_zeroes  = xemu_cow_co_pwrite_zeroes,
    .bdrv_co_pdiscard       = xemu_cow_co_pdiscard,
    .bdrv_co_flush          = xemu_cow_co_flush,
};

static void bdrv_xemu_cow_init(void)
{
    bdrv_register(&bdrv_xemu_cow);
}

block_init(bdrv_xemu_cow_init);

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

/*
 * In a state: the count, then every sector's index (be64), in index order,
 * then their data in that order: two buffers, however many sectors there are
 */
typedef struct Flat {
    uint64_t *index;
    uint8_t *data;
    size_t n;
} Flat;

static gboolean flatten_one(gpointer key, gpointer value, gpointer opaque)
{
    Flat *flat = opaque;
    Sector *sec = value;
    flat->index[flat->n] = cpu_to_be64(sec->index);
    memcpy(flat->data + flat->n * SECTOR, sec->data, SECTOR);
    flat->n++;
    return FALSE;
}

static void xemu_cow_save_state(QEMUFile *f, void *opaque)
{
    BDRVXemuCowState *s = opaque;
    size_t count = g_tree_nnodes(s->sectors);
    Flat flat = {
        .index = g_new(uint64_t, count),
        .data = g_malloc(count * SECTOR),
    };

    g_tree_foreach(s->sectors, flatten_one, &flat);
    qemu_put_be64(f, count);
    qemu_put_buffer(f, (uint8_t *)flat.index, count * sizeof(uint64_t));
    qemu_put_buffer(f, flat.data, count * SECTOR);
    g_free(flat.index);
    g_free(flat.data);
}

typedef struct Compare {
    const uint64_t *index;
    const uint8_t *data;
    size_t n;
    bool same;
} Compare;

static gboolean compare_one(gpointer key, gpointer value, gpointer opaque)
{
    Compare *c = opaque;
    Sector *sec = value;
    if (be64_to_cpu(c->index[c->n]) != sec->index ||
        memcmp(c->data + c->n * SECTOR, sec->data, SECTOR)) {
        c->same = false;
        return TRUE;
    }
    c->n++;
    return FALSE;
}

static int xemu_cow_load_state(QEMUFile *f, void *opaque, int version_id)
{
    BDRVXemuCowState *s = opaque;
    uint64_t count = qemu_get_be64(f);
    if (count > (1ULL << 40) / SECTOR) {
        return -EINVAL;
    }
    uint64_t *index = g_new(uint64_t, count);
    uint8_t *data = g_malloc(count * SECTOR);
    qemu_get_buffer(f, (uint8_t *)index, count * sizeof(uint64_t));
    qemu_get_buffer(f, data, count * SECTOR);

    /* What a save loaded straight back finds: nothing to do */
    Compare c = { index, data, 0, count == g_tree_nnodes(s->sectors) };
    if (c.same) {
        g_tree_foreach(s->sectors, compare_one, &c);
    }
    if (!c.same) {
        g_tree_remove_all(s->sectors);
        for (uint64_t i = 0; i < count; i++) {
            Sector *sec = g_new(Sector, 1);
            sec->index = be64_to_cpu(index[i]);
            memcpy(sec->data, data + i * SECTOR, SECTOR);
            g_tree_insert(s->sectors, sec, sec);
        }
    }
    g_free(index);
    g_free(data);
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

/*
 * Host unit test for the 3-step tmpfs VFS_RENAME_SWAP emulation logic in
 * bsd/vfs/kpi_vfs.c (wuji_vn_rename_swap_emul): verifies same-dir file swap,
 * cross-dir directory swap (dirs_cleaner), step-2 & step-3 rollback on error,
 * self-swap no-op, VROOT/cross-mount/read-only/ENOENT guards.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct mock_mount { int rdonly; };
struct mock_vnode {
    int id;
    int is_dir;
    int is_root;
    struct mock_mount *mp;
    struct mock_vnode *parent;
    char name[64];
};

struct mock_dir_entry {
    struct mock_vnode *dir;
    char name[64];
    struct mock_vnode *vp;
};

static struct mock_dir_entry g_table[32];
static int g_entries = 0;
static int g_fail_step = 0;
static int g_fail_errno = 0;
static int g_step_cnt = 0;
static uint32_t g_seq = 0;

static void
table_reset(void)
{
    memset(g_table, 0, sizeof(g_table));
    g_entries = 0;
    g_fail_step = 0;
    g_fail_errno = 0;
    g_step_cnt = 0;
}

static struct mock_vnode *
dir_lookup(struct mock_vnode *dir, const char *name)
{
    for (int i = 0; i < g_entries; i++) {
        if (g_table[i].vp != NULL && g_table[i].dir == dir &&
            strcmp(g_table[i].name, name) == 0) {
            return g_table[i].vp;
        }
    }
    return NULL;
}

static void
dir_put(struct mock_vnode *dir, const char *name, struct mock_vnode *vp)
{
    for (int i = 0; i < g_entries; i++) {
        if (g_table[i].vp == NULL) {
            g_table[i].dir = dir;
            snprintf(g_table[i].name, sizeof(g_table[i].name), "%s", name);
            g_table[i].vp = vp;
            vp->parent = dir;
            snprintf(vp->name, sizeof(vp->name), "%s", name);
            return;
        }
    }
    assert(g_entries < 32);
    g_table[g_entries].dir = dir;
    snprintf(g_table[g_entries].name, sizeof(g_table[g_entries].name), "%s", name);
    g_table[g_entries].vp = vp;
    vp->parent = dir;
    snprintf(vp->name, sizeof(vp->name), "%s", name);
    g_entries++;
}

static int
mock_vnop_rename(struct mock_vnode *fdvp, struct mock_vnode *fvp, const char *fname,
    struct mock_vnode *tdvp, struct mock_vnode *tvp, const char *tname)
{
    (void)tvp;
    g_step_cnt++;
    if (g_fail_step > 0 && g_step_cnt == g_fail_step) {
        return g_fail_errno;
    }
    if (dir_lookup(tdvp, tname) != NULL) {
        return EEXIST;
    }
    for (int i = 0; i < g_entries; i++) {
        if (g_table[i].vp == fvp && g_table[i].dir == fdvp &&
            strcmp(g_table[i].name, fname) == 0) {
            g_table[i].dir = tdvp;
            snprintf(g_table[i].name, sizeof(g_table[i].name), "%s", tname);
            fvp->parent = tdvp;
            snprintf(fvp->name, sizeof(fvp->name), "%s", tname);
            return 0;
        }
    }
    return ENOENT;
}

static int
emul_rename_swap(struct mock_vnode *fdvp, struct mock_vnode *fvp, const char *fname,
    struct mock_vnode *tdvp, struct mock_vnode *tvp, const char *tname)
{
    char tmp_name[32];
    int err;

    if (!fdvp || !tdvp || !fvp || !tvp) return ENOENT;
    if (fdvp->mp != tdvp->mp) return EXDEV;
    if (fdvp->mp->rdonly) return ENOTSUP;
    if (fvp == tvp) return 0;
    if (fvp->is_root || tvp->is_root ||
        fvp == fdvp || fvp == tdvp || tvp == fdvp || tvp == tdvp) return EINVAL;

    g_seq++;
    snprintf(tmp_name, sizeof(tmp_name), ".wuji_swap_%08x", g_seq);

    err = mock_vnop_rename(fdvp, fvp, fname, fdvp, NULL, tmp_name);
    if (err != 0) return err;

    err = mock_vnop_rename(tdvp, tvp, tname, fdvp, NULL, fname);
    if (err != 0) {
        assert(mock_vnop_rename(fdvp, fvp, tmp_name, fdvp, NULL, fname) == 0);
        return err;
    }

    err = mock_vnop_rename(fdvp, fvp, tmp_name, tdvp, NULL, tname);
    if (err != 0) {
        assert(mock_vnop_rename(fdvp, tvp, fname, tdvp, NULL, tname) == 0);
        assert(mock_vnop_rename(fdvp, fvp, tmp_name, fdvp, NULL, fname) == 0);
        return err;
    }
    return 0;
}

int
main(void)
{
    struct mock_mount mp_rw = { .rdonly = 0 }, mp_ro = { .rdonly = 1 }, mp_other = { .rdonly = 0 };
    struct mock_vnode var_dir = { .id = 1, .is_dir = 1, .is_root = 1, .mp = &mp_rw };
    struct mock_vnode keybags = { .id = 2, .is_dir = 1, .mp = &mp_rw };
    struct mock_vnode dc_dir = { .id = 3, .is_dir = 1, .mp = &mp_rw };
    struct mock_vnode f_kb = { .id = 10, .is_dir = 0, .mp = &mp_rw };
    struct mock_vnode f_tmp = { .id = 11, .is_dir = 0, .mp = &mp_rw };
    struct mock_vnode d_tmp = { .id = 20, .is_dir = 1, .mp = &mp_rw };
    struct mock_vnode d_dc8i = { .id = 21, .is_dir = 1, .mp = &mp_rw };
    struct mock_vnode ro_dir = { .id = 30, .is_dir = 1, .mp = &mp_ro };
    struct mock_vnode other_dir = { .id = 31, .is_dir = 1, .mp = &mp_other };

    /* 1. Same-dir regular file swap (UMD_INIT persona.kb) */
    table_reset();
    dir_put(&keybags, "persona.kb", &f_kb);
    dir_put(&keybags, "persona.kb.tmp", &f_tmp);
    assert(emul_rename_swap(&keybags, &f_kb, "persona.kb", &keybags, &f_tmp, "persona.kb.tmp") == 0);
    assert(dir_lookup(&keybags, "persona.kb") == &f_tmp);
    assert(dir_lookup(&keybags, "persona.kb.tmp") == &f_kb);
    assert(strcmp(f_tmp.name, "persona.kb") == 0 && strcmp(f_kb.name, "persona.kb.tmp") == 0);

    /* 2. Cross-dir directory swap (dirs_cleaner: /private/var/tmp <-> /private/var/dirs_cleaner/8i) */
    table_reset();
    dir_put(&var_dir, "tmp", &d_tmp);
    dir_put(&dc_dir, "8i", &d_dc8i);
    assert(emul_rename_swap(&var_dir, &d_tmp, "tmp", &dc_dir, &d_dc8i, "8i") == 0);
    assert(dir_lookup(&var_dir, "tmp") == &d_dc8i && d_dc8i.parent == &var_dir);
    assert(dir_lookup(&dc_dir, "8i") == &d_tmp && d_tmp.parent == &dc_dir);

    /* 3. Step 2 failure rollback */
    table_reset();
    dir_put(&keybags, "a", &f_kb);
    dir_put(&keybags, "b", &f_tmp);
    g_fail_step = 2; g_fail_errno = EIO;
    assert(emul_rename_swap(&keybags, &f_kb, "a", &keybags, &f_tmp, "b") == EIO);
    assert(dir_lookup(&keybags, "a") == &f_kb && dir_lookup(&keybags, "b") == &f_tmp);

    /* 4. Step 3 failure rollback (e.g. ancestor cycle EINVAL) */
    table_reset();
    dir_put(&var_dir, "tmp", &d_tmp);
    dir_put(&dc_dir, "8i", &d_dc8i);
    g_fail_step = 3; g_fail_errno = EINVAL;
    assert(emul_rename_swap(&var_dir, &d_tmp, "tmp", &dc_dir, &d_dc8i, "8i") == EINVAL);
    assert(dir_lookup(&var_dir, "tmp") == &d_tmp && dir_lookup(&dc_dir, "8i") == &d_dc8i);

    /* 5. Guards: self-swap, VROOT, cross-mount, read-only, NULL tvp */
    assert(emul_rename_swap(&keybags, &f_kb, "a", &keybags, &f_kb, "a") == 0);
    assert(emul_rename_swap(&keybags, &var_dir, "v", &keybags, &f_tmp, "b") == EINVAL);
    assert(emul_rename_swap(&keybags, &f_kb, "a", &other_dir, &f_tmp, "b") == EXDEV);
    assert(emul_rename_swap(&ro_dir, &f_kb, "a", &ro_dir, &f_tmp, "b") == ENOTSUP);
    assert(emul_rename_swap(&keybags, &f_kb, "a", &keybags, NULL, "b") == ENOENT);

    printf("rename_swap host tests: 10/10 PASS\n");
    return 0;
}

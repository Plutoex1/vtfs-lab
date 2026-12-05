#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>

#define VTFS_MAGIC 0x76544653
#define VTFS_ROOT_INO 1000

static const char *const vtfs_names[] = { "test.txt", "new_file.txt" };

struct vtfs_state {
    umode_t modes[ARRAY_SIZE(vtfs_names)];
};

static const struct inode_operations vtfs_dir_inode_ops;
static const struct file_operations vtfs_dir_file_ops;
static const struct file_operations vtfs_empty_file_ops = {
    .owner = THIS_MODULE,
};

static int vtfs_file_slot(const struct inode *parent, const struct dentry *child)
{
    int slot;

    if (parent->i_ino != VTFS_ROOT_INO)
        return -ENOENT;

    for (slot = 0; slot < ARRAY_SIZE(vtfs_names); slot++) {
        if (!strcmp(child->d_name.name, vtfs_names[slot]))
            return slot;
    }

    return -ENOENT;
}

static struct inode *vtfs_child_inode(struct inode *parent, umode_t mode,
                                     unsigned long ino)
{
    struct inode *inode = new_inode(parent->i_sb);

    if (!inode)
        return NULL;

    inode_init_owner(&nop_mnt_idmap, inode, parent, mode);
    inode->i_uid = parent->i_uid;
    inode->i_gid = parent->i_gid;
    inode->i_ino = ino;
    simple_inode_init_ts(inode);

    if (S_ISDIR(mode)) {
        set_nlink(inode, 2);
        inode->i_op = &vtfs_dir_inode_ops;
        inode->i_fop = &vtfs_dir_file_ops;
    } else {
        inode->i_fop = &vtfs_empty_file_ops;
    }

    return inode;
}

static int vtfs_iterate(struct file *file, struct dir_context *ctx)
{
    struct inode *dir = file_inode(file);
    struct vtfs_state *state = dir->i_sb->s_fs_info;

    if (!dir_emit_dots(file, ctx) || dir->i_ino != VTFS_ROOT_INO)
        return 0;

    if (ctx->pos == 2) {
        if (!dir_emit(ctx, "dir", 3, 1002, DT_DIR))
            return 0;
        ctx->pos++;
    }

    while (ctx->pos < 3 + ARRAY_SIZE(vtfs_names)) {
        int slot = ctx->pos - 3;
        const char *name = vtfs_names[slot];

        if (state->modes[slot] &&
            !dir_emit(ctx, name, strlen(name), 1001 + 2 * slot, DT_REG))
            return 0;

        ctx->pos++;
    }

    return 0;
}

static const struct file_operations vtfs_dir_file_ops = {
    .iterate_shared = vtfs_iterate,
};

static struct dentry *vtfs_lookup(struct inode *parent, struct dentry *child,
                                 unsigned int flags)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct inode *inode;
    int slot = vtfs_file_slot(parent, child);

    if (parent->i_ino == VTFS_ROOT_INO && !strcmp(child->d_name.name, "dir")) {
        inode = vtfs_child_inode(parent, S_IFDIR | 0755, 1002);
    } else if (slot >= 0 && state->modes[slot]) {
        inode = vtfs_child_inode(parent, state->modes[slot], 1001 + 2 * slot);
    } else {
        d_add(child, NULL);
        return NULL;
    }

    if (!inode)
        return ERR_PTR(-ENOMEM);

    d_add(child, inode);
    return NULL;
}

static int vtfs_create(struct mnt_idmap *idmap, struct inode *parent,
                       struct dentry *child, umode_t mode, bool excl)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct inode *inode;
    int slot = vtfs_file_slot(parent, child);

    if (slot < 0)
        return slot;
    if (state->modes[slot])
        return -EEXIST;

    mode = S_IFREG | (mode & 0777);
    inode = vtfs_child_inode(parent, mode, 1001 + 2 * slot);
    if (!inode)
        return -ENOMEM;

    state->modes[slot] = mode;
    d_instantiate(child, inode);
    return 0;
}

static int vtfs_unlink(struct inode *parent, struct dentry *child)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    int slot = vtfs_file_slot(parent, child);

    if (slot < 0 || !state->modes[slot])
        return -ENOENT;

    state->modes[slot] = 0;
    __simple_unlink(parent, child);
    return 0;
}

static const struct inode_operations vtfs_dir_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
};

static int vtfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
    struct inode *root;
    struct vtfs_state *state;

    state = kzalloc(sizeof(*state), GFP_KERNEL);
    if (!state)
        return -ENOMEM;

    state->modes[0] = S_IFREG | 0644;
    sb->s_fs_info = state;

    sb->s_magic = VTFS_MAGIC;
    sb->s_maxbytes = MAX_LFS_FILESIZE;

    root = new_inode(sb);
    if (!root)
        return -ENOMEM;

    inode_init_owner(&nop_mnt_idmap, root, NULL, S_IFDIR | 0755);
    root->i_ino = VTFS_ROOT_INO;
    set_nlink(root, 2);
    root->i_op = &vtfs_dir_inode_ops;
    root->i_fop = &vtfs_dir_file_ops;

    sb->s_root = d_make_root(root);
    if (!sb->s_root)
        return -ENOMEM;

    return 0;
}

static int vtfs_get_tree(struct fs_context *fc)
{
    return get_tree_nodev(fc, vtfs_fill_super);
}

static const struct fs_context_operations vtfs_context_ops = {
    .get_tree = vtfs_get_tree,
};

static int vtfs_init_fs_context(struct fs_context *fc)
{
    fc->ops = &vtfs_context_ops;
    return 0;
}

static void vtfs_kill_sb(struct super_block *sb)
{
    struct vtfs_state *state = sb->s_fs_info;

    kill_anon_super(sb);
    kfree(state);
}

static struct file_system_type vtfs_type = {
    .owner = THIS_MODULE,
    .name = "vtfs",
    .init_fs_context = vtfs_init_fs_context,
    .kill_sb = vtfs_kill_sb,
};

static int __init vtfs_init(void)
{
    return register_filesystem(&vtfs_type);
}

static void __exit vtfs_exit(void)
{
    unregister_filesystem(&vtfs_type);
}

module_init(vtfs_init);
module_exit(vtfs_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("VTFS learning filesystem");

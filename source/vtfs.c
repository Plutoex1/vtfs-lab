#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/module.h>

#define VTFS_MAGIC 0x76544653
#define VTFS_ROOT_INO 1000

static const struct inode_operations vtfs_dir_inode_ops;

static int vtfs_iterate(struct file *file, struct dir_context *ctx)
{
    if (!dir_emit_dots(file, ctx))
        return 0;

    if (file_inode(file)->i_ino != VTFS_ROOT_INO)
        return 0;

    if (ctx->pos == 2) {
        if (!dir_emit(ctx, "test.txt", 8, 1001, DT_REG))
            return 0;
        ctx->pos++;
    }

    if (ctx->pos == 3 && dir_emit(ctx, "dir", 3, 1002, DT_DIR))
        ctx->pos++;

    return 0;
}

static const struct file_operations vtfs_dir_file_ops = {
    .iterate_shared = vtfs_iterate,
};

static struct dentry *vtfs_lookup(struct inode *parent, struct dentry *child,
                                 unsigned int flags)
{
    struct inode *inode;
    const char *name = child->d_name.name;
    umode_t mode;
    unsigned long ino;

    if (parent->i_ino == VTFS_ROOT_INO && !strcmp(name, "test.txt")) {
        mode = S_IFREG | 0644;
        ino = 1001;
    } else if (parent->i_ino == VTFS_ROOT_INO && !strcmp(name, "dir")) {
        mode = S_IFDIR | 0755;
        ino = 1002;
    } else {
        d_add(child, NULL);
        return NULL;
    }

    inode = new_inode(parent->i_sb);
    if (!inode)
        return ERR_PTR(-ENOMEM);

    inode_init_owner(&nop_mnt_idmap, inode, parent, mode);
    inode->i_ino = ino;

    if (S_ISDIR(mode)) {
        set_nlink(inode, 2);
        inode->i_op = &vtfs_dir_inode_ops;
        inode->i_fop = &vtfs_dir_file_ops;
    }

    d_add(child, inode);
    return NULL;
}

static const struct inode_operations vtfs_dir_inode_ops = {
    .lookup = vtfs_lookup,
};

static int vtfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
    struct inode *root;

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

static struct file_system_type vtfs_type = {
    .owner = THIS_MODULE,
    .name = "vtfs",
    .init_fs_context = vtfs_init_fs_context,
    .kill_sb = kill_anon_super,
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

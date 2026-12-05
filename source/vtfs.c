#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/limits.h>

#define VTFS_MAGIC 0x76544653
#define VTFS_ROOT_INO 1000

struct vtfs_entry {
    struct list_head link;
    struct inode *inode;
    char name[NAME_MAX + 1];
};

struct vtfs_state {
    struct list_head entries;
    unsigned long next_ino;
};

static const struct inode_operations vtfs_dir_inode_ops;
static const struct file_operations vtfs_dir_file_ops;
static const struct file_operations vtfs_empty_file_ops = {
    .owner = THIS_MODULE,
};

static struct inode *vtfs_child_inode(struct inode *parent, umode_t mode,
                                     unsigned long ino)
{
    struct inode *inode = new_inode(parent->i_sb);

    if (!inode)
        return NULL;

    inode_init_owner(&nop_mnt_idmap, inode, parent, mode);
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

static struct vtfs_entry *vtfs_find(struct vtfs_state *state, const char *name)
{
    struct vtfs_entry *entry;

    list_for_each_entry(entry, &state->entries, link) {
        if (!strcmp(entry->name, name))
            return entry;
    }
    return NULL;
}

static struct inode *vtfs_add_file(struct inode *parent, const char *name,
                                  umode_t mode, unsigned long ino)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;

    entry = kmalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return ERR_PTR(-ENOMEM);

    if (strscpy(entry->name, name, sizeof(entry->name)) < 0) {
        kfree(entry);
        return ERR_PTR(-ENAMETOOLONG);
    }

    entry->inode = vtfs_child_inode(parent, mode, ino);
    if (!entry->inode) {
        kfree(entry);
        return ERR_PTR(-ENOMEM);
    }

    list_add_tail(&entry->link, &state->entries);
    return entry->inode;
}

static void vtfs_drop_entry(struct vtfs_entry *entry)
{
    list_del(&entry->link);
    iput(entry->inode);
    kfree(entry);
}

static int vtfs_iterate(struct file *file, struct dir_context *ctx)
{
    struct inode *dir = file_inode(file);
    struct vtfs_state *state = dir->i_sb->s_fs_info;
    struct vtfs_entry *entry;

    if (!dir_emit_dots(file, ctx) || dir->i_ino != VTFS_ROOT_INO)
        return 0;

    if (ctx->pos == 2) {
        if (!dir_emit(ctx, "dir", 3, 1002, DT_DIR))
            return 0;
        ctx->pos = 1001;
    }

    list_for_each_entry(entry, &state->entries, link) {
        unsigned long ino = entry->inode->i_ino;

        if (ino < ctx->pos)
            continue;
        if (!dir_emit(ctx, entry->name, strlen(entry->name), ino, DT_REG))
            return 0;
        ctx->pos = ino + 1;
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
    struct inode *inode = NULL;
    struct vtfs_entry *entry;
    const char *name = child->d_name.name;

    if (parent->i_ino == VTFS_ROOT_INO) {
        if (!strcmp(name, "dir")) {
            inode = vtfs_child_inode(parent, S_IFDIR | 0755, 1002);
            if (!inode)
                return ERR_PTR(-ENOMEM);
        } else {
            entry = vtfs_find(state, name);
            if (entry) {
                inode = entry->inode;
                ihold(inode);
            }
        }
    }

    d_add(child, inode);
    return NULL;
}

static int vtfs_create(struct mnt_idmap *idmap, struct inode *parent,
                       struct dentry *child, umode_t mode, bool excl)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    const char *name = child->d_name.name;
    struct inode *inode;

    if (parent->i_ino != VTFS_ROOT_INO)
        return -EOPNOTSUPP;
    if (!strcmp(name, "dir") || vtfs_find(state, name))
        return -EEXIST;

    inode = vtfs_add_file(parent, name, S_IFREG | mode, state->next_ino);
    if (IS_ERR(inode))
        return PTR_ERR(inode);

    state->next_ino++;
    ihold(inode);
    d_instantiate(child, inode);
    return 0;
}

static int vtfs_unlink(struct inode *parent, struct dentry *child)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;

    if (parent->i_ino != VTFS_ROOT_INO)
        return -ENOENT;

    entry = vtfs_find(state, child->d_name.name);
    if (!entry)
        return -ENOENT;

    __simple_unlink(parent, child);
    vtfs_drop_entry(entry);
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
    struct inode *test_inode;

    state = kzalloc(sizeof(*state), GFP_KERNEL);
    if (!state)
        return -ENOMEM;

    INIT_LIST_HEAD(&state->entries);
    state->next_ino = 1003;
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

    test_inode = vtfs_add_file(root, "test.txt", S_IFREG | 0644, 1001);
    return PTR_ERR_OR_ZERO(test_inode);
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

    struct vtfs_entry *entry;
    struct vtfs_entry *next;

    if (state) {
        list_for_each_entry_safe(entry, next, &state->entries, link)
            vtfs_drop_entry(entry);
    }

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

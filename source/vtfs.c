#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/list.h>
#include <linux/limits.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#define VTFS_MAGIC 0x76544653
#define VTFS_ROOT_INO 1000

struct vtfs_entry {
    struct list_head link;
    struct inode *inode;
    unsigned long parent_ino;
    loff_t dir_pos;
    char name[NAME_MAX + 1];
};

struct vtfs_state {
    struct list_head entries;
    struct mutex lock;
    unsigned long next_ino;
    loff_t next_dir_pos;
};

static const struct inode_operations vtfs_dir_inode_ops;
static const struct file_operations vtfs_dir_file_ops;
static int vtfs_resize(struct inode *inode, loff_t size)
{
    loff_t old_size = i_size_read(inode);
    void *data;

    if (size < 0 || size > inode->i_sb->s_maxbytes || (u64)size > SIZE_MAX)
        return -EFBIG;

    if (size == 0) {
        kvfree(inode->i_private);
        inode->i_private = NULL;
    } else if (size > old_size) {
        data = kvrealloc(inode->i_private, size, GFP_KERNEL);
        if (!data)
            return -ENOMEM;

        memset((char *)data + old_size, 0, size - old_size);
        inode->i_private = data;
    }

    i_size_write(inode, size);
    return 0;
}

static ssize_t vtfs_read(struct file *file, char __user *buffer,
                         size_t count, loff_t *offset)
{
    struct inode *inode = file_inode(file);
    ssize_t result;

    inode_lock_shared(inode);
    result = simple_read_from_buffer(buffer, count, offset,
                                     inode->i_private, i_size_read(inode));
    inode_unlock_shared(inode);

    return result;
}

static ssize_t vtfs_write(struct file *file, const char __user *buffer,
                          size_t count, loff_t *offset)
{
    struct inode *inode = file_inode(file);
    loff_t pos, end;
    void *input;
    ssize_t result;

    if (!count)
        return 0;

    input = vmemdup_user(buffer, count);
    if (IS_ERR(input))
        return PTR_ERR(input);

    inode_lock(inode);
    pos = (file->f_flags & O_APPEND) ? i_size_read(inode) : *offset;
    if (pos < 0 || pos > inode->i_sb->s_maxbytes ||
        count > inode->i_sb->s_maxbytes - pos) {
        result = -EFBIG;
        goto out;
    }

    end = pos + count;
    if (end > i_size_read(inode)) {
        result = vtfs_resize(inode, end);
        if (result)
            goto out;
    }

    memcpy((char *)inode->i_private + pos, input, count);
    *offset = end;
    inode_set_mtime_to_ts(inode, inode_set_ctime_current(inode));
    result = count;

out:
    inode_unlock(inode);
    kvfree(input);
    return result;
}

static int vtfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
                        struct iattr *attrs)
{
    struct inode *inode = d_inode(dentry);
    int error = setattr_prepare(idmap, dentry, attrs);

    if (error)
        return error;

    if (attrs->ia_valid & ATTR_SIZE) {
        error = vtfs_resize(inode, attrs->ia_size);
        if (error)
            return error;
    }

    setattr_copy(idmap, inode, attrs);
    return 0;
}

static const struct inode_operations vtfs_file_inode_ops = {
    .setattr = vtfs_setattr,
};

static const struct file_operations vtfs_file_ops = {
    .owner = THIS_MODULE,
    .llseek = generic_file_llseek,
    .read = vtfs_read,
    .write = vtfs_write,
};

static void vtfs_evict_inode(struct inode *inode)
{
    truncate_inode_pages_final(&inode->i_data);
    clear_inode(inode);
    kvfree(inode->i_private);
}

static const struct super_operations vtfs_super_ops = {
    .evict_inode = vtfs_evict_inode,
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
        inode->i_op = &vtfs_file_inode_ops;
        inode->i_fop = &vtfs_file_ops;
    }

    return inode;
}

static struct vtfs_entry *vtfs_find(struct vtfs_state *state,
                                    unsigned long parent_ino, const char *name)
{
    struct vtfs_entry *entry;

    list_for_each_entry(entry, &state->entries, link) {
        if (entry->parent_ino == parent_ino && !strcmp(entry->name, name))
            return entry;
    }
    return NULL;
}

static int vtfs_add_name(struct inode *parent, const char *name,
                         struct inode *inode)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;

    entry = kmalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry)
        return -ENOMEM;

    if (strscpy(entry->name, name, sizeof(entry->name)) < 0) {
        kfree(entry);
        return -ENAMETOOLONG;
    }

    ihold(inode);
    entry->inode = inode;
    entry->parent_ino = parent->i_ino;
    entry->dir_pos = state->next_dir_pos++;
    list_add_tail(&entry->link, &state->entries);
    return 0;
}

static struct inode *vtfs_add_entry(struct inode *parent, const char *name,
                                    umode_t mode, unsigned long ino)
{
    struct inode *inode = vtfs_child_inode(parent, mode, ino);
    int error;

    if (!inode)
        return ERR_PTR(-ENOMEM);

    error = vtfs_add_name(parent, name, inode);
    iput(inode);
    if (error)
        return ERR_PTR(error);

    return inode;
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

    if (!dir_emit_dots(file, ctx))
        return 0;

    mutex_lock(&state->lock);
    list_for_each_entry(entry, &state->entries, link) {
        unsigned long ino = entry->inode->i_ino;
        unsigned char type = S_ISDIR(entry->inode->i_mode) ? DT_DIR : DT_REG;

        if (entry->parent_ino != dir->i_ino || entry->dir_pos < ctx->pos)
            continue;
        if (!dir_emit(ctx, entry->name, strlen(entry->name), ino, type))
            break;
        ctx->pos = entry->dir_pos + 1;
    }
    mutex_unlock(&state->lock);
    return 0;
}

static const struct file_operations vtfs_dir_file_ops = {
    .iterate_shared = vtfs_iterate,
};

static struct dentry *vtfs_lookup(struct inode *parent, struct dentry *child,
                                 unsigned int flags)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;
    struct inode *inode = NULL;

    mutex_lock(&state->lock);
    entry = vtfs_find(state, parent->i_ino, child->d_name.name);
    if (entry) {
        inode = entry->inode;
        ihold(inode);
    }
    mutex_unlock(&state->lock);

    d_add(child, inode);
    return NULL;
}

static int vtfs_create_entry(struct inode *parent, struct dentry *child,
                             umode_t mode)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    const char *name = child->d_name.name;
    struct inode *inode;
    int error = 0;

    mutex_lock(&state->lock);
    if (vtfs_find(state, parent->i_ino, name)) {
        error = -EEXIST;
        goto out;
    }

    inode = vtfs_add_entry(parent, name, mode, state->next_ino);
    if (IS_ERR(inode)) {
        error = PTR_ERR(inode);
        goto out;
    }

    state->next_ino++;
    if (S_ISDIR(mode))
        inc_nlink(parent);
    inode_set_mtime_to_ts(parent, inode_set_ctime_current(parent));
    ihold(inode);
    d_instantiate(child, inode);

out:
    mutex_unlock(&state->lock);
    return error;
}

static int vtfs_create(struct mnt_idmap *idmap, struct inode *parent,
                       struct dentry *child, umode_t mode, bool excl)
{
    return vtfs_create_entry(parent, child, S_IFREG | mode);
}

static struct dentry *vtfs_mkdir(struct mnt_idmap *idmap, struct inode *parent,
                                struct dentry *child, umode_t mode)
{
    int error = vtfs_create_entry(parent, child, S_IFDIR | mode);

    return error ? ERR_PTR(error) : NULL;
}

static int vtfs_link(struct dentry *old, struct inode *parent,
                     struct dentry *child)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct inode *inode = d_inode(old);
    const char *name = child->d_name.name;
    int error;

    if (!S_ISREG(inode->i_mode))
        return -EPERM;

    mutex_lock(&state->lock);
    if (vtfs_find(state, parent->i_ino, name)) {
        error = -EEXIST;
        goto out;
    }

    error = vtfs_add_name(parent, name, inode);
    if (error)
        goto out;

    inc_nlink(inode);
    inode_set_ctime_current(inode);
    inode_set_mtime_to_ts(parent, inode_set_ctime_current(parent));
    ihold(inode);
    d_instantiate(child, inode);

out:
    mutex_unlock(&state->lock);
    return error;
}

static int vtfs_unlink(struct inode *parent, struct dentry *child)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;
    int error = -ENOENT;

    mutex_lock(&state->lock);
    entry = vtfs_find(state, parent->i_ino, child->d_name.name);
    if (entry) {
        __simple_unlink(parent, child);
        vtfs_drop_entry(entry);
        error = 0;
    }
    mutex_unlock(&state->lock);
    return error;
}

static int vtfs_rmdir(struct inode *parent, struct dentry *child)
{
    struct vtfs_state *state = parent->i_sb->s_fs_info;
    struct vtfs_entry *entry;
    struct vtfs_entry *item;
    int error = -ENOENT;

    mutex_lock(&state->lock);
    entry = vtfs_find(state, parent->i_ino, child->d_name.name);
    if (!entry)
        goto out;

    list_for_each_entry(item, &state->entries, link) {
        if (item->parent_ino == entry->inode->i_ino) {
            error = -ENOTEMPTY;
            goto out;
        }
    }

    __simple_rmdir(parent, child);
    vtfs_drop_entry(entry);
    error = 0;

out:
    mutex_unlock(&state->lock);
    return error;
}

static const struct inode_operations vtfs_dir_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .link = vtfs_link,
    .unlink = vtfs_unlink,
    .mkdir = vtfs_mkdir,
    .rmdir = vtfs_rmdir,
};

static int vtfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
    struct inode *root;
    struct vtfs_state *state;
    struct inode *entry_inode;

    state = kzalloc(sizeof(*state), GFP_KERNEL);
    if (!state)
        return -ENOMEM;

    INIT_LIST_HEAD(&state->entries);
    mutex_init(&state->lock);
    state->next_ino = 1003;
    state->next_dir_pos = 2;
    sb->s_fs_info = state;

    sb->s_op = &vtfs_super_ops;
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

    entry_inode = vtfs_add_entry(root, "test.txt", S_IFREG | 0644, 1001);
    if (IS_ERR(entry_inode))
        return PTR_ERR(entry_inode);

    entry_inode = vtfs_add_entry(root, "dir", S_IFDIR | 0755, 1002);
    if (IS_ERR(entry_inode))
        return PTR_ERR(entry_inode);

    inc_nlink(root);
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

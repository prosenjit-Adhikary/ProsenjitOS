#include "initramfs_vfs.h"
#include "init.h"
#include "init_manifest.h"
#include "intent.h"
#include "security_quarantine.h"

#include "block.h"
#include "heap.h"
#include "process.h"
#include "vfs_provider.h"

#define CPIO_VFS_STATE_MAGIC 0x43505646u

struct cpio_vfs_state {
    const struct pros_initramfs *filesystem;
    struct pros_block_device device;
    uint32_t magic;
    uint8_t mounted;
};

struct cpio_vnode {
    struct pros_vfs_vnode vnode;
    const struct pros_initramfs *filesystem;
    const uint8_t *data;
    uint64_t size;
    uint16_t mode;
    uint16_t path_length;
    enum pros_initramfs_node_type type;
    char path[];
};

static struct cpio_vfs_state cpio_state;

static const struct pros_vfs_vnode_ops cpio_directory_vnode_ops;
static const struct pros_vfs_vnode_ops cpio_file_vnode_ops;
static const struct pros_vfs_file_ops cpio_file_ops;
static struct pros_vfs_provider cpio_provider;

static int cpio_init_trust_quarantine_selftest(struct pros_vfs_mount *mount)
{
    struct pros_process process;
    struct pros_file_security_metadata spoofed_metadata = {
        .format_valid = 1u,
        .signature_valid = 1u,
        .signature_present = 1u,
        .local_trusted = 1u,
        .local_denied = 0u,
        .reputation = PROS_FILE_REPUTATION_CLEAN,
        .provenance_known = 1u
    };
    struct pros_elf_load_result result = {0};
    uint32_t quarantine_before = pros_security_quarantine_count();
    int initialized = 0;

    if (!mount || process_init(&process, 0x1A17u,
                               PROS_SECURITY_LIMITED) != 0)
        return -1;
    initialized = 1;
    if (process_set_state(&process, PROS_PROCESS_READY) != 0)
        goto cleanup;

    /*
     * The fixture's image digest is correct, but its key is not trusted.
     * Even deliberately forged positive caller metadata must not prevent
     * quarantine, and the ELF entry/stack must remain unpublished.
     */
    if (pros_init_load(mount, &process, &spoofed_metadata, &result) !=
            PROS_INIT_ESECURITY ||
        !security_is_quarantined(&process) ||
        process.user_entry != 0u ||
        process.user_stack_top != 0u ||
        pros_security_quarantine_count() != quarantine_before + 1u)
        goto cleanup;

    if (pros_security_quarantine_release_owner(process.pid) != 1 ||
        security_clear_quarantine(&process) != 0)
        goto cleanup;
    if (address_space_destroy(&process.address_space) != 0)
        goto cleanup;
    if (object_release(&process.object) != 0)
        return -1;
    return 0;

cleanup:
    if (initialized) {
        (void)pros_security_quarantine_release_owner(process.pid);
        if (security_is_quarantined(&process))
            (void)security_clear_quarantine(&process);
        if (process.address_space.root != 0)
            (void)address_space_destroy(&process.address_space);
        (void)object_release(&process.object);
    }
    return -1;
}


static int cpio_block_read(struct pros_block_device *device, uint64_t lba,
                           uint32_t count, void *buffer)
{
    struct cpio_vfs_state *state =
        device ? (struct cpio_vfs_state *)device->private_data : 0;
    uint8_t *out = (uint8_t *)buffer;
    if (!state || state != &cpio_state ||
        state->magic != CPIO_VFS_STATE_MAGIC || !state->filesystem ||
        !buffer || count == 0u ||
        lba > state->filesystem->archive_size ||
        (uint64_t)count > state->filesystem->archive_size - lba)
        return PROS_BLOCK_EINVAL;
    for (uint32_t i = 0u; i < count; ++i)
        out[i] = state->filesystem->archive[lba + i];
    return PROS_BLOCK_OK;
}

static int cpio_path_component_valid(const char *name, uint32_t *length_out)
{
    uint32_t length = 0u;
    if (!name || !length_out)
        return 0;
    while (length <= PROS_VFS_NAME_MAX && name[length] != '\0') {
        uint8_t c = (uint8_t)name[length];
        if (c == '/' || c == '\\' || c < 0x20u || c == 0x7Fu)
            return 0;
        ++length;
    }
    if (length == 0u || length > PROS_VFS_NAME_MAX ||
        (length == 1u && name[0] == '.') ||
        (length == 2u && name[0] == '.' && name[1] == '.'))
        return 0;
    *length_out = length;
    return 1;
}

static struct cpio_vnode *cpio_vnode_create(
    struct pros_vfs_mount *mount, struct pros_vfs_vnode *parent,
    const struct pros_initramfs *filesystem, const char *path,
    uint32_t path_length, const struct pros_initramfs_entry *entry)
{
    uint64_t allocation_size;
    struct cpio_vnode *node;
    enum pros_vfs_node_type vnode_type;
    const struct pros_vfs_vnode_ops *vnode_ops;
    const struct pros_vfs_file_ops *file_ops = 0;

    if (!mount || !filesystem || !path ||
        path_length > PROS_INITRAMFS_PATH_MAX ||
        path_length > UINT16_MAX)
        return 0;
    allocation_size = sizeof(*node) + (uint64_t)path_length + 1u;
    node = (struct cpio_vnode *)kmalloc(allocation_size);
    if (!node)
        return 0;

    node->filesystem = filesystem;
    node->data = entry ? entry->data : 0;
    node->size = entry ? entry->size : 0u;
    node->mode = entry ? (uint16_t)(entry->mode & 0777u) : 0755u;
    node->path_length = (uint16_t)path_length;
    node->type = entry ? entry->type : PROS_INITRAMFS_DIRECTORY;
    for (uint32_t i = 0u; i < path_length; ++i)
        node->path[i] = path[i];
    node->path[path_length] = '\0';

    vnode_type = node->type == PROS_INITRAMFS_DIRECTORY
        ? PROS_VFS_NODE_DIRECTORY : PROS_VFS_NODE_FILE;
    vnode_ops = vnode_type == PROS_VFS_NODE_DIRECTORY
        ? &cpio_directory_vnode_ops : &cpio_file_vnode_ops;
    if (vnode_type == PROS_VFS_NODE_FILE)
        file_ops = &cpio_file_ops;

    if (parent && vfs_vnode_get(parent) != PROS_VFS_OK) {
        kfree(node);
        return 0;
    }
    if (vfs_vnode_init(&node->vnode, mount, parent, vnode_type,
                       vnode_ops, file_ops, node, node->size) != PROS_VFS_OK) {
        if (parent)
            (void)vfs_vnode_put(parent);
        kfree(node);
        return 0;
    }
    if (vfs_vnode_set_metadata(&node->vnode, node->mode, 0u, 0u) !=
        PROS_VFS_OK) {
        (void)vfs_vnode_put(&node->vnode);
        return 0;
    }
    return node;
}

static void cpio_vnode_release(struct pros_vfs_vnode *vnode)
{
    struct cpio_vnode *node = (struct cpio_vnode *)vnode;
    struct pros_vfs_vnode *parent = vnode->parent;
    vnode->initialized = 0u;
    kfree(node);
    if (parent)
        (void)vfs_vnode_put(parent);
}

static int cpio_directory_lookup(struct pros_vfs_vnode *vnode,
                                 const char *name,
                                 struct pros_vfs_vnode **result)
{
    struct cpio_vnode *parent = (struct cpio_vnode *)vnode->private_data;
    struct pros_initramfs_entry entry;
    char path[PROS_INITRAMFS_PATH_MAX + 1u];
    uint32_t name_length;
    uint32_t path_length;
    int rc;

    if (result)
        *result = 0;
    if (!parent || !result || parent->type != PROS_INITRAMFS_DIRECTORY ||
        !cpio_path_component_valid(name, &name_length))
        return PROS_VFS_EINVAL;
    path_length = parent->path_length;
    if (path_length + (path_length ? 1u : 0u) + name_length >
        PROS_INITRAMFS_PATH_MAX)
        return PROS_VFS_EOVERFLOW;
    for (uint32_t i = 0u; i < path_length; ++i)
        path[i] = parent->path[i];
    if (path_length)
        path[path_length++] = '/';
    for (uint32_t i = 0u; i < name_length; ++i)
        path[path_length + i] = name[i];
    path_length += name_length;
    path[path_length] = '\0';

    rc = pros_initramfs_lookup(parent->filesystem, path, &entry);
    if (rc == PROS_INITRAMFS_ENOENT)
        return PROS_VFS_ENOENT;
    if (rc == PROS_INITRAMFS_EEXIST)
        return PROS_VFS_ECORRUPT;
    if (rc != PROS_INITRAMFS_OK)
        return PROS_VFS_EIO;

    struct cpio_vnode *child = cpio_vnode_create(
        vnode->mount, vnode, parent->filesystem, path, path_length, &entry);
    if (!child)
        return PROS_VFS_EIO;
    *result = &child->vnode;
    return PROS_VFS_OK;
}

static int cpio_directory_readdir(struct pros_vfs_vnode *vnode,
                                  uint64_t *cookie,
                                  struct pros_vfs_dirent *out)
{
    struct cpio_vnode *directory = (struct cpio_vnode *)vnode->private_data;
    size_t cursor;
    if (!directory || directory->type != PROS_INITRAMFS_DIRECTORY ||
        !cookie || !out || *cookie > directory->filesystem->archive_size)
        return PROS_VFS_EINVAL;
    cursor = (size_t)*cookie;

    for (;;) {
        struct pros_initramfs_entry entry;
        int rc = pros_initramfs_next(directory->filesystem, &cursor, &entry);
        if (rc == PROS_INITRAMFS_ENOENT) {
            *cookie = cursor;
            return PROS_VFS_ENOENT;
        }
        if (rc != PROS_INITRAMFS_OK) {
            *cookie = cursor;
            return PROS_VFS_EIO;
        }
        *cookie = cursor;

        /*
         * CPIO names are archive-backed, so never probe a directory prefix
         * until the complete entry-name length has been bounded. A short
         * unrelated entry may otherwise make entry.name[prefix_length]
         * read beyond its NUL terminator (and potentially beyond the module).
         */
        uint32_t entry_name_length = 0u;
        while (entry_name_length < PROS_INITRAMFS_PATH_MAX &&
               entry.name[entry_name_length] != '\\0')
            ++entry_name_length;
        if (entry_name_length == 0u ||
            entry_name_length >= PROS_INITRAMFS_PATH_MAX)
            return PROS_VFS_ECORRUPT;

        const char *child_name = entry.name;
        if (directory->path_length != 0u) {
            uint32_t prefix_length = directory->path_length;
            if (entry_name_length <= prefix_length ||
                entry.name[prefix_length] != '/')
                continue;
            uint32_t i;
            for (i = 0u; i < prefix_length; ++i)
                if (entry.name[i] != directory->path[i])
                    break;
            if (i != prefix_length)
                continue;
            child_name = entry.name + prefix_length + 1u;
        }
        uint32_t child_length = 0u;
        while (child_name[child_length] != '\0' &&
               child_name[child_length] != '/')
            ++child_length;
        if (child_length == 0u || child_name[child_length] == '/')
            continue; /* A deeper descendant is represented by its directory. */
        if (child_length > PROS_VFS_NAME_MAX)
            return PROS_VFS_EOVERFLOW;
        for (uint32_t i = 0u; i < child_length; ++i)
            out->name[i] = child_name[i];
        out->name[child_length] = '\0';
        out->type = entry.type == PROS_INITRAMFS_DIRECTORY
            ? PROS_VFS_NODE_DIRECTORY : PROS_VFS_NODE_FILE;
        out->size = entry.size;
        return PROS_VFS_OK;
    }
}

static int cpio_file_read64(struct pros_vfs_file *file, uint64_t offset,
                            uint32_t count, void *buffer)
{
    struct cpio_vnode *node =
        file ? (struct cpio_vnode *)file->private_data : 0;
    uint32_t amount;
    if (!node || node->type != PROS_INITRAMFS_FILE ||
        (count != 0u && !buffer))
        return PROS_VFS_EINVAL;
    if (offset >= node->size || count == 0u)
        return 0;
    uint64_t remaining = node->size - offset;
    amount = remaining < count ? (uint32_t)remaining : count;
    if (amount > 0x7FFFFFFFu)
        amount = 0x7FFFFFFFu;
    for (uint32_t i = 0u; i < amount; ++i)
        ((uint8_t *)buffer)[i] = node->data[offset + i];
    return (int)amount;
}

static int cpio_file_close(struct pros_vfs_file *file)
{
    return file ? PROS_VFS_OK : PROS_VFS_EINVAL;
}

static int cpio_provider_probe(struct pros_block_device *device)
{
    struct cpio_vfs_state *state =
        device ? (struct cpio_vfs_state *)device->private_data : 0;
    return state == &cpio_state &&
           state->magic == CPIO_VFS_STATE_MAGIC && state->filesystem
        ? PROS_VFS_OK : PROS_VFS_PROVIDER_NO_MATCH;
}

static int cpio_provider_mount(struct pros_vfs_provider *provider,
                               struct pros_vfs_mount *mount,
                               struct pros_block_device *device,
                               struct pros_partition_device *view,
                               const struct pros_partition *partition,
                               uint8_t read_only)
{
    struct cpio_vfs_state *state =
        device ? (struct cpio_vfs_state *)device->private_data : 0;
    struct cpio_vnode *root;
    if (provider != &cpio_provider || !mount || device != &cpio_state.device ||
        state != &cpio_state || state->magic != CPIO_VFS_STATE_MAGIC ||
        !state->filesystem || view || partition || !read_only ||
        state->mounted)
        return PROS_VFS_EINVAL;
    if (vfs_mount_init(mount, PROS_FS_PROVIDER, device, state, 1u) !=
        PROS_VFS_OK)
        return PROS_VFS_EINVAL;
    root = cpio_vnode_create(mount, 0, state->filesystem, "", 0u, 0);
    if (!root)
        return PROS_VFS_EIO;
    if (vfs_mount_set_root(mount, &root->vnode) != PROS_VFS_OK) {
        (void)vfs_vnode_put(&root->vnode);
        return PROS_VFS_EIO;
    }
    (void)vfs_vnode_put(&root->vnode); /* The mount owns the root reference. */
    state->mounted = 1u;
    return PROS_VFS_OK;
}

static int cpio_provider_sync(struct pros_vfs_provider *provider,
                              struct pros_vfs_mount *mount)
{
    return provider == &cpio_provider && mount &&
           mount->private_data == &cpio_state
        ? PROS_VFS_OK : PROS_VFS_EINVAL;
}

static int cpio_provider_unmount(struct pros_vfs_provider *provider,
                                 struct pros_vfs_mount *mount)
{
    if (provider != &cpio_provider || !mount ||
        mount->private_data != &cpio_state)
        return PROS_VFS_EINVAL;
    cpio_state.mounted = 0u;
    cpio_state.filesystem = 0;
    cpio_state.magic = 0u;
    cpio_state.device.private_data = 0;
    return PROS_VFS_OK;
}

static const struct pros_vfs_vnode_ops cpio_directory_vnode_ops = {
    .lookup = cpio_directory_lookup,
    .readdir = cpio_directory_readdir,
    .release = cpio_vnode_release
};
static const struct pros_vfs_vnode_ops cpio_file_vnode_ops = {
    .release = cpio_vnode_release
};
static const struct pros_vfs_file_ops cpio_file_ops = {
    .read = 0,
    .write = 0,
    .truncate = 0,
    .close = cpio_file_close,
    .open = 0,
    .read64 = cpio_file_read64,
    .write64 = 0
};
static const struct pros_vfs_provider_ops cpio_provider_ops = {
    .probe = cpio_provider_probe,
    .mount = cpio_provider_mount,
    .sync = cpio_provider_sync,
    .unmount = cpio_provider_unmount
};
static struct pros_vfs_provider cpio_provider = {
    .abi_version = PROSENJIT_VFS_PROVIDER_ABI_VERSION,
    .flags = PROS_VFS_PROVIDER_READ_ONLY,
    .name = "cpio-newc",
    .ops = &cpio_provider_ops,
    .private_data = &cpio_state,
    .active_mounts = 0u
};

int pros_initramfs_vfs_mount(const struct pros_initramfs *filesystem,
                             struct pros_vfs_mount *mount)
{
    const struct pros_vfs_provider *registered;
    int rc;
    if (!filesystem || filesystem->magic != PROS_INITRAMFS_MAGIC ||
        !filesystem->archive || !mount || cpio_state.mounted)
        return PROS_VFS_EINVAL;

    cpio_state.filesystem = filesystem;
    cpio_state.magic = CPIO_VFS_STATE_MAGIC;
    rc = block_device_init(&cpio_state.device, 1u,
                           filesystem->archive_size,
                           cpio_block_read, 0, &cpio_state);
    if (rc != PROS_BLOCK_OK) {
        cpio_state.filesystem = 0;
        cpio_state.magic = 0u;
        return PROS_VFS_EIO;
    }

    registered = pros_vfs_provider_find(cpio_provider.name);
    if (!registered) {
        rc = pros_vfs_provider_register(&cpio_provider);
        if (rc != PROS_VFS_OK) {
            cpio_state.filesystem = 0;
            cpio_state.magic = 0u;
            return PROS_VFS_EIO;
        }
    } else if (registered != &cpio_provider) {
        cpio_state.filesystem = 0;
        cpio_state.magic = 0u;
        return PROS_VFS_EBUSY;
    }

    rc = pros_vfs_provider_mount_device(&cpio_provider, mount,
                                        &cpio_state.device, 0, 0, 1u);
    if (rc != PROS_VFS_OK) {
        if (mount->provider == &cpio_provider)
            (void)pros_vfs_provider_unmount_device(mount);
        else {
            cpio_state.filesystem = 0;
            cpio_state.magic = 0u;
            cpio_state.device.private_data = 0;
        }
        return PROS_VFS_EIO;
    }
    return PROS_VFS_OK;
}

int pros_initramfs_vfs_unmount(struct pros_vfs_mount *mount)
{
    return pros_vfs_provider_unmount_device(mount);
}

int pros_initramfs_vfs_selftest(const struct pros_initramfs *filesystem,
                                struct pros_vfs_mount *mount)
{
    static const char expected[] =
        "ProsenjitOS GRUB initramfs module handoff test.\n";
    struct pros_vfs_file file;
    struct pros_vfs_dir directory;
    struct pros_vfs_dirent entry;
    char buffer[sizeof(expected)];
    uint32_t bytes_read = 0u;
    int rc;

    rc = pros_initramfs_vfs_mount(filesystem, mount);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_kernel_file_open(mount, "/etc/prosenjitos-boot-handoff.txt",
                              PROS_VFS_O_READ, &file);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_file_read(&file, buffer, sizeof(expected) - 1u, &bytes_read);
    if (rc != PROS_VFS_OK || bytes_read != sizeof(expected) - 1u) {
        (void)vfs_file_close(&file);
        return PROS_VFS_EIO;
    }
    for (uint32_t i = 0u; i < sizeof(expected) - 1u; ++i) {
        if (buffer[i] != expected[i]) {
            (void)vfs_file_close(&file);
            return PROS_VFS_EIO;
        }
    }
    if (vfs_file_close(&file) != PROS_VFS_OK)
        return PROS_VFS_EIO;

    /*
     * The fixture has a structurally valid manifest whose key is deliberately
     * absent from the empty production trust store. Read both files through
     * the mounted VFS, verify their digest binding, then assert UNKNOWN-key
     * rejection before any executable admission or transfer of control.
     */
    {
        struct pros_vfs_file init_file = {0};
        struct pros_vfs_file manifest_file = {0};
        struct pros_init_manifest manifest;
        uint8_t manifest_bytes[PROS_INIT_MANIFEST_BYTES];
        uint8_t *init_image = 0;
        uint64_t image_size = 0u;
        uint64_t image_total = 0u;
        uint32_t manifest_total = 0u;

        if (vfs_kernel_file_open(mount, "/init", PROS_VFS_O_READ,
                                 &init_file) != PROS_VFS_OK ||
            !init_file.vnode ||
            init_file.vnode->type != PROS_VFS_NODE_FILE ||
            init_file.vnode->size == 0u ||
            init_file.vnode->size > PROS_INIT_IMAGE_MAX) {
            if (init_file.open) (void)vfs_file_close(&init_file);
            return PROS_VFS_EIO;
        }
        image_size = init_file.vnode->size;
        init_image = (uint8_t *)kmalloc(image_size);
        if (!init_image) {
            (void)vfs_file_close(&init_file);
            return PROS_VFS_EIO;
        }
        while (image_total < image_size) {
            uint32_t want = (uint32_t)((image_size - image_total) > 65536u
                ? 65536u : image_size - image_total);
            uint32_t got = 0u;
            if (vfs_file_read(&init_file, init_image + image_total,
                              want, &got) != PROS_VFS_OK ||
                got == 0u || got > want) {
                kfree(init_image);
                (void)vfs_file_close(&init_file);
                return PROS_VFS_EIO;
            }
            image_total += got;
        }
        if (vfs_file_close(&init_file) != PROS_VFS_OK) {
            kfree(init_image);
            return PROS_VFS_EIO;
        }

        if (vfs_kernel_file_open(mount, "/init.manifest",
                                 PROS_VFS_O_READ, &manifest_file) !=
                PROS_VFS_OK ||
            !manifest_file.vnode ||
            manifest_file.vnode->type != PROS_VFS_NODE_FILE ||
            manifest_file.vnode->size != sizeof(manifest_bytes)) {
            if (manifest_file.open) (void)vfs_file_close(&manifest_file);
            kfree(init_image);
            return PROS_VFS_EIO;
        }
        while (manifest_total < sizeof(manifest_bytes)) {
            uint32_t want = (uint32_t)sizeof(manifest_bytes) - manifest_total;
            uint32_t got = 0u;
            if (vfs_file_read(&manifest_file, manifest_bytes + manifest_total,
                              want, &got) != PROS_VFS_OK ||
                got == 0u || got > want) {
                (void)vfs_file_close(&manifest_file);
                kfree(init_image);
                return PROS_VFS_EIO;
            }
            manifest_total += got;
        }
        if (vfs_file_close(&manifest_file) != PROS_VFS_OK) {
            kfree(init_image);
            return PROS_VFS_EIO;
        }
        if (pros_init_manifest_parse(manifest_bytes, sizeof(manifest_bytes),
                                     &manifest) != PROS_INIT_MANIFEST_OK ||
            pros_elf_validate(init_image, image_size) != PROS_ELF_OK ||
            pros_init_manifest_matches_image(&manifest, init_image,
                                             image_size) != 1 ||
            pros_init_manifest_verify(&manifest, init_image, image_size) !=
                PROS_INIT_MANIFEST_EKEY_UNKNOWN) {
            kfree(init_image);
            return PROS_VFS_EIO;
        }
        kfree(init_image);
    }

    if (cpio_init_trust_quarantine_selftest(mount) != 0)
        return PROS_VFS_EIO;

    rc = vfs_kernel_dir_open(mount, "/etc", &directory);
    if (rc != PROS_VFS_OK)
        return rc;
    rc = vfs_dir_read(&directory, &entry);
    if (rc != PROS_VFS_OK ||
        entry.type != PROS_VFS_NODE_FILE ||
        entry.size != sizeof(expected) - 1u) {
        (void)vfs_dir_close(&directory);
        return PROS_VFS_EIO;
    }
    static const char expected_name[] = "prosenjitos-boot-handoff.txt";
    for (uint32_t i = 0u; i < sizeof(expected_name); ++i) {
        if (entry.name[i] != expected_name[i]) {
            (void)vfs_dir_close(&directory);
            return PROS_VFS_EIO;
        }
    }
    if (vfs_dir_close(&directory) != PROS_VFS_OK)
        return PROS_VFS_EIO;

    /*
     * A process-owned root vnode must block provider unmount. After the
     * process releases its resources, unmount must succeed; remount so the
     * validated initramfs remains available as the boot root candidate.
     */
    if (process_root_lifetime_selftest(mount) != 0)
        return PROS_VFS_EIO;
    if (pros_initramfs_vfs_unmount(mount) != PROS_VFS_OK)
        return PROS_VFS_EIO;
    if (pros_initramfs_vfs_mount(filesystem, mount) != PROS_VFS_OK)
        return PROS_VFS_EIO;
    return PROS_VFS_OK;
}

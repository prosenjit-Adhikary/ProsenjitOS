#include "process_spawn.h"

#include <string.h>
#include "process.h"
#include "thread.h"
#include "vfs.h"
#include "heap.h"
#include "elf_loader.h"
#include "process_manifest.h"
#include "ipc.h"
#include "usercopy.h"
#include "ticket_lock.h"
#include "../../include/abi/process.h"
#include "../../include/abi/capability.h"
#include "../include/abi/syscall.h"

#define PROS_PROCESS_SPAWN_SLOTS 16u
#define PROS_PROCESS_SPAWN_PATH_MAX 256u
#define PROS_PROCESS_SPAWN_EXIT_ROLLBACK (-0x1001)

struct pros_process_spawn_slot {
    uint8_t used;
    uint8_t cleanup_pending;
    uint8_t reserved[6];
    uint64_t owner_pid;
    uint64_t pid;
    uint64_t cleanup_token;
    struct pros_process process;
    struct pros_thread thread;
    struct pros_elf_load_result load;
};

static struct pros_process_spawn_slot spawn_slots[PROS_PROCESS_SPAWN_SLOTS];
static struct pros_ticket_lock spawn_slots_lock = PROS_TICKET_LOCK_INITIALIZER;
static uint64_t next_cleanup_token = 1u;

struct parsed_spawn_request {
    const char *path;
    const char *argv[PROSENJIT_PROCESS_SPAWN_MAX_ARGS];
    const char *envp[PROSENJIT_PROCESS_SPAWN_MAX_ARGS];
    uint32_t argc;
    uint32_t envc;
    uint32_t abi_version;
    uint64_t control_to_child_handle;
    uint64_t control_from_child_handle;
};

static int bytes_zero(const uint8_t *bytes, uint32_t length)
{
    uint8_t value = 0u;
    for (uint32_t i = 0u; i < length; ++i)
        value |= bytes[i];
    return value == 0u;
}

static int spawn_path_valid(const char *path, uint32_t length)
{
    uint32_t component_start = 1u;

    if (!path || length < 2u || length >= PROS_PROCESS_SPAWN_PATH_MAX ||
        path[0] != '/' || path[length] != '\0' ||
        path[length - 1u] == '/')
        return 0;

    for (uint32_t i = 1u; i < length; ++i) {
        const uint8_t c = (uint8_t)path[i];
        if (c == '/') {
            uint32_t component_length = i - component_start;
            if (component_length == 0u ||
                (component_length == 1u && path[component_start] == '.') ||
                (component_length == 2u && path[component_start] == '.' &&
                 path[component_start + 1u] == '.'))
                return 0;
            component_start = i + 1u;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }

    uint32_t component_length = length - component_start;
    if (component_length == 0u ||
        (component_length == 1u && path[component_start] == '.') ||
        (component_length == 2u && path[component_start] == '.' &&
         path[component_start + 1u] == '.'))
        return 0;
    return 1;
}

static int spawn_string(
    const uint8_t *blob,
    uint32_t blob_bytes,
    uint32_t header_bytes,
    uint32_t offset,
    uint32_t maximum_length,
    uint32_t *length_out,
    const char **string_out)
{
    uint32_t length = 0u;

    if (!blob || !length_out || !string_out ||
        offset < header_bytes || offset >= blob_bytes)
        return PROS_PROCESS_SPAWN_EINVAL;

    while (length < maximum_length && offset + length < blob_bytes &&
           blob[offset + length] != 0u)
        ++length;
    if (offset + length >= blob_bytes || blob[offset + length] != 0u)
        return PROS_PROCESS_SPAWN_E2BIG;

    *length_out = length;
    *string_out = (const char *)(const void *)(blob + offset);
    return PROS_PROCESS_SPAWN_OK;
}

static int env_name_valid(const char *entry, uint32_t length)
{
    uint32_t equals = UINT32_MAX;
    if (!entry || length < 3u)
        return 0;
    for (uint32_t i = 0u; i < length; ++i) {
        uint8_t c = (uint8_t)entry[i];
        if (c == '=' && equals == UINT32_MAX) {
            equals = i;
            continue;
        }
        if (c < 0x20u || c == 0x7Fu)
            return 0;
        if (equals == UINT32_MAX) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  c == '_') &&
                !(i != 0u && c >= '0' && c <= '9'))
                return 0;
        }
    }
    return equals != UINT32_MAX && equals != 0u;
}

static int spawn_request_parse(
    const uint8_t *blob,
    uint32_t blob_bytes,
    struct parsed_spawn_request *parsed)
{
    const struct prosenjit_process_spawn_request_v1 *v1;
    uint32_t header_bytes;
    uint32_t path_length;
    uint32_t total_string_bytes = 0u;
    uint32_t version;

    if (!blob || !parsed ||
        blob_bytes < sizeof(struct prosenjit_process_spawn_request_v1) ||
        blob_bytes > PROSENJIT_PROCESS_SPAWN_MAX_REQUEST_BYTES)
        return PROS_PROCESS_SPAWN_EINVAL;

    memset(parsed, 0, sizeof(*parsed));
    v1 = (const struct prosenjit_process_spawn_request_v1 *)(const void *)blob;
    version = v1->abi_version;

    if (version == PROSENJIT_PROCESS_SPAWN_ABI_VERSION) {
        header_bytes = sizeof(*v1);
        if (blob_bytes < header_bytes)
            return PROS_PROCESS_SPAWN_EINVAL;
        parsed->control_to_child_handle = 0u;
        parsed->control_from_child_handle = 0u;
    } else if (version == PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2) {
        const struct prosenjit_process_spawn_request_v2 *v2 =
            (const struct prosenjit_process_spawn_request_v2 *)(const void *)blob;
        header_bytes = sizeof(*v2);
        if (blob_bytes < header_bytes ||
            v2->reserved_alignment != 0u ||
            !bytes_zero((const uint8_t *)v2->reserved_v2,
                        sizeof(v2->reserved_v2)) ||
            v2->control_to_child_handle == PROSENJIT_HANDLE_INVALID ||
            v2->control_from_child_handle == PROSENJIT_HANDLE_INVALID ||
            v2->control_to_child_handle == v2->control_from_child_handle)
            return PROS_PROCESS_SPAWN_EINVAL;
        parsed->control_to_child_handle = v2->control_to_child_handle;
        parsed->control_from_child_handle = v2->control_from_child_handle;
    } else {
        return PROS_PROCESS_SPAWN_EINVAL;
    }

    if (v1->struct_size != blob_bytes ||
        v1->argc == 0u || v1->argc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        v1->envc > PROSENJIT_PROCESS_SPAWN_MAX_ARGS ||
        !bytes_zero((const uint8_t *)v1->reserved, sizeof(v1->reserved)))
        return PROS_PROCESS_SPAWN_EINVAL;

    for (uint32_t i = v1->argc; i < PROSENJIT_PROCESS_SPAWN_MAX_ARGS; ++i)
        if (v1->argv_offsets[i] != 0u)
            return PROS_PROCESS_SPAWN_EINVAL;
    for (uint32_t i = v1->envc; i < PROSENJIT_PROCESS_SPAWN_MAX_ARGS; ++i)
        if (v1->envp_offsets[i] != 0u)
            return PROS_PROCESS_SPAWN_EINVAL;

    if (spawn_string(blob, blob_bytes, header_bytes, v1->path_offset,
                     PROS_PROCESS_SPAWN_PATH_MAX - 1u,
                     &path_length, &parsed->path) != PROS_PROCESS_SPAWN_OK ||
        !spawn_path_valid(parsed->path, path_length))
        return PROS_PROCESS_SPAWN_EINVAL;
    total_string_bytes = path_length + 1u;

    for (uint32_t i = 0u; i < v1->argc; ++i) {
        uint32_t length = 0u;
        if (spawn_string(blob, blob_bytes, header_bytes, v1->argv_offsets[i],
                         PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES,
                         &length, &parsed->argv[i]) != PROS_PROCESS_SPAWN_OK ||
            length == 0u)
            return PROS_PROCESS_SPAWN_EINVAL;
        if (total_string_bytes >
            PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES - (length + 1u))
            return PROS_PROCESS_SPAWN_E2BIG;
        total_string_bytes += length + 1u;
    }
    if (strcmp(parsed->argv[0], parsed->path) != 0)
        return PROS_PROCESS_SPAWN_EINVAL;

    for (uint32_t i = 0u; i < v1->envc; ++i) {
        uint32_t length = 0u;
        if (spawn_string(blob, blob_bytes, header_bytes, v1->envp_offsets[i],
                         PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES,
                         &length, &parsed->envp[i]) != PROS_PROCESS_SPAWN_OK ||
            !env_name_valid(parsed->envp[i], length))
            return PROS_PROCESS_SPAWN_EINVAL;
        if (total_string_bytes >
            PROSENJIT_PROCESS_SPAWN_MAX_STRING_BYTES - (length + 1u))
            return PROS_PROCESS_SPAWN_E2BIG;
        total_string_bytes += length + 1u;
    }

    parsed->argc = v1->argc;
    parsed->envc = v1->envc;
    parsed->abi_version = version;
    return PROS_PROCESS_SPAWN_OK;
}

static struct pros_process_spawn_slot *spawn_slot_reserve(void)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t flags = pros_ticket_lock_acquire(&spawn_slots_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOTS; ++i) {
        if (!spawn_slots[i].used) {
            slot = &spawn_slots[i];
            memset(slot, 0, sizeof(*slot));
            slot->used = 1u;
            break;
        }
    }
    pros_ticket_lock_release(&spawn_slots_lock, flags);
    return slot;
}

static void spawn_slot_release(struct pros_process_spawn_slot *slot)
{
    if (!slot)
        return;
    uint64_t flags = pros_ticket_lock_acquire(&spawn_slots_lock);
    if (slot->used)
        memset(slot, 0, sizeof(*slot));
    pros_ticket_lock_release(&spawn_slots_lock, flags);
}

static uint64_t spawn_cleanup_token_create(
    struct pros_process_spawn_slot *slot,
    uint64_t owner_pid,
    uint64_t child_pid)
{
    uint64_t token = 0u;
    uint64_t flags = pros_ticket_lock_acquire(&spawn_slots_lock);
    if (slot && slot->used && next_cleanup_token != 0u) {
        token = next_cleanup_token;
        if (next_cleanup_token == UINT64_MAX)
            next_cleanup_token = 0u;
        else
            ++next_cleanup_token;
        slot->owner_pid = owner_pid;
        slot->pid = child_pid;
        slot->cleanup_token = token;
        slot->cleanup_pending = 1u;
    }
    pros_ticket_lock_release(&spawn_slots_lock, flags);
    return token;
}

static int read_process_file(
    struct pros_vfs_mount *mount,
    struct pros_vfs_vnode *root,
    struct pros_vfs_vnode *cwd,
    const char *path,
    uint8_t required_access,
    uint64_t maximum_bytes,
    uint8_t **bytes_out,
    uint64_t *length_out)
{
    struct pros_vfs_file file = {0};
    uint8_t *bytes = 0;
    uint64_t total = 0u;
    int open = 0;
    int rc = PROS_PROCESS_SPAWN_EIO;

    if (bytes_out)
        *bytes_out = 0;
    if (length_out)
        *length_out = 0u;
    if (!path || !bytes_out || !length_out ||
        vfs_process_file_open(mount, root, cwd, path, required_access,
                              &file) != PROS_VFS_OK)
        return PROS_PROCESS_SPAWN_ENOENT;
    open = 1;
    if (!file.vnode || file.vnode->type != PROS_VFS_NODE_FILE ||
        file.vnode->size == 0u || file.vnode->size > maximum_bytes ||
        file.vnode->size > UINT32_MAX)
        goto out;

    bytes = (uint8_t *)kmalloc(file.vnode->size);
    if (!bytes) {
        rc = PROS_PROCESS_SPAWN_ENOMEM;
        goto out;
    }

    while (total < file.vnode->size) {
        uint32_t want = (uint32_t)((file.vnode->size - total) > 65536u
            ? 65536u : file.vnode->size - total);
        uint32_t got = 0u;
        if (vfs_file_read(&file, bytes + total, want, &got) != PROS_VFS_OK ||
            got == 0u || got > want) {
            rc = PROS_PROCESS_SPAWN_EIO;
            goto out;
        }
        total += got;
    }

    if (vfs_file_close(&file) != PROS_VFS_OK) {
        open = 0;
        rc = PROS_PROCESS_SPAWN_EIO;
        goto out;
    }
    open = 0;
    *bytes_out = bytes;
    *length_out = total;
    return PROS_PROCESS_SPAWN_OK;

out:
    if (open)
        (void)vfs_file_close(&file);
    if (bytes)
        kfree(bytes);
    return rc;
}

static int process_spawn_rollback(
    struct pros_process_spawn_slot *slot,
    struct pros_process *parent,
    uint64_t pid,
    uint64_t *cleanup_token_out)
{
    int32_t exit_code = PROS_PROCESS_SPAWN_EXIT_ROLLBACK;
    int status;
    int exit_rc;

    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!slot || !parent || pid == 0u)
        return PROS_PROCESS_SPAWN_EINVAL;

    exit_rc = process_exit(&slot->process, exit_code);
    status = process_child_wait_status(parent, pid, &exit_code);
    if (status == 1 || (exit_rc == 0 && status == -1)) {
        int32_t reaped_exit = 0;
        if (process_wait(parent, pid, &reaped_exit) == 0) {
            spawn_slot_release(slot);
            return PROS_PROCESS_SPAWN_EIO;
        }
    }

    uint64_t token = spawn_cleanup_token_create(slot, parent->pid, pid);
    if (cleanup_token_out)
        *cleanup_token_out = token;
    return PROS_PROCESS_SPAWN_ECLEANUP;
}

int pros_process_spawn_user_blob(
    struct pros_process *parent,
    const uint8_t *blob,
    uint32_t blob_bytes,
    uint64_t *pid_out,
    uint64_t *cleanup_token_out)
{
    struct parsed_spawn_request request;
    struct pros_vfs_mount *mount = 0;
    struct pros_vfs_vnode *root = 0;
    struct pros_vfs_vnode *cwd = 0;
    struct pros_process_spawn_slot *slot = 0;
    uint8_t *image = 0;
    uint8_t *manifest_bytes = 0;
    uint64_t image_length = 0u, manifest_length = 0u, pid = 0u;
    char manifest_path[PROS_PROCESS_SPAWN_PATH_MAX + 16u];
    struct pros_process_manifest manifest;
    int rc;
    int process_created = 0;

    if (pid_out)
        *pid_out = 0u;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!parent || !blob || !pid_out || !cleanup_token_out ||
        process_current() != parent ||
        (process_state(parent) != PROS_PROCESS_RUNNING &&
         process_state(parent) != PROS_PROCESS_READY) ||
        parent->security_level != PROS_SECURITY_SUPER ||
        parent->spawn_authorized != 1u ||
        (parent->syscall_policy &
         PROSENJIT_SYSCALL_POLICY(PROSENJIT_SYS_PROCESS_SPAWN)) == 0u)
        return PROS_PROCESS_SPAWN_EPERM;

    rc = spawn_request_parse(blob, blob_bytes, &request);
    if (rc != PROS_PROCESS_SPAWN_OK)
        return rc;

    if (request.abi_version == PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2) {
        struct pros_object *send_object = 0;
        struct pros_object *receive_object = 0;
        int send_ok = process_acquire_handle(
            parent, request.control_to_child_handle,
            PROSENJIT_CAP_WRITE | PROSENJIT_CAP_TRANSFER,
            PROS_OBJECT_IPC, &send_object) == 0;
        int receive_ok = process_acquire_handle(
            parent, request.control_from_child_handle,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_TRANSFER,
            PROS_OBJECT_IPC, &receive_object) == 0;
        int distinct = send_ok && receive_ok && send_object != receive_object;
        if (send_object)
            (void)object_release(send_object);
        if (receive_object)
            (void)object_release(receive_object);
        if (!distinct)
            return PROS_PROCESS_SPAWN_EPERM;
    }

    slot = spawn_slot_reserve();
    if (!slot)
        return PROS_PROCESS_SPAWN_EBUSY;

    if (process_vfs_context_acquire(parent, &mount, &root, &cwd) != 0) {
        spawn_slot_release(slot);
        return PROS_PROCESS_SPAWN_EIO;
    }
    if (!mount || !root || !cwd || mount->active != 1u ||
        root->mount != mount || cwd->mount != mount ||
        root->type != PROS_VFS_NODE_DIRECTORY ||
        cwd->type != PROS_VFS_NODE_DIRECTORY) {
        rc = PROS_PROCESS_SPAWN_EIO;
        goto out;
    }

    rc = read_process_file(mount, root, cwd, request.path,
                           PROS_VFS_ACCESS_READ | PROS_VFS_ACCESS_EXECUTE,
                           PROS_PROCESS_MANIFEST_MAX_IMAGE_BYTES,
                           &image, &image_length);
    if (rc != PROS_PROCESS_SPAWN_OK)
        goto out;

    uint32_t path_length = (uint32_t)strlen(request.path);
    if ((uint64_t)path_length + sizeof(".manifest") >
        sizeof(manifest_path)) {
        rc = PROS_PROCESS_SPAWN_E2BIG;
        goto out;
    }
    memcpy(manifest_path, request.path, path_length);
    memcpy(manifest_path + path_length, ".manifest", sizeof(".manifest"));

    rc = read_process_file(mount, root, cwd, manifest_path,
                           PROS_VFS_ACCESS_READ,
                           PROS_PROCESS_MANIFEST_BYTES,
                           &manifest_bytes, &manifest_length);
    if (rc != PROS_PROCESS_SPAWN_OK)
        goto out;
    if (manifest_length != PROS_PROCESS_MANIFEST_BYTES ||
        pros_process_manifest_parse(manifest_bytes, manifest_length,
                                    &manifest) != PROS_PROCESS_MANIFEST_OK ||
        pros_process_manifest_verify(&manifest, image, image_length) !=
            PROS_PROCESS_MANIFEST_OK) {
        rc = PROS_PROCESS_SPAWN_ESECURITY;
        goto out;
    }
    if (pros_elf_validate(image, image_length) != PROS_ELF_OK) {
        rc = PROS_PROCESS_SPAWN_EFORMAT;
        goto out;
    }

    if (process_create_auto(parent, &slot->process,
                            PROS_SECURITY_LIMITED, &pid) != 0) {
        rc = PROS_PROCESS_SPAWN_ENOMEM;
        goto out;
    }
    process_created = 1;
    slot->owner_pid = parent->pid;
    slot->pid = pid;

    if (pros_elf_load_with_args(&slot->process, image, image_length,
                                request.argv, request.argc,
                                request.envp, request.envc,
                                &slot->load) != PROS_ELF_OK) {
        rc = PROS_PROCESS_SPAWN_EFORMAT;
        goto rollback;
    }

    /*
     * The process-image signature is the only execution authorization. The
     * thread constructor consumes this one-shot bit before publishing a CPL3
     * frame; no userspace metadata or package-manager callback may set it.
     */
    slot->process.exec_authorized = 1u;

    if (request.abi_version == PROSENJIT_PROCESS_SPAWN_ABI_VERSION_V2) {
        uint64_t child_receive = process_transfer_handle_copy(
            parent, &slot->process, request.control_to_child_handle,
            PROSENJIT_CAP_READ);
        if (child_receive == PROSENJIT_HANDLE_INVALID) {
            rc = PROS_PROCESS_SPAWN_EPERM;
            goto rollback;
        }
        uint64_t child_send = process_transfer_handle_copy(
            parent, &slot->process, request.control_from_child_handle,
            PROSENJIT_CAP_WRITE);
        if (child_send == PROSENJIT_HANDLE_INVALID) {
            (void)process_close_handle(&slot->process, child_receive);
            rc = PROS_PROCESS_SPAWN_EPERM;
            goto rollback;
        }
        slot->process.initial_user_rdi = child_receive;
        slot->process.initial_user_rsi = child_send;
    }

    if (thread_init_user(&slot->thread, &slot->process, pid) != 0) {
        rc = PROS_PROCESS_SPAWN_EIO;
        goto rollback;
    }
    if (thread_enqueue(&slot->thread) != 0) {
        rc = PROS_PROCESS_SPAWN_EIO;
        goto rollback;
    }

    *pid_out = pid;
    rc = PROS_PROCESS_SPAWN_OK;
    goto out;

rollback:
    rc = process_spawn_rollback(slot, parent, pid, cleanup_token_out);

out:
    if (image)
        kfree(image);
    if (manifest_bytes)
        kfree(manifest_bytes);
    if (cwd)
        (void)vfs_vnode_put(cwd);
    if (root)
        (void)vfs_vnode_put(root);
    if (process_created && rc != PROS_PROCESS_SPAWN_OK &&
        rc != PROS_PROCESS_SPAWN_ECLEANUP) {
        /* A cleanup-complete rollback has already released this slot. */
    } else if (!process_created) {
        spawn_slot_release(slot);
    }
    return rc;
}

int pros_process_spawn_cleanup_retry(
    struct pros_process *parent,
    uint64_t cleanup_token)
{
    struct pros_process_spawn_slot *slot = 0;
    uint64_t pid = 0u;
    int32_t exit_code = PROS_PROCESS_SPAWN_EXIT_ROLLBACK;

    if (!parent || cleanup_token == 0u ||
        process_current() != parent ||
        (process_state(parent) != PROS_PROCESS_RUNNING &&
         process_state(parent) != PROS_PROCESS_READY))
        return PROS_PROCESS_SPAWN_EPERM;

    uint64_t flags = pros_ticket_lock_acquire(&spawn_slots_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOTS; ++i) {
        if (spawn_slots[i].used && spawn_slots[i].cleanup_pending &&
            spawn_slots[i].owner_pid == parent->pid &&
            spawn_slots[i].cleanup_token == cleanup_token) {
            slot = &spawn_slots[i];
            pid = slot->pid;
            break;
        }
    }
    pros_ticket_lock_release(&spawn_slots_lock, flags);
    if (!slot || pid == 0u)
        return PROS_PROCESS_SPAWN_EINVAL;

    if (__atomic_load_n(&slot->process.state, __ATOMIC_ACQUIRE) !=
        PROS_PROCESS_ZOMBIE) {
        int exit_rc = process_exit(&slot->process, exit_code);
        if (exit_rc != 0 &&
            __atomic_load_n(&slot->process.state, __ATOMIC_ACQUIRE) !=
                PROS_PROCESS_ZOMBIE)
            return PROS_PROCESS_SPAWN_EBUSY;
    }
    if (process_wait(parent, pid, &exit_code) != 0)
        return PROS_PROCESS_SPAWN_EBUSY;

    spawn_slot_release(slot);
    return PROS_PROCESS_SPAWN_OK;
}

void pros_process_spawn_note_reaped(struct pros_process *parent,
                                    uint64_t child_pid)
{
    if (!parent || child_pid == 0u)
        return;
    uint64_t flags = pros_ticket_lock_acquire(&spawn_slots_lock);
    for (uint32_t i = 0u; i < PROS_PROCESS_SPAWN_SLOTS; ++i) {
        struct pros_process_spawn_slot *slot = &spawn_slots[i];
        if (slot->used && !slot->cleanup_pending &&
            slot->owner_pid == parent->pid && slot->pid == child_pid) {
            memset(slot, 0, sizeof(*slot));
            break;
        }
    }
    pros_ticket_lock_release(&spawn_slots_lock, flags);
}

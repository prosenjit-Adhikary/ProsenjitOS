#include "process.h"
#include "memory.h"
#include "abi/windows_peb.h"
#include "ipc.h"
#include <stddef.h>
#include "heap.h"
#include "../../include/abi/syscall.h"
#include "paging.h"
#include "thread.h"
#include "security_monitor.h"
#include "security_exec.h"
#include "elf_loader.h"
#include "windows_loader.h"
#include "vfs.h"
#include "linux_vfs_fd.h"
#include "wait_worker.h"

static uint64_t process_irq_depth;

#define PROCESS_WINDOWS_ARGUMENT_MAX_COUNT 128u
#define PROCESS_WINDOWS_ARGUMENT_MAX_BYTES 1024u
#define PROCESS_WINDOWS_COMMAND_LINE_MAX_UNITS 1000u
#define PROCESS_WINDOWS_ENVIRONMENT_MAX_BYTES 4096u

static int process_windows_command_line_build(
    const char *const *argv, uint32_t argc,
    const uint16_t *fallback_image_path, uint16_t fallback_image_path_bytes,
    uint16_t *output, uint16_t *bytes_out);
static int process_windows_environment_build(
    const char *const *envp, uint32_t envc,
    uint16_t *output, uint32_t *bytes_out);

static uint64_t process_irq_save(void) {
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    if (process_irq_depth != UINT64_MAX)
        ++process_irq_depth;
    return flags;
}

static void process_irq_restore(uint64_t flags) {
    if (process_irq_depth != 0u)
        --process_irq_depth;
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
}

/*
 * Provider callbacks may temporarily enable interrupts only when no
 * process-registry/lifecycle IRQ critical section is active on this CPU.
 * This check preserves the caller's IF state and is intentionally UP-only.
 */
int process_vfs_callback_context_safe(void) {
    uint64_t flags;
    int safe;
    __asm__ volatile ("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    safe = process_irq_depth == 0u;
    __asm__ volatile ("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
    return safe;
}


extern int paging_switch_kernel(void);

static struct pros_process *current_process;
static int process_is_live(const struct pros_process *process);
static int process_is_active(const struct pros_process *process);
static int process_release_resources(struct pros_process *process);
static int process_has_children(const struct pros_process *process);
static int process_waitable_notify(struct pros_process *process);
static struct pros_process *process_list;
static uint64_t next_pid = 1;

static enum pros_process_spawn_test_failpoint process_spawn_failpoint;
static uint8_t process_test_fail_register;

/*
 * Bounded kernel-owned descriptor pairs. The pool is UP-only and is released
 * only after successful rollback or final process unregister.
 */
#define PROS_PROCESS_OWNED_SLOT_COUNT 16u
static struct pros_process process_owned_slots[PROS_PROCESS_OWNED_SLOT_COUNT];
static struct pros_thread process_owned_threads[PROS_PROCESS_OWNED_SLOT_COUNT];
static uint8_t process_owned_slot_used[PROS_PROCESS_OWNED_SLOT_COUNT];
static uint64_t process_next_owned_tid = 0x8000000000000000ULL;

#define PROS_PROCESS_EXEC_STAGE_SLOT_COUNT 2u
#define PROCESS_EXEC_STAGE_FREE 0u
#define PROCESS_EXEC_STAGE_ACTIVE 1u
#define PROCESS_EXEC_STAGE_PENDING_CLOSE 2u
#define PROCESS_EXEC_STAGE_RETRYING 3u
#define PROCESS_EXEC_STAGE_PENDING_RELEASE 4u

struct process_exec_stage_slot {
    struct pros_vfs_file file;
    struct pros_vfs_mount *mount;
    uint8_t *image;
    uint64_t token;
    uint8_t state;
};

static struct process_exec_stage_slot
    process_exec_stage_slots[PROS_PROCESS_EXEC_STAGE_SLOT_COUNT];
static uint64_t process_exec_next_cleanup_token = 1u;

static int process_owned_slot_index(const struct pros_process *process)
{
    if (!process)
        return -1;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (&process_owned_slots[i] == process)
            return (int)i;
    return -1;
}

static void process_owned_slot_release(const struct pros_process *process)
{
    int index = process_owned_slot_index(process);
    if (index >= 0)
        process_owned_slot_used[(uint32_t)index] = 0u;
}

/*
 * Owned process storage outlives registry/reap while external HANDLE refs
 * remain. The last object reference, not process_unregister(), releases the
 * bounded slot. The callback runs outside object_handle_lock and is UP-only.
 */
static void process_owned_process_finalizer(struct pros_object *object,
                                            void *context)
{
    uintptr_t encoded = (uintptr_t)context;
    uint64_t irq_flags;
    uint32_t index;
    struct pros_process *process;

    if (!object || encoded == 0u ||
        encoded > PROS_PROCESS_OWNED_SLOT_COUNT)
        return;
    index = (uint32_t)encoded - 1u;
    process = &process_owned_slots[index];
    if (&process->object != object ||
        object->type != PROS_OBJECT_NONE || object->refcount != 0u)
        return;

    irq_flags = process_irq_save();
    if (process_owned_slot_used[index] &&
        process->state == PROS_PROCESS_DEAD)
        process_owned_slot_release(process);
    process_irq_restore(irq_flags);
}

/*
 * Validate the owner reference plus the per-thread parent-object anchors.
 * Only fixed-pool process storage may carry additional external HANDLE refs
 * across registry unlink; caller-owned records require exactly owner+anchors.
 */
static int process_object_reap_refs_valid(const struct pros_process *process)
{
    int owned_slot;
    if (!process || process->object.type != PROS_OBJECT_PROCESS ||
        process->object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        process->object.reserved != 0u ||
        (process->object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        process->object.refcount == 0u ||
        process->owned_storage > 1u)
        return 0;

    owned_slot = process_owned_slot_index(process);
    if (owned_slot < 0)
        return process->owned_storage == 0u &&
               process->thread_object_anchors != UINT32_MAX &&
               process->object.refcount ==
                   1u + process->thread_object_anchors &&
               process->object.finalizer == 0 &&
               process->object.finalizer_context == 0;

    return process->owned_storage == 1u &&
           process->thread_object_anchors < process->object.refcount &&
           process->object.finalizer == process_owned_process_finalizer &&
           process->object.finalizer_context ==
               (void *)(uintptr_t)((uint32_t)owned_slot + 1u);
}

/*
 * Called only after the file has been closed. On mount-release failure the
 * slot retains its mount pointer/token so the caller can retry cleanup.
 */
static int process_exec_stage_release(uint32_t index)
{
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int rc;
    if (index >= PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return PROS_VFS_EINVAL;
    slot = &process_exec_stage_slots[index];
    if (slot->file.open)
        return PROS_VFS_EBUSY;
    if (slot->image) {
        kfree(slot->image);
        slot->image = 0;
    }
    if (slot->mount) {
        rc = vfs_mount_release(slot->mount);
        if (rc != PROS_VFS_OK)
            return rc;
        slot->mount = 0;
    }
    irq_flags = process_irq_save();
    slot->file = (struct pros_vfs_file){0};
    slot->token = 0u;
    slot->state = PROCESS_EXEC_STAGE_FREE;
    process_irq_restore(irq_flags);
    return PROS_VFS_OK;
}

static int process_exec_stage_close(struct process_exec_stage_slot *slot)
{
    if (!slot)
        return PROS_VFS_EINVAL;
    if (!slot->file.open)
        return PROS_VFS_OK;
    return vfs_file_close(&slot->file);
}

static int process_exec_stage_fail(uint32_t index, int primary_rc,
                                   uint64_t *cleanup_token_out)
{
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int close_rc, release_rc;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (index >= PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return primary_rc;
    slot = &process_exec_stage_slots[index];
    close_rc = process_exec_stage_close(slot);
    if (close_rc != PROS_VFS_OK) {
        if (slot->image) {
            kfree(slot->image);
            slot->image = 0;
        }
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        if (cleanup_token_out)
            *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return close_rc;
    }
    release_rc = process_exec_stage_release(index);
    if (release_rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        if (cleanup_token_out)
            *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return release_rc;
    }
    return primary_rc;
}

void process_register_test_fail_once(void) {
    process_test_fail_register = 1u;
}

void process_spawn_test_fail_once(
    enum pros_process_spawn_test_failpoint failpoint) {
    process_spawn_failpoint = failpoint;
}

static int process_spawn_test_should_fail(
    enum pros_process_spawn_test_failpoint failpoint) {
    if (process_spawn_failpoint != failpoint)
        return 0;
    process_spawn_failpoint = PROS_PROCESS_SPAWN_FAIL_NONE;
    return 1;
}

int process_manager_init(void) {
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i)
        if (process_exec_stage_slots[i].state != PROCESS_EXEC_STAGE_FREE)
            return -1;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (process_owned_slot_used[i])
            return -1;

    process_list = 0;
    current_process = 0;
    next_pid = 1u;
    process_next_owned_tid = 0x8000000000000000ULL;
    process_exec_next_cleanup_token = 1u;
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        process_exec_stage_slots[i].file = (struct pros_vfs_file){0};
        process_exec_stage_slots[i].mount = 0;
        process_exec_stage_slots[i].image = 0;
        process_exec_stage_slots[i].token = 0u;
        process_exec_stage_slots[i].state = PROCESS_EXEC_STAGE_FREE;
    }
    return 0;
}

struct pros_process *process_lookup(uint64_t pid) {
    for (struct pros_process *p = process_list; p; p = p->next)
        if (p->pid == pid && p->state != PROS_PROCESS_DEAD)
            return p;
    return 0;
}

static int process_registry_has_pid(uint64_t pid) {
    if (pid == 0u) return 0;
    for (const struct pros_process *entry = process_list; entry;
         entry = entry->next)
        if (entry->pid == pid) return 1;
    return 0;
}

static int process_handle_table_empty(const struct pros_process *process) {
    if (!process || handle_table_can_close_all(&process->handles) != 0)
        return 0;
    for (uint32_t i = 0; i < PROSENJIT_HANDLE_MAX; ++i) {
        const struct pros_handle_entry *entry = &process->handles.entries[i];
        if (entry->object || entry->rights != 0u)
            return 0;
    }
    return 1;
}

int process_register(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    if (process_test_fail_register) {
        process_test_fail_register = 0u;
        process_irq_restore(irq_flags);
        return -1;
    }
    if (!process_is_live(process) || process->pid == 0 ||
        process_registry_has_pid(process->pid)) {
        process_irq_restore(irq_flags);
        return -1;
    }
    process->next = process_list;
    process_list = process;
    if (process->pid >= next_pid) {
        if (process->pid == UINT64_MAX)
            next_pid = UINT64_MAX;
        else
            next_pid = process->pid + 1;
    }
    process_irq_restore(irq_flags);
    return 0;
}

int process_unregister(struct pros_process *process) {
    uint64_t irq_flags = process_irq_save();
    if (!process) {
        process_irq_restore(irq_flags);
        return -1;
    }

    int owned_slot = process_owned_slot_index(process);
    struct pros_process **link = &process_list;
    while (*link && *link != process) link = &(*link)->next;
    if (!*link || process->teardown_busy ||
        process->waitable_waiter_count != 0u ||
        process->waitable_waiter_refs != 0u ||
        process->state != PROS_PROCESS_DEAD ||
        !process_object_reap_refs_valid(process) ||
        process->object.type != PROS_OBJECT_PROCESS ||
        process->object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        process->object.reserved != 0u ||
        (process->object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        process->object.refcount == 0u ||
        process->owned_storage > 1u ||
        (owned_slot < 0 && process->owned_storage != 0u) ||
        (owned_slot >= 0 && process->owned_storage != 1u) ||
        (owned_slot < 0 &&
         (process->thread_object_anchors == UINT32_MAX ||
          process->object.refcount !=
              1u + process->thread_object_anchors)) ||
        (owned_slot >= 0 &&
         (process->object.finalizer != process_owned_process_finalizer ||
          process->object.finalizer_context !=
              (void *)(uintptr_t)((uint32_t)owned_slot + 1u))) ||
        process->address_space.root != 0 ||
        process->address_space.owned_pages != 0 ||
        process->windows_image_backing_physical != 0u ||
        process->windows_image_backing_pages != 0u ||
        process->windows_modules != 0 ||
        process->windows_module_count != 0u ||
        !process_handle_table_empty(process) ||
        (process->windows_handles &&
         pros_win_handle_table_empty(process->windows_handles) != 0) ||
        (process->linux_fds &&
         pros_linux_fd_table_empty(process->linux_fds) != 0) ||
        process->root_mount != 0 ||
        process_has_children(process) ||
        thread_process_has_live(process) || thread_process_is_current(process)) {
        process_irq_restore(irq_flags);
        return -1;
    }

    /* All externally owned resources must already be gone before unlink. */
    if (thread_reap_process(process) != 0) {
        process_irq_restore(irq_flags);
        return -1;
    }

    *link = process->next;
    process->next = 0;
    if (current_process == process) {
        if (paging_switch_kernel() != 0) {
            /* The root is already empty; keep registry ownership if switch fails. */
            process->next = *link;
            *link = process;
            process_irq_restore(irq_flags);
            return -1;
        }
        current_process = 0;
    }

    /*
     * Security telemetry is lifetime-scoped. At final reap, discard
     * the PID's monitor state before the process object disappears,
     * so no historical score/action can leak into a later lifetime.
     */
    (void)pros_security_monitor_clear(process->pid);

    /* Empty guest namespaces may be reclaimed here even when a caller
     * performed the address-space teardown directly before unregister. */
    if (process->windows_handles) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
    }
    if (process->linux_fds) {
        kfree(process->linux_fds);
        process->linux_fds = 0;
    }

    /*
     * Drop the registry/owner reference after unlink. A retained process
     * HANDLE keeps an owned pool descriptor alive; its final close invokes
     * process_owned_process_finalizer() and only then recycles the slot.
     */
    int rc = object_release(&process->object);
    process_irq_restore(irq_flags);
    return rc == 0 ? 0 : -1;
}


static int process_is_live(const struct pros_process *process) {
    return process && process->object.type == PROS_OBJECT_PROCESS &&
           process->object.refcount != 0;
}

static int process_is_active(const struct pros_process *process) {
    return process_is_live(process) &&
           process->state != PROS_PROCESS_ZOMBIE &&
           process->state != PROS_PROCESS_DEAD;
}

/*
 * Attach one stable DLL image shadow to an unpublished process. The caller
 * transfers the contiguous backing allocation only on success. Names are
 * strict ASCII DLL basenames; no path resolution occurs in this ownership API.
 */
int process_windows_module_attach(
    struct pros_process *process, const char *dll_name,
    uint64_t image_base, uint64_t image_size,
    uint64_t backing_physical, uint64_t backing_pages,
    const struct pros_win_pe_image *metadata)
{
    uint32_t name_length = 0u;
    uint64_t backing_bytes;
    struct pros_win_process_module *modules;

    if (!process || !dll_name || !metadata || image_base == 0u ||
        image_size == 0u || image_size > (64u * 1024u * 1024u) ||
        backing_physical == 0u || backing_pages == 0u ||
        image_size != metadata->image_size ||
        metadata->section_count > PROS_WIN_PE_MAX_SECTIONS ||
        ((metadata->export_rva == 0u) != (metadata->export_size == 0u)) ||
        metadata->export_rva > image_size ||
        metadata->export_size > image_size - metadata->export_rva ||
        image_base < 0x0000008000000000ULL ||
        image_base >= 0x0000800000000000ULL ||
        (image_base & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        image_size > 0x0000800000000000ULL - image_base ||
        (image_size & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        (backing_physical & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        backing_pages > UINT64_MAX / PROSENJIT_PAGE_SIZE ||
        (process->windows_modules == 0) !=
            (process->windows_module_count == 0u))
        return -1;
    backing_bytes = backing_pages * PROSENJIT_PAGE_SIZE;
    if (image_size > backing_bytes ||
        backing_physical > UINT64_MAX - backing_bytes)
        return -1;
    /* Never accept aliased physical ownership: teardown frees every shadow. */
    if (process->windows_image_backing_physical != 0u ||
        process->windows_image_backing_pages != 0u) {
        uint64_t main_bytes;
        if (process->windows_image_backing_physical == 0u ||
            process->windows_image_backing_pages == 0u ||
            process->windows_image_backing_pages >
                UINT64_MAX / PROSENJIT_PAGE_SIZE)
            return -1;
        main_bytes = process->windows_image_backing_pages *
                     PROSENJIT_PAGE_SIZE;
        if (process->windows_image_backing_physical > UINT64_MAX - main_bytes ||
            (backing_physical < process->windows_image_backing_physical + main_bytes &&
             process->windows_image_backing_physical < backing_physical + backing_bytes))
            return -1;
    }

    while (name_length < PROS_WIN_PROCESS_MODULE_NAME_MAX &&
           dll_name[name_length] != '\0') {
        uint8_t ch = (uint8_t)dll_name[name_length];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-'))
            return -1;
        ++name_length;
    }
    if (name_length < 5u ||
        name_length >= PROS_WIN_PROCESS_MODULE_NAME_MAX ||
        dll_name[name_length - 4u] != '.' ||
        (dll_name[name_length - 3u] != 'd' && dll_name[name_length - 3u] != 'D') ||
        (dll_name[name_length - 2u] != 'l' && dll_name[name_length - 2u] != 'L') ||
        (dll_name[name_length - 1u] != 'l' && dll_name[name_length - 1u] != 'L'))
        return -1;

    if (process->state != PROS_PROCESS_NEW || !process->address_space.root ||
        process->windows_module_count >= PROS_WIN_PROCESS_MODULE_MAX)
        return -2;

    if (process->windows_modules) {
        for (uint32_t i = 0u; i < process->windows_module_count; ++i) {
            const char *existing = process->windows_modules[i].name;
            uint32_t j = 0u;
            while (existing[j] != '\0' && dll_name[j] != '\0') {
                uint8_t a = (uint8_t)existing[j], b = (uint8_t)dll_name[j];
                if (a >= 'A' && a <= 'Z') a = (uint8_t)(a + ('a' - 'A'));
                if (b >= 'A' && b <= 'Z') b = (uint8_t)(b + ('a' - 'A'));
                if (a != b) break;
                ++j;
            }
            if (existing[j] == '\0' && dll_name[j] == '\0')
                return -3;
            if (process->windows_modules[i].image_base == image_base)
                return -3;
            if (process->windows_modules[i].backing_physical == 0u ||
                process->windows_modules[i].backing_pages == 0u ||
                process->windows_modules[i].backing_pages >
                    UINT64_MAX / PROSENJIT_PAGE_SIZE)
                return -3;
            uint64_t existing_bytes =
                process->windows_modules[i].backing_pages * PROSENJIT_PAGE_SIZE;
            if (process->windows_modules[i].backing_physical >
                    UINT64_MAX - existing_bytes ||
                (backing_physical <
                     process->windows_modules[i].backing_physical + existing_bytes &&
                 process->windows_modules[i].backing_physical <
                     backing_physical + backing_bytes))
                return -3;
        }
    }

    modules = process->windows_modules;
    if (!modules) {
        modules = (struct pros_win_process_module *)kmalloc(
            sizeof(*modules) * PROS_WIN_PROCESS_MODULE_MAX);
        if (!modules)
            return -4;
        for (uint32_t i = 0u; i < PROS_WIN_PROCESS_MODULE_MAX; ++i)
            for (uint32_t n = 0u; n < sizeof(*modules); ++n)
                ((uint8_t *)&modules[i])[n] = 0u;
    }

    struct pros_win_process_module *entry =
        &modules[process->windows_module_count];
    for (uint32_t i = 0u; i < name_length; ++i)
        entry->name[i] = dll_name[i];
    entry->name[name_length] = '\0';
    entry->image_base = image_base;
    entry->image_size = image_size;
    entry->backing_physical = backing_physical;
    entry->backing_pages = backing_pages;
    entry->metadata = *metadata;
    process->windows_modules = modules;
    ++process->windows_module_count;
    return 0;
}

static int process_has_children(const struct pros_process *process) {
    if (!process) return 0;
    /*
     * A DEAD child remains a live registry object until final unregister.
     * Its parent pointer must not outlive the parent storage, even if the
     * child's PID is already hidden from ordinary process_lookup().
     */
    for (struct pros_process *child = process_list; child; child = child->next)
        if (child->parent == process)
            return 1;
    return 0;
}

static int process_release_resources(struct pros_process *process) {
    if (!process || handle_table_close_all(&process->handles) != 0)
        return -1;
    /*
     * Typed VFS final-close callbacks require an interruptible context.
     * Never let this general cleanup helper enter them from a process
     * registry/lifecycle IRQ critical section.
     */
    if (process->linux_fds &&
        pros_linux_fd_table_empty(process->linux_fds) != 0 &&
        !process_vfs_callback_context_safe())
        return -1;
    if (process->windows_handles &&
        pros_win_handle_table_close_all(process->windows_handles) != 0)
        return -1;
    if (process->linux_fds &&
        pros_linux_fd_table_close_all(process->linux_fds) != 0)
        return -1;
    /* Drop namespace ownership before page-table teardown; a failed later
     * address-space destroy can be retried without double-releasing the mount. */
    if (process->root_mount) {
        if (vfs_mount_release(process->root_mount) != PROS_VFS_OK)
            return -2;
        process->root_mount = 0;
    }
    /*
     * Keep empty namespace tables allocated until address-space destruction
     * succeeds. If page-table teardown fails, a later wait must still have a
     * valid zombie/table owner from which to resume cleanup.
     */
    int rc = address_space_destroy(&process->address_space);
    if (rc != 0)
        return rc;
    /* Keep the PE shadow alive until user mappings are gone. If release
     * fails, retain ownership fields so a later teardown retry is safe. */
    if (process->windows_image_backing_physical != 0u ||
        process->windows_image_backing_pages != 0u) {
        if (process->windows_image_backing_physical == 0u ||
            process->windows_image_backing_pages == 0u ||
            physical_page_free_contiguous(
                process->windows_image_backing_physical,
                process->windows_image_backing_pages) != 0)
            return -3;
        process->windows_image_backing_physical = 0u;
        process->windows_image_backing_pages = 0u;
        for (uint32_t i = 0u; i < sizeof(process->windows_image_metadata); ++i)
            ((uint8_t *)&process->windows_image_metadata)[i] = 0u;
    }
    /*
     * DLL shadows outlive user mappings. Release each allocation only after
     * address_space_destroy(); zero successful entries so a later retry never
     * double-frees them if a subsequent module allocation fails to release.
     */
    if (process->windows_modules) {
        for (uint32_t i = 0u; i < process->windows_module_count; ++i) {
            struct pros_win_process_module *module = &process->windows_modules[i];
            if (module->backing_physical == 0u && module->backing_pages == 0u)
                continue;
            if (module->backing_physical == 0u || module->backing_pages == 0u ||
                physical_page_free_contiguous(module->backing_physical,
                                              module->backing_pages) != 0)
                return -4;
            module->backing_physical = 0u;
            module->backing_pages = 0u;
        }
        kfree(process->windows_modules);
        process->windows_modules = 0;
        process->windows_module_count = 0u;
    } else if (process->windows_module_count != 0u) {
        return -4;
    }
    if (process->windows_handles) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
    }
    if (process->linux_fds) {
        kfree(process->linux_fds);
        process->linux_fds = 0;
    }
    return 0;
}

int process_init(struct pros_process *process,
                 uint64_t pid,
                 uint32_t security_level) {
    if (!process) return -1;
    if (security_level != PROS_SECURITY_LIMITED &&
        security_level != PROS_SECURITY_SUPER) return -1;
    if (address_space_create(&process->address_space) != 0) return -1;

    object_init(&process->object, PROS_OBJECT_PROCESS);
    /*
     * Only fixed-pool process descriptors need deferred storage reclamation.
     * Stack/externally-owned process records retain their existing owner rule.
     */
    int owned_index = process_owned_slot_index(process);
    process->owned_storage = owned_index >= 0 ? 1u : 0u;
    if (owned_index >= 0 &&
        object_set_finalizer(&process->object,
                             process_owned_process_finalizer,
                             (void *)(uintptr_t)((uint32_t)owned_index + 1u)) != 0) {
        (void)address_space_destroy(&process->address_space);
        (void)object_release_owner(&process->object);
        return -1;
    }
    process->pid = pid;
    process->parent_pid = 0;
    process->security_level = security_level;
    /*
     * Bootstrap identity: privileged processes map to root; limited
     * processes use their kernel-assigned PID only while it fits the v1
     * 32-bit on-disk UID/GID fields. Unknown identity fails closed.
     */
    process->uid = security_level == PROS_SECURITY_SUPER ? 0u :
        ((pid != 0u && pid < UINT32_MAX) ? (uint32_t)pid : UINT32_MAX);
    process->gid = process->uid;
    /*
     * Filesystem authority is not implied by the legacy security-level label.
     * Until a user/group database exists, use the kernel-assigned nonzero PID
     * as a bootstrap identity; values outside v1 on-disk range fail closed.
     */
    process->fs_identity_valid =
        (pid != 0u && pid < UINT32_MAX) ? 1u : 0u;
    process->fs_uid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_gid = process->fs_identity_valid ? (uint32_t)pid : UINT32_MAX;
    process->fs_identity_reserved[0] = 0u;
    process->fs_identity_reserved[1] = 0u;
    process->fs_identity_reserved[2] = 0u;
    process->root_mount = 0;
    process->windows_handles = 0;
    process->linux_fds = 0;
    process->state = PROS_PROCESS_NEW;
    process->exit_code = 0;
    process->quarantined = 0;
    process->quarantine_previous_state = 0;
    process->teardown_busy = 0u;
    process->thread_object_anchors = 0u;
    process->waitable_waiter_count = 0u;
    process->waitable_waiter_refs = 0u;
    for (uint32_t i = 0u; i < PROS_PROCESS_WAITERS_MAX; ++i)
        process->waitable_waiters[i] = 0;
    for (uint32_t i = 0u; i < sizeof(process->lifecycle_reserved); ++i)
        process->lifecycle_reserved[i] = 0u;
    process->user_entry = 0;
    process->user_stack_top = 0;
    process->windows_peb_user_va = 0u;
    process->windows_ldr_user_va = 0u;
    process->windows_process_parameters_user_va = 0u;
    process->windows_image_backing_physical = 0u;
    process->windows_image_backing_pages = 0u;
    process->windows_modules = 0;
    process->windows_module_count = 0u;
    for (uint32_t i = 0u; i < sizeof(process->windows_image_metadata); ++i)
        ((uint8_t *)&process->windows_image_metadata)[i] = 0u;
    process->parent = 0;
    process->next = 0;
    process->capability_policy = (security_level == PROS_SECURITY_SUPER)
        ? PROSENJIT_CAP_RIGHTS_ALL
        : (PROSENJIT_CAP_RIGHTS_ALL & ~PROSENJIT_CAP_ADMIN);
    process->syscall_policy = PROSENJIT_SYSCALL_POLICY_ALL;
    handle_table_init(&process->handles);
    process->windows_handles = (struct pros_win_handle_table *)
        kmalloc(sizeof(*process->windows_handles));
    if (!process->windows_handles) {
        (void)address_space_destroy(&process->address_space);
        (void)object_release_owner(&process->object);
        process->state = PROS_PROCESS_DEAD;
        return -1;
    }
    process->linux_fds = (struct pros_linux_fd_table *)
        kmalloc(sizeof(*process->linux_fds));
    if (!process->linux_fds) {
        kfree(process->windows_handles);
        process->windows_handles = 0;
        (void)address_space_destroy(&process->address_space);
        (void)object_release_owner(&process->object);
        process->state = PROS_PROCESS_DEAD;
        return -1;
    }
    pros_win_handle_table_init(process->windows_handles);
    pros_linux_fd_table_init(process->linux_fds);
    return 0;
}

int process_attach_windows_parameters(
    struct pros_process *process, uint64_t parameters_user_va,
    const struct pros_win_process_parameters_input *input)
{
    uint64_t irq_flags;
    uint64_t physical;
    uint64_t unmapped_physical = 0u;

    if (!process || !input ||
        (parameters_user_va & (PROSENJIT_PAGE_SIZE - 1u)) != 0u ||
        parameters_user_va < PROS_WIN_PROCESS_PARAMETERS_USER_MIN ||
        parameters_user_va >= PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT ||
        PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE >
            PROS_WIN_PROCESS_PARAMETERS_USER_LIMIT - parameters_user_va)
        return -1;

    irq_flags = process_irq_save();
    int attachable = process->state == PROS_PROCESS_NEW &&
                     process->address_space.root != 0 &&
                     process->windows_process_parameters_user_va == 0u &&
                     process->windows_ldr_user_va == 0u &&
                     process->windows_peb_user_va == 0u;
    process_irq_restore(irq_flags);
    if (!attachable)
        return -1;

    physical = physical_page_alloc_user_contiguous(
        PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE / PROSENJIT_PAGE_SIZE, 1u);
    if (!physical)
        return -1;

    if (pros_win_process_parameters_build(
            (void *)(uintptr_t)physical, parameters_user_va, input) != 0) {
        (void)physical_page_free_contiguous(
            physical, PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE /
                          PROSENJIT_PAGE_SIZE);
        return -1;
    }

    irq_flags = process_irq_save();
    if (process->state != PROS_PROCESS_NEW ||
        !process->address_space.root ||
        process->windows_process_parameters_user_va != 0u ||
        process->windows_peb_user_va != 0u ||
        address_space_map_user_page_owned_fresh(
            &process->address_space, parameters_user_va, physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        process_irq_restore(irq_flags);
        (void)physical_page_free_contiguous(
            physical, PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE /
                          PROSENJIT_PAGE_SIZE);
        return -1;
    }

    if (address_space_map_user_page_owned_fresh(
            &process->address_space,
            parameters_user_va + PROSENJIT_PAGE_SIZE,
            physical + PROSENJIT_PAGE_SIZE,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        if (address_space_unmap_user_page(&process->address_space,
                parameters_user_va, &unmapped_physical) != 0 ||
            unmapped_physical != physical) {
            /* Keep the first page address-space-owned; reclaim the
             * second page, which the failed map never transferred. */
            physical_page_free(physical + PROSENJIT_PAGE_SIZE);
            process_irq_restore(irq_flags);
            return -2;
        }
        process_irq_restore(irq_flags);
        (void)physical_page_free_contiguous(
            physical, PROS_WIN_PROCESS_PARAMETERS_MAPPING_SIZE /
                          PROSENJIT_PAGE_SIZE);
        return -1;
    }

    process->windows_process_parameters_user_va = parameters_user_va;
    process_irq_restore(irq_flags);
    return 0;
}

static int process_attach_windows_ldr(
    struct pros_process *process, uint64_t ldr_user_va,
    const struct pros_win_ldr_data_input *input)
{
    uint64_t irq_flags;
    uint64_t physical;
    if (!process || !input ||
        pros_win_peb_validate_user_address(ldr_user_va) != 0)
        return -1;

    irq_flags = process_irq_save();
    int attachable = process->state == PROS_PROCESS_NEW &&
                     process->address_space.root != 0 &&
                     process->windows_process_parameters_user_va != 0u &&
                     process->windows_ldr_user_va == 0u &&
                     process->windows_peb_user_va == 0u;
    process_irq_restore(irq_flags);
    if (!attachable)
        return -1;

    physical = physical_page_alloc_user();
    if (!physical)
        return -1;
    if (pros_win_ldr_data_build((void *)(uintptr_t)physical,
                                ldr_user_va, input) != 0) {
        physical_page_free(physical);
        return -1;
    }

    irq_flags = process_irq_save();
    if (process->state != PROS_PROCESS_NEW ||
        !process->address_space.root ||
        process->windows_process_parameters_user_va == 0u ||
        process->windows_ldr_user_va != 0u ||
        process->windows_peb_user_va != 0u ||
        address_space_map_user_page_owned_fresh(
            &process->address_space, ldr_user_va, physical,
            PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
        process_irq_restore(irq_flags);
        physical_page_free(physical);
        return -1;
    }
    process->windows_ldr_user_va = ldr_user_va;
    process_irq_restore(irq_flags);
    return 0;
}

int process_attach_windows_peb(struct pros_process *process,
                               uint64_t peb_user_va,
                               uint64_t image_base,
                               uint64_t ldr,
                               uint64_t process_parameters,
                               uint64_t process_heap,
                               uint32_t processor_count)
{
    uint64_t irq_flags;
    uint64_t physical;
    struct pros_win64_peb *peb;

    if (!process || pros_win_peb_validate_user_address(peb_user_va) != 0 ||
        processor_count == 0u)
        return -1;

    /* Fast preflight only; do not hold the lifecycle IRQ guard over PMM work. */
    irq_flags = process_irq_save();
    int attachable = process->state == PROS_PROCESS_NEW &&
                     process->address_space.root != 0 &&
                     process->windows_peb_user_va == 0u &&
                     ((ldr == 0u && process->windows_ldr_user_va == 0u) ||
                      ldr == process->windows_ldr_user_va) &&
                     process_parameters ==
                         process->windows_process_parameters_user_va;
    process_irq_restore(irq_flags);
    if (!attachable)
        return -1;

    physical = physical_page_alloc_user();
    if (!physical)
        return -1;
    peb = (struct pros_win64_peb *)(uintptr_t)physical;
    if (pros_win_peb_initialize(peb, peb_user_va, image_base, ldr,
                                process_parameters, process_heap,
                                processor_count) != 0) {
        physical_page_free(physical);
        return -1;
    }

    /*
     * Revalidate after allocation: abort/teardown or a competing attach may
     * have won while PMM and initialization ran with interrupts enabled.
     */
    irq_flags = process_irq_save();
    if (process->state != PROS_PROCESS_NEW || !process->address_space.root ||
        process->windows_peb_user_va != 0u ||
        !((ldr == 0u && process->windows_ldr_user_va == 0u) ||
          ldr == process->windows_ldr_user_va) ||
        process_parameters !=
            process->windows_process_parameters_user_va ||
        address_space_map_user_page_owned_fresh(&process->address_space,
                                          peb_user_va, physical,
                                          PROSENJIT_PAGE_WRITABLE |
                                          PROSENJIT_PAGE_NX) != 0) {
        process_irq_restore(irq_flags);
        physical_page_free(physical);
        return -1;
    }

    /* Publish only after the page is initialized and owned by the address space. */
    process->windows_peb_user_va = peb_user_va;
    process_irq_restore(irq_flags);
    return 0;
}

int process_create(struct pros_process *parent,
                   struct pros_process *child,
                   uint64_t pid,
                   uint32_t security_level) {
    if (!child || pid == 0) return -1;
    if (parent && !process_is_active(parent)) return -1;
    if (process_registry_has_pid(pid)) return -1;
    if (process_init(child, pid, security_level) != 0) return -1;
    if (parent && parent->root_mount &&
        process_set_root_mount(child, parent->root_mount) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -1 : -2;
    }
    /*
     * The lightweight process_create() path follows the same inheritance
     * contract as ELF spawn. Do this before registry publication so a partial
     * namespace copy is always reclaimed by the existing abort transaction.
     */
    if (parent && process_inherit_guest_namespaces(parent, child) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -3 : -2;
    }

    child->parent_pid = parent ? parent->pid : 0;
    child->parent = parent;
    child->state = PROS_PROCESS_READY;
    if (process_register(child) != 0) {
        int abort_rc = process_spawn_abort(child, 0);
        return abort_rc == 0 ? -1 : -2;
    }

    /*
     * Security-monitor state is keyed by PID. A PID may be reused only
     * after the previous process has been fully reaped, so discard any
     * historical monitor score before the new lifetime becomes observable.
     * This prevents inherited quarantine/block scores across PID reuse.
     */
    (void)pros_security_monitor_clear(child->pid);
    return 0;
}

int process_inherit_guest_namespaces(struct pros_process *parent,
                                     struct pros_process *child) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_active(parent) || !process_is_live(child) ||
        !parent->windows_handles || !parent->linux_fds ||
        !child->windows_handles || !child->linux_fds ||
        parent == child || child->state == PROS_PROCESS_ZOMBIE ||
        child->state == PROS_PROCESS_DEAD)
        goto out;
    if (pros_win_handle_table_inherit(parent->windows_handles,
                                      child->windows_handles) != 0)
        goto out;
    if (pros_linux_fd_table_inherit(parent->linux_fds,
                                    child->linux_fds) != 0) {
        (void)pros_win_handle_table_close_all(child->windows_handles);
        goto out;
    }
    rc = 0;
out:
    process_irq_restore(irq_flags);
    return rc;
}

static int process_pointer_registered(const struct pros_process *process);

uint64_t process_duplicate_guest_handle(
    struct pros_process *caller, uint64_t target_process_handle,
    uint64_t source_handle, uint32_t desired_access,
    uint8_t inheritable, uint8_t close_source) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROS_WIN_HANDLE_INVALID;
    struct pros_object *target_object = 0;
    uint64_t target_native_rights = 0u;

    if (!process_is_active(caller) || !process_pointer_registered(caller) ||
        !caller->windows_handles ||
        desired_access == 0u || (desired_access & ~PROS_WIN_ACCESS_ALL) != 0u ||
        inheritable > 1u || close_source > 1u)
        goto out;

    /*
     * The target must be named by a live process object HANDLE carrying the
     * dedicated DUP_HANDLE access right. A PID or raw process pointer supplied
     * by the guest is never accepted as authority.
     */
    if (pros_win_handle_acquire(caller->windows_handles,
            target_process_handle, PROS_WIN_ACCESS_DUP_HANDLE,
            PROS_OBJECT_PROCESS, &target_object,
            &target_native_rights) != 0)
        goto out;

    struct pros_process *target = (struct pros_process *)target_object;
    if ((target_native_rights & PROSENJIT_CAP_TRANSFER) != 0u &&
        process_pointer_registered(target) && process_is_active(target) &&
        target != caller &&
        target->windows_handles) {
        result = pros_win_handle_transfer(
            caller->windows_handles, target->windows_handles,
            source_handle, desired_access, inheritable, close_source);
    }

    if (object_release(target_object) != 0)
        result = PROS_WIN_HANDLE_INVALID;
out:
    process_irq_restore(irq_flags);
    return result;
}

/* Caller holds process IRQ exclusion when using this registry membership test. */
static int process_pointer_registered(const struct pros_process *process) {
    for (struct pros_process *it = process_list; it; it = it->next)
        if (it == process)
            return 1;
    return 0;
}

/*
 * General native ELF spawn transaction:
 *   NEW process -> load ELF/argv/envp -> prepare stable CPL3 thread frame
 *   -> enqueue thread -> publish process registry entry.
 *
 * The final publication is protected by the current UP interrupt exclusion.
 * This is not an SMP lock; the API must be upgraded before SMP is enabled.
 */
static int process_spawn_internal(struct pros_process *parent,
                         struct pros_process *child,
                         struct pros_thread *thread,
                         uint64_t pid, uint64_t tid, uint32_t security_level,
                         const uint8_t *image, uint64_t image_size,
                         const struct pros_file_admission_record *admission,
                         const char *const *argv, uint32_t argc,
                         const char *const *envp, uint32_t envc,
                         int windows_image,
                         const uint16_t *windows_image_path,
                         uint16_t windows_image_path_bytes,
                         const uint16_t *windows_command_line,
                         uint16_t windows_command_line_bytes,
                         const uint16_t *windows_environment,
                         uint32_t windows_environment_bytes) {
    if (!child || !thread || !image || image_size == 0u ||
        image_size > 0x02000000ULL || !admission ||
        pid == 0u || tid == 0u)
        return -1;

    /*
     * Bind the caller's VFS/security admission result to these exact bytes.
     * The record is kernel-produced; recomputing the digest prevents a
     * previously admitted image record from being reused for different data.
     */
    uint8_t image_digest[PROS_FILE_SHA256_BYTES];
    uint8_t digest_difference = 0u;
    pros_sha256(image, image_size, image_digest);
    for (uint32_t i = 0u; i < PROS_FILE_SHA256_BYTES; ++i)
        digest_difference |= (uint8_t)(image_digest[i] ^ admission->sha256[i]);
    if (digest_difference != 0u)
        return -24;

    uint64_t irq_flags = process_irq_save();
    if (process_pointer_registered(child) || process_lookup(pid) != 0) {
        process_irq_restore(irq_flags);
        return -2;
    }
    if (parent && !process_pointer_registered(parent)) {
        process_irq_restore(irq_flags);
        return -20;
    }
    if (parent && !process_is_active(parent)) {
        process_irq_restore(irq_flags);
        return -21;
    }
    if (parent && security_level > parent->security_level) {
        process_irq_restore(irq_flags);
        return -22;
    }
    if (parent && !(parent->capability_policy & PROSENJIT_CAP_EXECUTE)) {
        process_irq_restore(irq_flags);
        return -23;
    }

    if (process_init(child, pid, security_level) != 0) {
        process_irq_restore(irq_flags);
        return -3;
    }
    int failure_code = -7;
    child->parent = parent;
    if (parent && parent->root_mount &&
        process_set_root_mount(child, parent->root_mount) != 0) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -24 : -4000 + abort_rc;
    }
    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT)) {
        failure_code = -5001;
        goto rollback_process;
    }
    child->parent_pid = parent ? parent->pid : 0u;
    if (!child->fs_identity_valid) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -4 : -4000 + abort_rc;
    }
    /* A child starts with no inherited handles and cannot exceed its parent
     * capability or syscall policy, even when a kernel caller requests it. */
    if (parent) {
        child->capability_policy &= parent->capability_policy;
        child->syscall_policy &= parent->syscall_policy;
    }

    /*
     * Executable admission is mandatory for every native spawn. The caller
     * obtains this record from the VFS admission broker (or another explicit
     * kernel trust source); this boundary verifies the bytes and enforces
     * ALLOW/BLOCK/QUARANTINE before ELF mapping begins.
     */
    if (pros_security_exec_admit(child, admission, 0u, 0) !=
        PROS_SECURITY_EXEC_ALLOW) {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? -8 : -4000 + abort_rc;
    }

    /*
     * Native process creation inherits guest namespaces as part of the same
     * unpublished spawn transaction. Windows copies only inheritable HANDLEs;
     * Linux copies all open descriptors while preserving shared open-file
     * description identity. Any partial failure is rolled back by
     * process_spawn_abort() before the child can be scheduled or published.
     */
    if (parent && process_inherit_guest_namespaces(parent, child) != 0) {
        failure_code = -5008;
        goto rollback_process;
    }

    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_ADMISSION)) {
        failure_code = -5002;
        goto rollback_process;
    }

    uint64_t loaded_entry = 0u;
    uint64_t loaded_stack_top = 0u;
    uint64_t loaded_image_base = 0u;
    if (!windows_image) {
        struct pros_elf_load_result loaded;
        int loader_rc = pros_elf_load_with_args(child, image, image_size,
                                                 argv, argc, envp, envc,
                                                 &loaded);
        if (loader_rc != PROS_ELF_OK) {
            failure_code = -1000 + loader_rc;
            goto rollback_process;
        }
        loaded_entry = loaded.entry;
        loaded_stack_top = loaded.stack_top;
    } else {
        /*
         * Windows PE32+ startup is a distinct loader path. The native ELF
         * loader and its stack/ABI remain byte-for-byte on the other branch.
         * These fixed low user VAs are reserved for the bounded initial
         * PEB/TEB/process-parameters/stack bootstrap; the PE image allocator
         * chooses its own disjoint image window.
         */
        static const uint64_t peb_va = 0x0000008000002000ULL;
        static const uint64_t ldr_va = PROS_WIN_PEB_LDR_USER_VA;
        static const uint64_t parameters_va = 0x0000008000006000ULL;
        static const uint64_t stack_limit = 0x0000008000009000ULL;
        static const uint64_t stack_top = 0x000000800000A000ULL;
        static const uint16_t current_directory[] = {'C', ':', '\\'};
        static const uint16_t default_image_path[] = {
            '\\', '?', '?', '\\', 'C', ':', '\\',
            'p', 'r', 'o', 'g', 'r', 'a', 'm', '.', 'e', 'x', 'e'
        };
        static const uint16_t empty_environment[] = {0u, 0u};
        const uint16_t *effective_image_path = windows_image_path
                                                   ? windows_image_path
                                                   : default_image_path;
        uint16_t effective_image_path_bytes = windows_image_path
                                                   ? windows_image_path_bytes
                                                   : (uint16_t)sizeof(default_image_path);
        const uint16_t *effective_command_line = windows_command_line
                                                     ? windows_command_line
                                                     : effective_image_path;
        uint16_t effective_command_line_bytes = windows_command_line
                                                     ? windows_command_line_bytes
                                                     : effective_image_path_bytes;
        const uint16_t *effective_environment = windows_environment
                                                    ? windows_environment
                                                    : empty_environment;
        uint32_t effective_environment_bytes = windows_environment
                                                    ? windows_environment_bytes
                                                    : (uint32_t)sizeof(empty_environment);
        const struct pros_win_process_parameters_input parameters = {
            .current_directory = current_directory,
            .current_directory_bytes = sizeof(current_directory),
            .image_path = effective_image_path,
            .image_path_bytes = effective_image_path_bytes,
            .command_line = effective_command_line,
            .command_line_bytes = effective_command_line_bytes,
            .environment = effective_environment,
            .environment_bytes = effective_environment_bytes
        };
        struct pros_win_load_result loaded;
        int loader_rc = pros_windows_pe_load_image(child, image, image_size,
                                                    &loaded);
        if (loader_rc != PROS_WIN_LOADER_OK) {
            failure_code = -1100 + loader_rc;
            goto rollback_process;
        }
        loaded_entry = loaded.entry;
        loaded_image_base = loaded.image_base;

        uint64_t stack_page = physical_page_alloc_user();
        if (!stack_page) {
            failure_code = -2101;
            goto rollback_process;
        }
        for (uint64_t off = 0u; off < PROSENJIT_PAGE_SIZE; ++off)
            ((uint8_t *)(uintptr_t)stack_page)[off] = 0u;
        if (address_space_map_user_page_owned_fresh(
                &child->address_space, stack_limit, stack_page,
                PROSENJIT_PAGE_WRITABLE | PROSENJIT_PAGE_NX) != 0) {
            physical_page_free(stack_page);
            failure_code = -2102;
            goto rollback_process;
        }
        loaded_stack_top = stack_top;
        child->user_entry = loaded_entry;
        child->user_stack_top = loaded_stack_top;

        const struct pros_win_ldr_data_input ldr_input = {
            .image_base = loaded.image_base,
            .entry_point = loaded.entry,
            .image_size = loaded.image_size,
            .full_image_path = effective_image_path,
            .full_image_path_bytes = effective_image_path_bytes
        };
        if (process_attach_windows_parameters(child, parameters_va,
                                               &parameters) != 0 ||
            process_attach_windows_ldr(child, ldr_va, &ldr_input) != 0 ||
            process_attach_windows_peb(child, peb_va, loaded_image_base,
                                       ldr_va, parameters_va, 0u, 1u) != 0) {
            failure_code = -2103;
            goto rollback_process;
        }
    }
    if (process_spawn_test_should_fail(PROS_PROCESS_SPAWN_FAIL_AFTER_ELF_LOAD)) {
        failure_code = -5003;
        goto rollback_process;
    }

    child->user_entry = loaded_entry;
    child->user_stack_top = loaded_stack_top;

    if (thread_init(thread, child, tid, loaded_entry) != 0) {
        failure_code = -2001;
        goto rollback_process;
    }
    if (windows_image &&
        thread_attach_windows_teb(thread, 0x0000008000004000ULL,
                                  loaded_stack_top,
                                  loaded_stack_top - PROSENJIT_PAGE_SIZE) != 0) {
        failure_code = -2104;
        goto rollback_process;
    }
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_THREAD_INIT)) {
        failure_code = -5004;
        goto rollback_process;
    }
    if (thread_build_initial_user_frame(thread, loaded_entry,
                                        loaded_stack_top, 0u) != 0) {
        failure_code = -2002;
        goto rollback_process;
    }
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_USER_FRAME)) {
        failure_code = -5005;
        goto rollback_process;
    }

    /*
     * READY is an internal prepared state here. Interrupts remain disabled,
     * so neither lookup nor scheduling can observe the child until both
     * queue admission and process registration have succeeded.
     */
    child->state = PROS_PROCESS_READY;
    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_BEFORE_ENQUEUE)) {
        failure_code = -3003;
        goto rollback_process;
    }
    if (thread_enqueue(thread) != 0) {
        failure_code = -3001;
        goto rollback_thread;
    }

    if (process_spawn_test_should_fail(
            PROS_PROCESS_SPAWN_FAIL_AFTER_ENQUEUE)) {
        failure_code = -5007;
        goto rollback_thread;
    }

    if (process_register(child) != 0) {
        failure_code = -3002;
        goto rollback_thread;
    }

    (void)pros_security_monitor_clear(child->pid);
    process_irq_restore(irq_flags);
    return 0;

rollback_thread:
rollback_process:
    {
        int abort_rc = process_spawn_abort(child, thread);
        process_irq_restore(irq_flags);
        return abort_rc == 0 ? failure_code : -4000 + abort_rc;
    }
}

int process_spawn(struct pros_process *parent,
                  struct pros_process *child,
                  struct pros_thread *thread,
                  uint64_t pid, uint64_t tid, uint32_t security_level,
                  const uint8_t *image, uint64_t image_size,
                  const struct pros_file_admission_record *admission,
                  const char *const *argv, uint32_t argc,
                  const char *const *envp, uint32_t envc)
{
    return process_spawn_internal(parent, child, thread, pid, tid,
                                  security_level, image, image_size,
                                  admission, argv, argc, envp, envc, 0, 0, 0u, 0, 0u, 0, 0u);
}

int process_spawn_windows(struct pros_process *parent,
                          struct pros_process *child,
                          struct pros_thread *thread,
                          uint64_t pid, uint64_t tid,
                          uint32_t security_level,
                          const uint8_t *image, uint64_t image_size,
                          const struct pros_file_admission_record *admission)
{
    return process_spawn_internal(parent, child, thread, pid, tid,
                                  security_level, image, image_size,
                                  admission, 0, 0u, 0, 0u, 1, 0, 0u, 0, 0u, 0, 0u);
}


int process_spawn_abort(struct pros_process *child,
                        struct pros_thread *thread) {
    if (!child)
        return -1;
    (void)thread; /* Registry membership, not this hint, owns rollback. */
    uint64_t irq_flags = process_irq_save();
    if (process_pointer_registered(child)) {
        process_irq_restore(irq_flags);
        return -2;
    }
    /*
     * Before destructive cleanup, allow only the creator reference plus the
     * internal parent-object anchors held by this process's thread objects.
     * An additional external HANDLE is impossible before publication and
     * therefore remains a fail-closed rollback condition.
     */
    if (!process_object_reap_refs_valid(child) ||
        child->object.refcount != 1u + child->thread_object_anchors) {
        if (child->object.type == PROS_OBJECT_PROCESS &&
            child->object.refcount != 0u) {
            child->quarantined = 1u;
            child->quarantine_previous_state =
                (uint8_t)(child->state + 1u);
            child->state = PROS_PROCESS_BLOCKED;
        }
        process_irq_restore(irq_flags);
        return -5;
    }

    /*
     * Abort is retryable: if a preflight rejects, quarantine the unpublished
     * process so a queued thread cannot execute. A later call may retry after
     * the integrity problem has been repaired.
     */
    /* The supplied thread pointer is only a hint; the registry below is
     * authoritative. Never touch or reject an unrelated caller-owned thread. */

    /*
     * Never trust the caller's thread pointer as the complete ownership set.
     * The registry is authoritative: terminate every live child thread, then
     * preflight/reap every matching record even when the supplied pointer is
     * NULL or the caller passed a thread that was already detached.
     */
    if ((thread_process_has_live(child) &&
         thread_terminate_process(child) != 0) ||
        !thread_process_reapable(child) ||
        thread_reap_process(child) != 0) {
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -3;
    }

    if ((child->address_space.root || child->root_mount) &&
        process_release_resources(child) != 0) {
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -4;
    }

    child->quarantined = 0u;
    child->quarantine_previous_state = 0u;
    child->parent = 0;
    child->parent_pid = 0u;
    child->next = 0;
    child->user_entry = 0u;
    child->user_stack_top = 0u;
    child->windows_peb_user_va = 0u;
    child->windows_ldr_user_va = 0u;
    child->windows_process_parameters_user_va = 0u;
    child->state = PROS_PROCESS_DEAD;
    if (object_release_owner(&child->object) != 0) {
        /* Rollback is unpublished; any unexpected extra ref fails closed. */
        child->quarantined = 1u;
        child->quarantine_previous_state =
            (uint8_t)(child->state + 1u);
        child->state = PROS_PROCESS_BLOCKED;
        process_irq_restore(irq_flags);
        return -5;
    }
    /* The owned-process finalizer releases the slot after its final ref. */
    process_irq_restore(irq_flags);
    return 0;
}



/* Replace a process namespace binding without losing the old mount on failure. */
int process_set_root_mount(struct pros_process *process,
                           struct pros_vfs_mount *mount) {
    uint64_t irq_flags = process_irq_save();
    if (!process_is_active(process) || process->quarantined) {
        process_irq_restore(irq_flags);
        return -1;
    }
    if (process->root_mount == mount) {
        process_irq_restore(irq_flags);
        return 0;
    }
    if (mount && vfs_mount_retain(mount) != PROS_VFS_OK) {
        process_irq_restore(irq_flags);
        return -2;
    }
    struct pros_vfs_mount *previous = process->root_mount;
    if (previous && vfs_mount_release(previous) != PROS_VFS_OK) {
        /* The just-acquired reference is still ours; release it on rollback. */
        if (mount && vfs_mount_release(mount) != PROS_VFS_OK) {
            process->quarantined = 1u;
            process->quarantine_previous_state = (uint8_t)(process->state + 1u);
            process->state = PROS_PROCESS_BLOCKED;
        }
        process_irq_restore(irq_flags);
        return -3;
    }
    process->root_mount = mount;
    process_irq_restore(irq_flags);
    return 0;
}

/*
 * Reserve stable kernel-owned process/thread descriptors and delegate all
 * admission, ELF mapping, frame construction and publication to process_spawn.
 */
int process_spawn_owned(struct pros_process *parent, uint32_t security_level,
                        const uint8_t *image, uint64_t image_size,
                        const struct pros_file_admission_record *admission,
                        const char *const *argv, uint32_t argc,
                        const char *const *envp, uint32_t envc,
                        uint64_t *pid_out)
{
    uint64_t irq_flags;
    uint32_t slot = PROS_PROCESS_OWNED_SLOT_COUNT;
    uint64_t pid, tid;
    struct pros_process *child;
    struct pros_thread *thread;
    int rc;

    if (pid_out)
        *pid_out = 0u;
    if (!pid_out || !image || image_size == 0u || !admission)
        return PROS_VFS_EINVAL;

    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        if (!process_owned_slot_used[i]) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_PROCESS_OWNED_SLOT_COUNT ||
        next_pid == 0u || next_pid == UINT64_MAX ||
        process_next_owned_tid == 0u ||
        process_next_owned_tid == UINT64_MAX) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }

    pid = next_pid++;
    tid = process_next_owned_tid++;
    child = &process_owned_slots[slot];
    thread = &process_owned_threads[slot];
    process_owned_slot_used[slot] = 1u;
    *pid_out = pid;
    process_irq_restore(irq_flags);

    rc = process_spawn(parent, child, thread, pid, tid, security_level,
                       image, image_size, admission, argv, argc, envp, envc);
    if (rc != 0) {
        irq_flags = process_irq_save();
        /*
         * Successful rollback releases the slot in process_spawn_abort.
         * Early validation failures occur before process_init; release only
         * those reservations that do not contain a live/quarantined object.
         */
        if (child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u)
            process_owned_slot_release(child);
        process_irq_restore(irq_flags);
        return rc;
    }
    return PROS_VFS_OK;
}

/*
 * Reserve a stable kernel-owned process/thread pair for a Windows PE image.
 * Admission, PE mapping, PEB/parameters/TEB setup, first-frame construction,
 * queue admission and publication use the same rollback transaction as the
 * caller-owned Windows entry point.
 */
int process_spawn_windows_owned(
    struct pros_process *parent, uint32_t security_level,
    const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    uint64_t *pid_out)
{
    uint64_t irq_flags;
    uint32_t slot = PROS_PROCESS_OWNED_SLOT_COUNT;
    uint64_t pid, tid;
    struct pros_process *child;
    struct pros_thread *thread;
    int rc;

    if (pid_out)
        *pid_out = 0u;
    if (!pid_out || !image || image_size == 0u || !admission)
        return PROS_VFS_EINVAL;

    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        if (!process_owned_slot_used[i]) {
            slot = i;
            break;
        }
    }
    if (slot == PROS_PROCESS_OWNED_SLOT_COUNT ||
        next_pid == 0u || next_pid == UINT64_MAX ||
        process_next_owned_tid == 0u ||
        process_next_owned_tid == UINT64_MAX) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }

    pid = next_pid++;
    tid = process_next_owned_tid++;
    child = &process_owned_slots[slot];
    thread = &process_owned_threads[slot];
    process_owned_slot_used[slot] = 1u;
    *pid_out = pid;
    process_irq_restore(irq_flags);

    rc = process_spawn_windows(parent, child, thread, pid, tid,
                               security_level, image, image_size, admission);
    if (rc != 0) {
        irq_flags = process_irq_save();
        if (child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u)
            process_owned_slot_release(child);
        process_irq_restore(irq_flags);
        return rc;
    }
    return PROS_VFS_OK;
}

/* Owned PE spawn variant carrying the actual VFS path into process parameters. */
static int process_spawn_windows_owned_path(
    struct pros_process *parent, uint32_t security_level,
    const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const uint16_t *windows_path, uint16_t windows_path_bytes,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc,
    uint64_t *pid_out)
{
    uint64_t irq_flags;
    uint32_t slot = PROS_PROCESS_OWNED_SLOT_COUNT;
    uint64_t pid, tid;
    struct pros_process *child;
    struct pros_thread *thread;
    int rc;
    uint16_t *windows_command_line = 0;
    uint16_t *windows_environment = 0;
    uint16_t windows_command_line_bytes = 0u;
    uint32_t windows_environment_bytes = 0u;
    if (pid_out) *pid_out = 0u;
    if (!pid_out || !image || image_size == 0u || !admission ||
        !windows_path || windows_path_bytes == 0u ||
        (windows_path_bytes & 1u) != 0u ||
        (argc != 0u && !argv) || (envc != 0u && !envp))
        return PROS_VFS_EINVAL;
    windows_command_line = (uint16_t *)kmalloc(
        PROCESS_WINDOWS_COMMAND_LINE_MAX_UNITS * sizeof(uint16_t));
    windows_environment = (uint16_t *)kmalloc(
        PROCESS_WINDOWS_ENVIRONMENT_MAX_BYTES);
    if (!windows_command_line || !windows_environment) {
        if (windows_command_line) kfree(windows_command_line);
        if (windows_environment) kfree(windows_environment);
        return PROS_VFS_ENOSPC;
    }
    rc = process_windows_command_line_build(
        argv, argc, windows_path, windows_path_bytes,
        windows_command_line, &windows_command_line_bytes);
    if (rc == PROS_VFS_OK)
        rc = process_windows_environment_build(
            envp, envc, windows_environment, &windows_environment_bytes);
    if (rc != PROS_VFS_OK) {
        kfree(windows_command_line);
        kfree(windows_environment);
        return rc;
    }
    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (!process_owned_slot_used[i]) { slot = i; break; }
    if (slot == PROS_PROCESS_OWNED_SLOT_COUNT ||
        next_pid == 0u || next_pid == UINT64_MAX ||
        process_next_owned_tid == 0u || process_next_owned_tid == UINT64_MAX) {
        process_irq_restore(irq_flags);
        kfree(windows_command_line);
        kfree(windows_environment);
        return PROS_VFS_EBUSY;
    }
    pid = next_pid++;
    tid = process_next_owned_tid++;
    child = &process_owned_slots[slot];
    thread = &process_owned_threads[slot];
    process_owned_slot_used[slot] = 1u;
    *pid_out = pid;
    process_irq_restore(irq_flags);
    rc = process_spawn_internal(parent, child, thread, pid, tid,
                                security_level, image, image_size, admission,
                                0, 0u, 0, 0u, 1,
                                windows_path, windows_path_bytes,
                                windows_command_line, windows_command_line_bytes,
                                windows_environment, windows_environment_bytes);
    if (rc != 0) {
        irq_flags = process_irq_save();
        if (child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u)
            process_owned_slot_release(child);
        process_irq_restore(irq_flags);
        kfree(windows_command_line);
        kfree(windows_environment);
        return rc;
    }
    kfree(windows_command_line);
    kfree(windows_environment);
    return PROS_VFS_OK;
}

int process_spawn_owned_retry_abort(uint64_t pid)
{
    if (pid == 0u)
        return PROS_VFS_EINVAL;
    uint64_t irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        struct pros_process *child = &process_owned_slots[i];
        if (process_owned_slot_used[i] && child->pid == pid &&
            child->object.type == PROS_OBJECT_PROCESS &&
            child->object.refcount != 0u) {
            int rc = process_spawn_abort(child, &process_owned_threads[i]);
            process_irq_restore(irq_flags);
            return rc;
        }
    }
    process_irq_restore(irq_flags);
    return PROS_VFS_ENOENT;
}

uint32_t process_owned_slots_in_use(void)
{
    uint64_t irq_flags = process_irq_save();
    uint32_t count = 0u;
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i)
        if (process_owned_slot_used[i])
            ++count;
    process_irq_restore(irq_flags);
    return count;
}

/*
 * Return the stable thread descriptor paired with a published owned PID.
 * IRQ exclusion keeps slot publication/reap atomic on the current UP kernel.
 * The pointer is borrowed: callers must not retain it past process teardown.
 */
struct pros_thread *process_owned_thread_lookup(uint64_t pid)
{
    struct pros_thread *found = 0;
    uint64_t irq_flags;

    if (pid == 0u)
        return 0;

    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_OWNED_SLOT_COUNT; ++i) {
        struct pros_process *child = &process_owned_slots[i];
        struct pros_thread *thread = &process_owned_threads[i];

        if (!process_owned_slot_used[i] || child->pid != pid ||
            child->object.type != PROS_OBJECT_PROCESS ||
            child->object.refcount == 0u || !process_is_active(child) ||
            child->state == PROS_PROCESS_DEAD ||
            thread->process != child ||
            thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
            thread->state == PROS_THREAD_DEAD)
            continue;

        found = thread;
        break;
    }
    process_irq_restore(irq_flags);
    return found;
}

/*
 * Bounded UTF-8 decoding shared by the Windows argv/environment builders.
 * A missing terminator within the per-string budget is rejected.
 */
static int process_windows_utf8_next(const char *source, uint32_t *offset,
                                     uint32_t limit, uint32_t *codepoint)
{
    uint32_t i, need, cp;
    uint8_t first;
    if (!source || !offset || !codepoint)
        return -1;
    i = *offset;
    if (i >= limit)
        return -2;
    first = (uint8_t)source[i];
    if (first == 0u)
        return 0;
    if (first < 0x80u) { cp = first; need = 1u; }
    else if (first >= 0xC2u && first <= 0xDFu) {
        cp = first & 0x1Fu; need = 2u;
    } else if (first >= 0xE0u && first <= 0xEFu) {
        cp = first & 0x0Fu; need = 3u;
    } else if (first >= 0xF0u && first <= 0xF4u) {
        cp = first & 0x07u; need = 4u;
    } else return -1;
    if (need > limit - i)
        return -1;
    for (uint32_t n = 1u; n < need; ++n) {
        uint8_t next = (uint8_t)source[i + n];
        if (next == 0u || (next & 0xC0u) != 0x80u)
            return -1;
        cp = (cp << 6) | (next & 0x3Fu);
    }
    if ((need == 2u && cp < 0x80u) ||
        (need == 3u && cp < 0x800u) ||
        (need == 4u && cp < 0x10000u) ||
        cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
        return -1;
    *offset = i + need;
    *codepoint = cp;
    return 1;
}

static int process_windows_append_codepoint(uint16_t *output,
                                             uint32_t capacity,
                                             uint32_t *used,
                                             uint32_t codepoint)
{
    if (codepoint <= 0xFFFFu) {
        if (*used >= capacity)
            return -1;
        output[(*used)++] = (uint16_t)codepoint;
    } else {
        if (capacity - *used < 2u)
            return -1;
        codepoint -= 0x10000u;
        output[(*used)++] = (uint16_t)(0xD800u | (codepoint >> 10));
        output[(*used)++] = (uint16_t)(0xDC00u | (codepoint & 0x3FFu));
    }
    return 0;
}

static int process_windows_append_repeated(uint16_t *output,
                                            uint32_t capacity,
                                            uint32_t *used,
                                            uint16_t value,
                                            uint32_t count)
{
    if (count > capacity - *used)
        return -1;
    while (count--)
        output[(*used)++] = value;
    return 0;
}

/*
 * Quote every argument using the Windows CRT command-line escaping rules:
 * backslashes immediately before a quote are doubled plus one, and trailing
 * backslashes are doubled before the closing quote. This preserves argv when
 * consumed by the conventional Windows command-line parser.
 */
static int process_windows_command_line_build(
    const char *const *argv, uint32_t argc,
    const uint16_t *fallback_image_path, uint16_t fallback_image_path_bytes,
    uint16_t *output, uint16_t *bytes_out)
{
    uint32_t used = 0u;
    const uint32_t capacity = PROCESS_WINDOWS_COMMAND_LINE_MAX_UNITS;
    if (!output || !bytes_out ||
        (argc != 0u && !argv) ||
        argc > PROCESS_WINDOWS_ARGUMENT_MAX_COUNT)
        return PROS_VFS_EINVAL;
    if (argc == 0u) {
        uint32_t path_units;
        if (!fallback_image_path || fallback_image_path_bytes == 0u ||
            (fallback_image_path_bytes & 1u) != 0u ||
            fallback_image_path_bytes / 2u > capacity - 2u)
            return PROS_VFS_EINVAL;
        path_units = fallback_image_path_bytes / 2u;
        output[used++] = (uint16_t)'"';
        for (uint32_t i = 0u; i < path_units;) {
            if (fallback_image_path[i] == (uint16_t)'\\') {
                uint32_t run = 0u;
                while (i + run < path_units &&
                       fallback_image_path[i + run] == (uint16_t)'\\')
                    ++run;
                if (i + run < path_units &&
                    fallback_image_path[i + run] == (uint16_t)'"') {
                    if (capacity - used < 2u || run > (capacity - used - 2u) / 2u)
                        return PROS_VFS_EOVERFLOW;
                    if (process_windows_append_repeated(
                            output, capacity, &used, (uint16_t)'\\',
                            run * 2u + 1u) != 0)
                        return PROS_VFS_EOVERFLOW;
                    output[used++] = (uint16_t)'"';
                    i += run + 1u;
                } else if (i + run == path_units) {
                    if (used >= capacity || run > (capacity - used - 1u) / 2u)
                        return PROS_VFS_EOVERFLOW;
                    if (process_windows_append_repeated(
                            output, capacity, &used, (uint16_t)'\\',
                            run * 2u) != 0)
                        return PROS_VFS_EOVERFLOW;
                    i += run;
                } else {
                    if (process_windows_append_repeated(
                            output, capacity, &used, (uint16_t)'\\',
                            run) != 0)
                        return PROS_VFS_EOVERFLOW;
                    i += run;
                }
            } else {
                if (fallback_image_path[i] == (uint16_t)'"' &&
                    process_windows_append_repeated(
                        output, capacity, &used, (uint16_t)'\\', 1u) != 0)
                    return PROS_VFS_EOVERFLOW;
                if (process_windows_append_repeated(
                        output, capacity, &used, fallback_image_path[i], 1u) != 0)
                    return PROS_VFS_EOVERFLOW;
                ++i;
            }
        }
        if (process_windows_append_repeated(
                output, capacity, &used, (uint16_t)'"', 1u) != 0)
            return PROS_VFS_EOVERFLOW;
    } else {
        for (uint32_t arg = 0u; arg < argc; ++arg) {
            uint32_t offset = 0u;
            if (!argv[arg])
                return PROS_VFS_EINVAL;
            if (arg != 0u &&
                process_windows_append_repeated(output, capacity, &used,
                                                (uint16_t)' ', 1u) != 0)
                return PROS_VFS_EOVERFLOW;
            if (process_windows_append_repeated(output, capacity, &used,
                                                (uint16_t)'"', 1u) != 0)
                return PROS_VFS_EOVERFLOW;
            for (;;) {
                uint32_t cp;
                int decoded = process_windows_utf8_next(
                    argv[arg], &offset, PROCESS_WINDOWS_ARGUMENT_MAX_BYTES,
                    &cp);
                if (decoded == 0)
                    break;
                if (decoded < 0)
                    return decoded == -2 ? PROS_VFS_EOVERFLOW : PROS_VFS_EINVAL;
                if (cp == (uint32_t)'\\') {
                    uint32_t run = 1u, look = offset, next_cp = 0u;
                    int next_result;
                    for (;;) {
                        uint32_t probe = look;
                        next_result = process_windows_utf8_next(
                            argv[arg], &probe, PROCESS_WINDOWS_ARGUMENT_MAX_BYTES,
                            &next_cp);
                        if (next_result <= 0 || next_cp != (uint32_t)'\\')
                            break;
                        look = probe;
                        ++run;
                    }
                    if (next_result > 0 && next_cp == (uint32_t)'"') {
                        if (capacity - used < 2u || run > (capacity - used - 2u) / 2u ||
                            process_windows_append_repeated(
                                output, capacity, &used, (uint16_t)'\\',
                                run * 2u + 1u) != 0)
                            return PROS_VFS_EOVERFLOW;
                        output[used++] = (uint16_t)'"';
                        offset = look + 1u;
                    } else if (next_result == 0) {
                        if (used >= capacity || run > (capacity - used - 1u) / 2u ||
                            process_windows_append_repeated(
                                output, capacity, &used, (uint16_t)'\\',
                                run * 2u) != 0)
                            return PROS_VFS_EOVERFLOW;
                        offset = look;
                        break;
                    } else {
                        if (process_windows_append_repeated(
                                output, capacity, &used, (uint16_t)'\\',
                                run) != 0)
                            return PROS_VFS_EOVERFLOW;
                        offset = look;
                    }
                    continue;
                }
                if (cp == (uint32_t)'"') {
                    if (process_windows_append_repeated(
                            output, capacity, &used, (uint16_t)'\\', 1u) != 0 ||
                        process_windows_append_repeated(
                            output, capacity, &used, (uint16_t)'"', 1u) != 0)
                        return PROS_VFS_EOVERFLOW;
                } else if (process_windows_append_codepoint(
                               output, capacity, &used, cp) != 0) {
                    return PROS_VFS_EOVERFLOW;
                }
            }
            if (process_windows_append_repeated(output, capacity, &used,
                                                (uint16_t)'"', 1u) != 0)
                return PROS_VFS_EOVERFLOW;
        }
    }
    if (used == 0u || used > UINT16_MAX / sizeof(uint16_t))
        return PROS_VFS_EOVERFLOW;
    *bytes_out = (uint16_t)(used * sizeof(uint16_t));
    return PROS_VFS_OK;
}

static int process_windows_environment_build(
    const char *const *envp, uint32_t envc,
    uint16_t *output, uint32_t *bytes_out)
{
    uint32_t used = 0u;
    const uint32_t capacity = PROCESS_WINDOWS_ENVIRONMENT_MAX_BYTES /
                              sizeof(uint16_t);
    if (!output || !bytes_out || (envc != 0u && !envp) ||
        envc > PROCESS_WINDOWS_ARGUMENT_MAX_COUNT)
        return PROS_VFS_EINVAL;
    if (envc == 0u) {
        output[0] = 0u;
        output[1] = 0u;
        *bytes_out = 2u * sizeof(uint16_t);
        return PROS_VFS_OK;
    }
    for (uint32_t entry = 0u; entry < envc; ++entry) {
        uint32_t offset = 0u;
        int has_equals = 0;
        if (!envp[entry])
            return PROS_VFS_EINVAL;
        for (uint32_t n = 0u; n < PROCESS_WINDOWS_ARGUMENT_MAX_BYTES; ++n) {
            uint8_t ch = (uint8_t)envp[entry][n];
            if (ch == 0u)
                break;
            if (ch == (uint8_t)'=')
                has_equals = 1;
            if (n + 1u == PROCESS_WINDOWS_ARGUMENT_MAX_BYTES)
                return PROS_VFS_EOVERFLOW;
        }
        if (!has_equals)
            return PROS_VFS_EINVAL;
        for (;;) {
            uint32_t cp;
            int decoded = process_windows_utf8_next(
                envp[entry], &offset, PROCESS_WINDOWS_ARGUMENT_MAX_BYTES, &cp);
            if (decoded == 0)
                break;
            if (decoded < 0)
                return decoded == -2 ? PROS_VFS_EOVERFLOW : PROS_VFS_EINVAL;
            if (process_windows_append_codepoint(output, capacity, &used,
                                                  cp) != 0)
                return PROS_VFS_EOVERFLOW;
        }
        if (used >= capacity)
            return PROS_VFS_EOVERFLOW;
        output[used++] = 0u;
    }
    if (used >= capacity)
        return PROS_VFS_EOVERFLOW;
    output[used++] = 0u;
    *bytes_out = used * sizeof(uint16_t);
    return PROS_VFS_OK;
}

/*
 * Initial DLL search policy: only the trusted system directory is searched.
 * The caller supplies a basename, never a path. No current directory,
 * application directory, PATH, or relative traversal is consulted.
 */
static int process_windows_dll_system_path(
    const char *dll_name, char *path, uint32_t capacity)
{
    static const char prefix[] = "/Windows/System32/";
    uint32_t length = 0u;
    if (!dll_name || !path || capacity < sizeof(prefix) + 5u)
        return PROS_VFS_EINVAL;
    while (length < PROS_WIN_PROCESS_MODULE_NAME_MAX &&
           dll_name[length] != '\0') {
        uint8_t ch = (uint8_t)dll_name[length];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-'))
            return PROS_VFS_EINVAL;
        if (ch == '.' && length != 0u && dll_name[length - 1u] == '.')
            return PROS_VFS_EINVAL;
        ++length;
    }
    if (length < 5u || length >= PROS_WIN_PROCESS_MODULE_NAME_MAX ||
        dll_name[length - 4u] != '.' ||
        (dll_name[length - 3u] != 'd' && dll_name[length - 3u] != 'D') ||
        (dll_name[length - 2u] != 'l' && dll_name[length - 2u] != 'L') ||
        (dll_name[length - 1u] != 'l' && dll_name[length - 1u] != 'L') ||
        sizeof(prefix) - 1u + length + 1u > capacity)
        return PROS_VFS_EINVAL;
    uint32_t out = 0u;
    for (uint32_t i = 0u; i < sizeof(prefix) - 1u; ++i)
        path[out++] = prefix[i];
    for (uint32_t i = 0u; i < length; ++i)
        path[out++] = dll_name[i];
    path[out] = '\0';
    return PROS_VFS_OK;
}

/* Strict UTF-8 to UTF-16 conversion for the guest image path. */
static int process_windows_path_to_utf16(const char *path,
                                         uint16_t *output,
                                         uint16_t *bytes_out)
{
    static const uint16_t prefix[] = {
        '\\', '?', '?', '\\', 'P', 'r', 'o', 's', 'e',
        'n', 'j', 'i', 't', 'O', 'S'
    };
    uint32_t used = 0u;
    if (!path || !output || !bytes_out || path[0] != '/')
        return PROS_VFS_EINVAL;
    for (uint32_t i = 0u; i < sizeof(prefix) / sizeof(prefix[0]); ++i)
        output[used++] = prefix[i];
    for (uint32_t i = 0u; path[i] != '\0';) {
        uint32_t cp, need;
        uint8_t b0 = (uint8_t)path[i];
        if (b0 < 0x80u) { cp = b0; need = 1u; }
        else if (b0 >= 0xC2u && b0 <= 0xDFu) { cp = b0 & 0x1Fu; need = 2u; }
        else if (b0 >= 0xE0u && b0 <= 0xEFu) { cp = b0 & 0x0Fu; need = 3u; }
        else if (b0 >= 0xF0u && b0 <= 0xF4u) { cp = b0 & 0x07u; need = 4u; }
        else return PROS_VFS_EINVAL;
        for (uint32_t n = 1u; n < need; ++n) {
            uint8_t bx = (uint8_t)path[i + n];
            if (bx == 0u || (bx & 0xC0u) != 0x80u)
                return PROS_VFS_EINVAL;
            cp = (cp << 6) | (bx & 0x3Fu);
        }
        if ((need == 2u && cp < 0x80u) ||
            (need == 3u && cp < 0x800u) ||
            (need == 4u && cp < 0x10000u) ||
            cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
            return PROS_VFS_EINVAL;
        if (cp == (uint32_t)'/')
            cp = (uint32_t)'\\';
        if (cp <= 0xFFFFu) {
            if (used >= 1000u) return PROS_VFS_EOVERFLOW;
            output[used++] = (uint16_t)cp;
        } else {
            if (used > 998u) return PROS_VFS_EOVERFLOW;
            cp -= 0x10000u;
            output[used++] = (uint16_t)(0xD800u | (cp >> 10));
            output[used++] = (uint16_t)(0xDC00u | (cp & 0x3FFu));
        }
        i += need;
    }
    if (used > 1000u) return PROS_VFS_EOVERFLOW;
    *bytes_out = (uint16_t)(used * sizeof(uint16_t));
    return PROS_VFS_OK;
}

/*
 * Resolve, authorize, snapshot and stage an ELF or PE from the current parent's
 * retained root mount. Publication happens only after exact-byte admission
 * and successful provider close. Close/mount-release failures retain a
 * kernel-owned cleanup slot and token for retry.
 */
int process_spawn_path_owned(struct pros_process *parent, const char *path,
                             const char *const *argv, uint32_t argc,
                             const char *const *envp, uint32_t envc,
                             uint64_t *pid_out,
                             uint64_t *cleanup_token_out)
{
    uint64_t irq_flags;
    uint64_t image_size = 0u;
    struct pros_vfs_mount *mount;
    uint32_t slot_index = PROS_PROCESS_EXEC_STAGE_SLOT_COUNT;
    uint32_t bytes_read = 0u;
    struct pros_file_security_metadata security_metadata = {0};
    struct pros_file_admission_record admission = {0};
    struct process_exec_stage_slot *slot;
    int rc, release_rc;

    if (pid_out)
        *pid_out = 0u;
    if (cleanup_token_out)
        *cleanup_token_out = 0u;
    if (!parent || !path || path[0] != '/' || !pid_out ||
        !cleanup_token_out || (argc != 0u && !argv) ||
        (envc != 0u && !envp))
        return PROS_VFS_EINVAL;

    irq_flags = process_irq_save();
    if (process_current() != parent || !process_is_active(parent) ||
        (parent->capability_policy & PROSENJIT_CAP_EXECUTE) == 0u ||
        !parent->root_mount || !parent->root_mount->active) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EPERM;
    }
    mount = parent->root_mount;
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].state == PROCESS_EXEC_STAGE_FREE) {
            slot_index = i;
            break;
        }
    }
    if (slot_index == PROS_PROCESS_EXEC_STAGE_SLOT_COUNT ||
        process_exec_next_cleanup_token == 0u ||
        process_exec_next_cleanup_token == UINT64_MAX) {
        process_irq_restore(irq_flags);
        return PROS_VFS_EBUSY;
    }
    slot = &process_exec_stage_slots[slot_index];
    if (vfs_mount_retain(mount) != PROS_VFS_OK) {
        process_irq_restore(irq_flags);
        return PROS_VFS_ESTALE;
    }
    slot->file = (struct pros_vfs_file){0};
    slot->mount = mount;
    slot->image = 0;
    slot->token = process_exec_next_cleanup_token++;
    slot->state = PROCESS_EXEC_STAGE_ACTIVE;
    process_irq_restore(irq_flags);

    /* O_EXEC binds execute authorization to this exact handle and every read. */
    rc = vfs_file_open(slot->mount, path,
                       PROS_VFS_O_READ | PROS_VFS_O_EXEC, &slot->file);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);

    rc = vfs_file_snapshot_lock(&slot->file, 1u);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);

    rc = vfs_file_get_size(&slot->file, &image_size);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if (image_size == 0u || image_size > PROS_PROCESS_EXEC_IMAGE_MAX ||
        image_size > UINT32_MAX)
        return process_exec_stage_fail(slot_index, PROS_VFS_EOVERFLOW,
                                       cleanup_token_out);

    slot->image = (uint8_t *)kmalloc((size_t)image_size);
    if (!slot->image)
        return process_exec_stage_fail(slot_index, PROS_VFS_ENOSPC,
                                       cleanup_token_out);

    rc = vfs_file_seek(&slot->file, 0u);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    rc = vfs_file_read(&slot->file, slot->image, (uint32_t)image_size,
                       &bytes_read);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if ((uint64_t)bytes_read != image_size)
        return process_exec_stage_fail(slot_index, PROS_VFS_EIO,
                                       cleanup_token_out);

    /* Detect format from staged bytes, never from the filename suffix. */
    struct pros_win_pe_image pe_image;
    int is_windows_image = 0;
    rc = pros_elf_validate(slot->image, image_size);
    if (rc != PROS_ELF_OK) {
        rc = pros_win_pe_parse(slot->image, image_size, &pe_image);
        if (rc != PROS_WIN_PE_OK)
            return process_exec_stage_fail(slot_index, PROS_VFS_ECORRUPT,
                                           cleanup_token_out);
        is_windows_image = 1;
    }

    rc = vfs_file_get_security_metadata(&slot->file, &security_metadata);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    security_metadata.format_valid = 1u;
    rc = vfs_file_admit(slot->mount, slot->image, image_size,
                        &security_metadata, &admission);
    if (rc != PROS_VFS_OK)
        return process_exec_stage_fail(slot_index, rc, cleanup_token_out);
    if (admission.security.action != PROS_FILE_ALLOW)
        return process_exec_stage_fail(slot_index, PROS_VFS_EPERM,
                                       cleanup_token_out);

    /* Successful close releases the provider snapshot; failure is retryable. */
    rc = process_exec_stage_close(slot);
    if (rc != PROS_VFS_OK) {
        if (slot->image) {
            kfree(slot->image);
            slot->image = 0;
        }
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        return rc;
    }

    irq_flags = process_irq_save();
    if (!process_is_active(parent) || parent->root_mount != slot->mount) {
        process_irq_restore(irq_flags);
        return process_exec_stage_fail(slot_index, PROS_VFS_ESTALE,
                                       cleanup_token_out);
    }
    process_irq_restore(irq_flags);

    if (is_windows_image) {
        uint16_t windows_path[1000];
        uint16_t windows_path_bytes = 0u;
        rc = process_windows_path_to_utf16(path, windows_path,
                                           &windows_path_bytes);
        if (rc == PROS_VFS_OK)
            rc = process_spawn_windows_owned_path(
                parent, PROS_SECURITY_LIMITED, slot->image, image_size,
                &admission, windows_path, windows_path_bytes,
                argv, argc, envp, envc, pid_out);
    } else {
        rc = process_spawn_owned(parent, PROS_SECURITY_LIMITED, slot->image,
                                 image_size, &admission, argv, argc,
                                 envp, envc, pid_out);
    }
    release_rc = process_exec_stage_release(slot_index);
    if (release_rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        *cleanup_token_out = slot->token;
        process_irq_restore(irq_flags);
        /* Never report spawn failure after the child has been published. */
        return rc == PROS_VFS_OK ? PROS_VFS_OK : release_rc;
    }
    return rc;
}

int process_spawn_path_retry_cleanup(uint64_t cleanup_token)
{
    uint32_t slot_index = PROS_PROCESS_EXEC_STAGE_SLOT_COUNT;
    struct process_exec_stage_slot *slot;
    uint64_t irq_flags;
    int rc;

    if (cleanup_token == 0u)
        return PROS_VFS_EINVAL;
    irq_flags = process_irq_save();
    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].token == cleanup_token &&
            (process_exec_stage_slots[i].state ==
                 PROCESS_EXEC_STAGE_PENDING_CLOSE ||
             process_exec_stage_slots[i].state ==
                 PROCESS_EXEC_STAGE_PENDING_RELEASE)) {
            slot_index = i;
            process_exec_stage_slots[i].state = PROCESS_EXEC_STAGE_RETRYING;
            break;
        }
    }
    process_irq_restore(irq_flags);
    if (slot_index == PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return PROS_VFS_ESTALE;

    slot = &process_exec_stage_slots[slot_index];
    rc = process_exec_stage_close(slot);
    if (rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_CLOSE;
        process_irq_restore(irq_flags);
        return rc;
    }
    rc = process_exec_stage_release(slot_index);
    if (rc != PROS_VFS_OK) {
        irq_flags = process_irq_save();
        slot->state = PROCESS_EXEC_STAGE_PENDING_RELEASE;
        process_irq_restore(irq_flags);
        return rc;
    }
    return PROS_VFS_OK;
}

int process_spawn_path_contract_selftest(void)
{
    struct pros_process dummy_parent = {0};
    uint64_t pid = UINT64_MAX;
    uint64_t token = UINT64_MAX;
    uint32_t free_slots = 0u;
    uint16_t converted_path[1000];
    uint16_t converted_bytes = 0u;
    uint16_t command_line[PROCESS_WINDOWS_COMMAND_LINE_MAX_UNITS];
    uint16_t command_line_bytes = 0u;
    uint16_t environment[PROCESS_WINDOWS_ENVIRONMENT_MAX_BYTES / sizeof(uint16_t)];
    uint32_t environment_bytes = 0u;
    static const char *const test_argv[] = {
        "demo.exe", "two words", "a\"b", "tail\\"
    };
    static const char expected_command_line[] =
        "\"demo.exe\" \"two words\" \"a\\\"b\" \"tail\\\\\"";
    static const char *const test_envp[] = {
        "PATH=/bin", "LANG=en_US.UTF-8"
    };
    static const char *const invalid_envp[] = { "NO_EQUALS" };
    static const char malformed_argument[] = "\xC0\xAF";
    static const char valid_utf8_path[] = "/bin/\xC3\xA9.exe";
    static const char malformed_utf8_path[] = "/bin/\xC0\xAF.exe";

    char dll_system_path[96];
    if (process_windows_dll_system_path(
            "kernel32.dll", dll_system_path, sizeof(dll_system_path)) !=
            PROS_VFS_OK ||
        dll_system_path[0] != '/' ||
        dll_system_path[18] != 'k' ||
        process_windows_dll_system_path(
            "../evil.dll", dll_system_path, sizeof(dll_system_path)) ==
            PROS_VFS_OK ||
        process_windows_dll_system_path(
            "kernel32.exe", dll_system_path, sizeof(dll_system_path)) ==
            PROS_VFS_OK ||
        process_windows_dll_system_path(
            "kernel..dll", dll_system_path, sizeof(dll_system_path)) ==
            PROS_VFS_OK ||
        process_windows_dll_system_path(
            "kernel32.dll", dll_system_path, 8u) == PROS_VFS_OK)
        return -15;

    if (process_windows_path_to_utf16("/bin/app.exe", converted_path,
                                      &converted_bytes) != PROS_VFS_OK ||
        converted_bytes == 0u || (converted_bytes & 1u) != 0u ||
        converted_path[15] != (uint16_t)'\\' ||
        process_windows_path_to_utf16(valid_utf8_path, converted_path,
                                      &converted_bytes) != PROS_VFS_OK ||
        converted_path[20] != 0x00E9u ||
        process_windows_path_to_utf16(malformed_utf8_path, converted_path,
                                      &converted_bytes) == PROS_VFS_OK)
        return -6;

    if (process_windows_command_line_build(
            test_argv, 4u, converted_path, converted_bytes,
            command_line, &command_line_bytes) != PROS_VFS_OK)
        return -7;
    uint32_t expected_units = 0u;
    while (expected_command_line[expected_units] != '\0')
        ++expected_units;
    if (command_line_bytes != expected_units * sizeof(uint16_t))
        return -8;
    for (uint32_t i = 0u; i < expected_units; ++i)
        if (command_line[i] != (uint16_t)(uint8_t)expected_command_line[i])
            return -9;
    if (process_windows_path_to_utf16("/bin/my app.exe", converted_path,
                                      &converted_bytes) != PROS_VFS_OK ||
        process_windows_command_line_build(
            0, 0u, converted_path, converted_bytes,
            command_line, &command_line_bytes) != PROS_VFS_OK ||
        command_line_bytes != converted_bytes + 2u * sizeof(uint16_t) ||
        command_line[0] != (uint16_t)'"' ||
        command_line[command_line_bytes / 2u - 1u] != (uint16_t)'"')
        return -14;
    if (process_windows_command_line_build(
            (const char *const[]){ malformed_argument }, 1u,
            converted_path, converted_bytes, command_line,
            &command_line_bytes) == PROS_VFS_OK)
        return -10;

    if (process_windows_environment_build(test_envp, 2u, environment,
                                          &environment_bytes) != PROS_VFS_OK ||
        environment_bytes < 4u || (environment_bytes & 1u) != 0u ||
        environment[0] != (uint16_t)'P' ||
        environment[9] != 0u || environment[10] != (uint16_t)'L' ||
        environment[environment_bytes / 2u - 1u] != 0u ||
        environment[environment_bytes / 2u - 2u] != 0u)
        return -11;
    if (process_windows_environment_build(invalid_envp, 1u, environment,
                                          &environment_bytes) == PROS_VFS_OK)
        return -12;
    if (process_windows_environment_build(0, 0u, environment,
                                          &environment_bytes) != PROS_VFS_OK ||
        environment_bytes != 4u || environment[0] != 0u ||
        environment[1] != 0u)
        return -13;

    if (process_spawn_path_owned(0, "/", 0, 0u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -1;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "relative", 0, 0u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -2;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "/", 0, 1u, 0, 0u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -3;

    pid = UINT64_MAX;
    token = UINT64_MAX;
    if (process_spawn_path_owned(&dummy_parent, "/", 0, 0u, 0, 1u,
                                 &pid, &token) != PROS_VFS_EINVAL ||
        pid != 0u || token != 0u)
        return -4;

    for (uint32_t i = 0u; i < PROS_PROCESS_EXEC_STAGE_SLOT_COUNT; ++i) {
        if (process_exec_stage_slots[i].state == PROCESS_EXEC_STAGE_FREE &&
            !process_exec_stage_slots[i].file.open &&
            !process_exec_stage_slots[i].mount &&
            !process_exec_stage_slots[i].image &&
            process_exec_stage_slots[i].token == 0u)
            ++free_slots;
    }
    if (free_slots != PROS_PROCESS_EXEC_STAGE_SLOT_COUNT)
        return -5;

    /* DLL ownership admission must reject paths and non-user image ranges
     * before allocating metadata or accepting any backing ownership. */
    struct pros_process module_test_process = {0};
    struct pros_win_pe_image module_test_metadata = {0};
    module_test_process.state = PROS_PROCESS_NEW;
    module_test_metadata.image_size = (uint32_t)PROSENJIT_PAGE_SIZE;
    if (process_windows_module_attach(
            &module_test_process, "../evil.dll", 0x0000008000000000ULL,
            PROSENJIT_PAGE_SIZE, 0x1000u, 1u,
            &module_test_metadata) == 0 ||
        module_test_process.windows_modules != 0 ||
        module_test_process.windows_module_count != 0u)
        return -6;
    if (process_windows_module_attach(
            &module_test_process, "kernel32.dll", 0x1000u,
            PROSENJIT_PAGE_SIZE, 0x1000u, 1u,
            &module_test_metadata) == 0 ||
        module_test_process.windows_modules != 0 ||
        module_test_process.windows_module_count != 0u)
        return -7;
    if (process_windows_module_attach(
            &module_test_process, "kernel32.dll", 0x0000008000000000ULL,
            PROSENJIT_PAGE_SIZE, 0x1000u, 1u,
            &module_test_metadata) != -2 ||
        module_test_process.windows_modules != 0 ||
        module_test_process.windows_module_count != 0u)
        return -8;

    /* A second module may not claim the same physical allocation: each
     * accepted shadow is independently freed during process teardown. */
    struct pros_win_process_module module_test_entries[1] = {0};
    module_test_process.address_space.root = (uint64_t *)(uintptr_t)1u;
    module_test_process.windows_modules = module_test_entries;
    module_test_process.windows_module_count = 1u;
    module_test_entries[0].name[0] = 'k';
    module_test_entries[0].name[1] = 'e';
    module_test_entries[0].name[2] = 'r';
    module_test_entries[0].name[3] = 'n';
    module_test_entries[0].name[4] = 'e';
    module_test_entries[0].name[5] = 'l';
    module_test_entries[0].name[6] = 'b';
    module_test_entries[0].name[7] = 'a';
    module_test_entries[0].name[8] = 's';
    module_test_entries[0].name[9] = 'e';
    module_test_entries[0].name[10] = '.';
    module_test_entries[0].name[11] = 'd';
    module_test_entries[0].name[12] = 'l';
    module_test_entries[0].name[13] = 'l';
    module_test_entries[0].image_base = 0x0000008000000000ULL;
    module_test_entries[0].backing_physical = 0x1000u;
    module_test_entries[0].backing_pages = 1u;
    if (process_windows_module_attach(
            &module_test_process, "kernel32.dll", 0x0000008000002000ULL,
            PROSENJIT_PAGE_SIZE, 0x1000u, 1u,
            &module_test_metadata) != -3 ||
        module_test_process.windows_module_count != 1u)
        return -9;
    return 0;
}

int process_owned_spawn_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission)
{
    uint32_t before = process_owned_slots_in_use();
    uint64_t attempted_pid = 0u;
    if (!parent || !image || image_size == 0u || !admission)
        return -1;
    process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT);
    int rc = process_spawn_owned(parent, PROS_SECURITY_LIMITED,
                                 image, image_size, admission,
                                 0, 0u, 0, 0u, &attempted_pid);
    if (rc == 0 || attempted_pid == 0u ||
        process_owned_slots_in_use() != before ||
        process_lookup(attempted_pid) != 0)
        return -2;
    return 0;
}

int process_owned_spawn_lifecycle_selftest(
    struct pros_process *parent, const uint8_t *image, uint64_t image_size,
    const struct pros_file_admission_record *admission,
    const char *const *argv, uint32_t argc,
    const char *const *envp, uint32_t envc)
{
    uint32_t process_slots_before = process_owned_slots_in_use();
    uint32_t thread_slots_before = thread_test_stack_slots_in_use();
    uint64_t pid = 0u;
    if (process_spawn_owned(parent, PROS_SECURITY_LIMITED,
                           image, image_size, admission,
                           argv, argc, envp, envc, &pid) != PROS_VFS_OK)
        return -1;

    struct pros_process *child = process_lookup(pid);
    struct pros_thread *owned_thread = process_owned_thread_lookup(pid);
    if (!child || child->parent != parent ||
        child->state != PROS_PROCESS_READY ||
        process_object_is_signaled(child) != 0 || !owned_thread ||
        thread_object_is_signaled(owned_thread) != 0 ||
        owned_thread->process != child ||
        owned_thread->owner_kind != PROS_THREAD_OWNER_PROCESS ||
        owned_thread->state != PROS_THREAD_READY ||
        process_owned_slots_in_use() != process_slots_before + 1u ||
        thread_test_stack_slots_in_use() != thread_slots_before + 1u)
        return -2;

    /*
     * Retain a process HANDLE across registry unlink/reap. The process slot
     * must remain allocated until this external reference is closed.
     */
    uint64_t retained_process_handle =
        pros_win_handle_install(parent->windows_handles, &child->object,
                                PROS_WIN_ACCESS_SYNCHRONIZE,
                                PROSENJIT_CAP_READ, 0u);
    uint64_t retained_thread_handle =
        pros_win_handle_install(parent->windows_handles,
                                &owned_thread->waitable_object,
                                PROS_WIN_ACCESS_SYNCHRONIZE,
                                PROSENJIT_CAP_READ, 0u);
    if (retained_process_handle == PROSENJIT_HANDLE_INVALID ||
        retained_thread_handle == PROSENJIT_HANDLE_INVALID ||
        child->object.refcount != 3u ||
        child->thread_object_anchors != 1u ||
        owned_thread->waitable_object.refcount != 2u)
        return -5;

    /*
     * Exercise the process-level exit retry contract with a real owned child:
     * a saved CPL0 continuation must reject termination without publishing a
     * zombie, while a later USER continuation permits the guest's retry.
     * This is a deterministic lifecycle test; syscall ABI dispatch itself is
     * covered separately by syscall_selftest().
     */
    owned_thread->user_interrupt_frame_storage.cs = 0x08u;
    owned_thread->interrupt_frame =
        &owned_thread->user_interrupt_frame_storage;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;

    /* Frame/tag mismatches and malformed privilege selectors fail closed. */
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame = 0;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame =
        &owned_thread->user_interrupt_frame_storage;
    owned_thread->interrupt_frame_kind = 0xFFFFFFFFu;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_KERNEL;
    owned_thread->user_interrupt_frame_storage.cs = 0x1Bu;
    if (thread_process_termination_preflight(child) == 0)
        return -3;
    owned_thread->user_interrupt_frame_storage.cs = 0x08u;

    if (process_exit(child, 73) == 0 ||
        process_state(child) != PROS_PROCESS_READY ||
        process_lookup(pid) != child ||
        owned_thread->state == PROS_THREAD_DEAD ||
        !child->windows_handles || !child->linux_fds)
        return -3;

    owned_thread->user_interrupt_frame_storage.cs = 0x1Bu;
    owned_thread->user_interrupt_frame_storage.user_ss = 0x23u;
    owned_thread->user_interrupt_frame_storage.user_rsp = 0x1000u;
    owned_thread->user_interrupt_frame_storage.rflags = 0x202u;
    owned_thread->interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER;
    if (process_exit(child, 73) != 0 ||
        process_state(child) != PROS_PROCESS_ZOMBIE ||
        process_object_is_signaled(child) != 1 ||
        thread_object_is_signaled(owned_thread) != 1)
        return -3;

    int32_t exit_code = 0;
    if (process_wait(parent, pid, &exit_code) != 0 ||
        exit_code != 73 || process_lookup(pid) != 0 ||
        process_owned_thread_lookup(pid) != 0 ||
        process_owned_slots_in_use() != process_slots_before + 1u ||
        thread_test_stack_slots_in_use() != thread_slots_before ||
        child->object.type != PROS_OBJECT_PROCESS ||
        child->object.refcount != 2u ||
        child->thread_object_anchors != 1u ||
        process_object_is_signaled(child) != 1 ||
        owned_thread->waitable_object.type != PROS_OBJECT_THREAD ||
        owned_thread->waitable_object.refcount != 1u ||
        thread_object_is_signaled(owned_thread) != 1)
        return -4;

    struct pros_object *acquired_object = 0;
    uint64_t acquired_rights = 0u;
    if (pros_win_handle_acquire(parent->windows_handles,
                                retained_process_handle,
                                PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_PROCESS,
                                &acquired_object, &acquired_rights) != 0)
        return -8;
    int process_handle_match =
        acquired_object == &child->object &&
        acquired_rights == PROSENJIT_CAP_READ;
    int process_acquire_release_rc = object_release(acquired_object);
    if (!process_handle_match || process_acquire_release_rc != 0)
        return -8;

    acquired_object = 0;
    acquired_rights = 0u;
    if (pros_win_handle_acquire(parent->windows_handles,
                                retained_thread_handle,
                                PROS_WIN_ACCESS_SYNCHRONIZE, PROS_OBJECT_THREAD,
                                &acquired_object, &acquired_rights) != 0)
        return -9;
    int thread_handle_match =
        acquired_object == &owned_thread->waitable_object &&
        acquired_rights == PROSENJIT_CAP_READ;
    int thread_acquire_release_rc = object_release(acquired_object);
    if (!thread_handle_match || thread_acquire_release_rc != 0)
        return -9;

    /* Process HANDLE close alone cannot free storage pinned by a thread HANDLE. */
    if (pros_win_handle_close(parent->windows_handles, retained_process_handle) != 0 ||
        child->object.type != PROS_OBJECT_PROCESS ||
        child->object.refcount != 1u ||
        child->thread_object_anchors != 1u ||
        process_owned_slots_in_use() != process_slots_before + 1u)
        return -6;

    if (pros_win_handle_close(parent->windows_handles, retained_thread_handle) != 0 ||
        owned_thread->waitable_object.type != PROS_OBJECT_NONE ||
        child->object.type != PROS_OBJECT_NONE ||
        child->object.refcount != 0u ||
        child->thread_object_anchors != 0u ||
        process_owned_slots_in_use() != process_slots_before)
        return -7;
    return 0;
}

int process_exit(struct pros_process *process, int32_t exit_code) {
    /*
     * Registry, CR3 and thread/IPC waiter transitions are committed under
     * UP IRQ exclusion. Fallible VFS provider closes must run after leaving
     * this region: their callback contract requires interrupts enabled.
     */
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_live(process) || process->teardown_busy ||
        process->state == PROS_PROCESS_DEAD ||
        process_has_children(process))
        goto out;

    if (process->state == PROS_PROCESS_ZOMBIE) {
        /* A prior provider close may have failed; preserve the zombie and retry. */
        if (!process->windows_handles || !process->linux_fds ||
            pros_win_handle_table_can_close_all(process->windows_handles) != 0 ||
            pros_linux_fd_table_can_close_all(process->linux_fds) != 0)
            goto out;
    } else {
        /* Validate every guest namespace and IPC waiter before termination. */
        if (!process->windows_handles || !process->linux_fds ||
            pros_win_handle_table_can_close_all(process->windows_handles) != 0 ||
            pros_linux_fd_table_can_close_all(process->linux_fds) != 0 ||
            thread_process_termination_preflight(process) != 0)
            goto out;

        if (current_process == process || thread_process_is_current(process)) {
            if (paging_switch_kernel() != 0)
                goto out;
            current_process = 0;
        }

        if (thread_terminate_process(process) != 0)
            goto out;

        /* Threads are stopped before the terminal state becomes observable. */
        process->exit_code = exit_code;
        process->quarantined = 0u;
        process->quarantine_previous_state = 0u;
        process->state = PROS_PROCESS_ZOMBIE;
    }

    /*
     * Claim cleanup before enabling interrupts. A parent waiter that runs
     * during provider callback preemption must not close the same FD table.
     */
    process->teardown_busy = 1u;
    rc = 1;

out:
    process_irq_restore(irq_flags);
    if (rc != 1)
        return rc;

    /* The zombie transition is persistent; notify retained PROCESS waiters. */
    (void)process_waitable_notify(process);
    int close_rc = 0;
    if (pros_win_handle_table_close_all(process->windows_handles) != 0 ||
        pros_linux_fd_table_close_all(process->linux_fds) != 0)
        close_rc = -2;

    irq_flags = process_irq_save();
    process->teardown_busy = 0u;
    process_irq_restore(irq_flags);
    return close_rc;
}
static volatile uint32_t process_wait_failure_stage;

uint32_t process_wait_last_failure_stage(void) {
    return __atomic_load_n(&process_wait_failure_stage, __ATOMIC_ACQUIRE);
}

int process_wait(struct pros_process *parent, uint64_t pid, int32_t *exit_code) {
    /*
     * First pin the zombie's registry identity under UP IRQ exclusion, then
     * run retryable provider closes outside that region. The current kernel
     * has no AP execution; an SMP process-lifetime protocol is still required
     * before this unlocked interval can be used with multiple CPUs.
     */
    __atomic_store_n(&process_wait_failure_stage, 0u, __ATOMIC_RELEASE);
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    int teardown_claimed = 0;
    struct pros_process *child = 0;
    if (!process_is_active(parent) || !exit_code || pid == 0) {
        __atomic_store_n(&process_wait_failure_stage, 1u, __ATOMIC_RELEASE);
        goto out;
    }

    child = process_lookup(pid);
    if (!child || child->parent != parent) {
        __atomic_store_n(&process_wait_failure_stage, 2u, __ATOMIC_RELEASE);
        goto out;
    }
    if (child->state != PROS_PROCESS_ZOMBIE) {
        __atomic_store_n(&process_wait_failure_stage, 3u, __ATOMIC_RELEASE);
        rc = -2;
        goto out;
    }
    if (child->teardown_busy) {
        __atomic_store_n(&process_wait_failure_stage, 4u, __ATOMIC_RELEASE);
        rc = -4;
        goto out;
    }
    if (!child->windows_handles || !child->linux_fds) {
        __atomic_store_n(&process_wait_failure_stage, 5u, __ATOMIC_RELEASE);
        rc = -3;
        goto out;
    }
    if (pros_win_handle_table_can_close_all(child->windows_handles) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 6u, __ATOMIC_RELEASE);
        rc = -3;
        goto out;
    }
    if (pros_linux_fd_table_can_close_all(child->linux_fds) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 7u, __ATOMIC_RELEASE);
        rc = -3;
        goto out;
    }

    /*
     * Reserve this zombie's teardown across the interruptible provider-close
     * window. Timer preemption can run another parent thread even on UP, so
     * IRQ exclusion alone is not a sufficient reaper-serialization protocol.
     */
    child->teardown_busy = 1u;
    teardown_claimed = 1;
    process_irq_restore(irq_flags);
    irq_flags = 0u;

    /* A failed provider close leaves its descriptor installed for retry. */
    if (pros_win_handle_table_close_all(child->windows_handles) != 0 ||
        pros_linux_fd_table_close_all(child->linux_fds) != 0) {
        irq_flags = process_irq_save();
        if (child->teardown_busy)
            child->teardown_busy = 0u;
        teardown_claimed = 0;
        rc = -4;
        goto out;
    }

    irq_flags = process_irq_save();
    if (!process_is_active(parent) || process_lookup(pid) != child ||
        child->parent != parent || child->state != PROS_PROCESS_ZOMBIE ||
        !child->teardown_busy) {
        __atomic_store_n(&process_wait_failure_stage, 10u, __ATOMIC_RELEASE);
        rc = -1;
        goto out;
    }
    if (!process_object_reap_refs_valid(child)) {
        __atomic_store_n(&process_wait_failure_stage, 11u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (process_has_children(child)) {
        __atomic_store_n(&process_wait_failure_stage, 12u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (!thread_process_reapable(child)) {
        __atomic_store_n(&process_wait_failure_stage, 13u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (!address_space_can_destroy(&child->address_space)) {
        __atomic_store_n(&process_wait_failure_stage, 14u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (handle_table_can_close_all(&child->handles) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 15u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (pros_win_handle_table_can_close_all(child->windows_handles) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 16u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (pros_linux_fd_table_can_close_all(child->linux_fds) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 17u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (pros_win_handle_table_empty(child->windows_handles) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 18u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }
    if (pros_linux_fd_table_empty(child->linux_fds) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 19u, __ATOMIC_RELEASE);
        rc = -3; goto out;
    }

    int32_t child_exit_code = child->exit_code;
    if (thread_reap_process(child) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 20u, __ATOMIC_RELEASE);
        rc = -4;
        goto out;
    }
    if (process_release_resources(child) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 21u, __ATOMIC_RELEASE);
        rc = -4;
        goto out;
    }
    child->state = PROS_PROCESS_DEAD;
    child->teardown_busy = 0u;
    teardown_claimed = 0;
    if (process_unregister(child) != 0) {
        __atomic_store_n(&process_wait_failure_stage, 22u, __ATOMIC_RELEASE);
        rc = -5;
        goto out;
    }
    *exit_code = child_exit_code;
    rc = 0;

out:
    if (teardown_claimed && child && child->teardown_busy)
        child->teardown_busy = 0u;
    process_irq_restore(irq_flags);
    return rc;
}

int process_set_state(struct pros_process *process, uint32_t state) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;

    /*
     * Serialize state publication with process_object_is_signaled() and the
     * process lifecycle paths. A retained PROCESS HANDLE may outlive registry
     * unlink, so its terminal-state observation must not race this mutation.
     */
    if (!process_is_live(process) || state > PROS_PROCESS_DEAD)
        goto out;
    if (process->state == PROS_PROCESS_DEAD &&
        state != PROS_PROCESS_DEAD)
        goto out;
    /* A quarantined process must remain scheduler-blocked until the security
     * quarantine is explicitly cleared. */
    if (process->quarantined && state != PROS_PROCESS_BLOCKED)
        goto out;
    process->state = state;
    rc = 0;

out:
    process_irq_restore(irq_flags);
    if (rc == 0 && (state == PROS_PROCESS_ZOMBIE ||
                    state == PROS_PROCESS_DEAD))
        (void)process_waitable_notify(process);
    return rc;
}

uint32_t process_state(const struct pros_process *process) {
    return process_is_live(process) ? process->state : PROS_PROCESS_DEAD;
}

/*
 * Nonblocking process-object wait state. Callers must already hold a retained
 * object reference; registry membership is deliberately not required because
 * a process HANDLE remains valid after process_wait() unlinks the descriptor.
 * Returns 1 for committed exit, 0 while active, and -1 for invalid/revoked.
 */
int process_object_is_signaled(const struct pros_process *process)
{
    uint64_t irq_flags = process_irq_save();
    int result = -1;

    if (process && process->object.type == PROS_OBJECT_PROCESS &&
        process->object.subtype == PROS_OBJECT_SUBTYPE_GENERIC &&
        process->object.reserved == 0u &&
        process->object.refcount != 0u &&
        (process->object.flags & ~PROS_OBJECT_FLAGS_ALL) == 0u &&
        (process->object.flags & PROS_OBJECT_FLAG_REVOKED) == 0u &&
        process->state <= PROS_PROCESS_DEAD) {
        result = (process->state == PROS_PROCESS_ZOMBIE ||
                  process->state == PROS_PROCESS_DEAD) ? 1 : 0;
    }

    process_irq_restore(irq_flags);
    return result;
}


#define PROS_PROCESS_WAIT_SERVICE_MAX 32u

struct process_wait_notice {
    struct pros_wait_deferred_reservation reservation;
    struct pros_thread *thread;
    uint64_t generation;
    uint8_t commit;
};

static const struct pros_wait_owner_ops process_coordinated_wait_ops_table;

static int process_waiter_find_locked(
    const struct pros_process *process,
    const struct pros_wait_registration_link *link, uint32_t *index_out)
{
    uint32_t found = 0u, matches = 0u;
    if (!process || !link)
        return -1;
    for (uint32_t i = 0u; i < process->waitable_waiter_count; ++i) {
        if (process->waitable_waiters[i] == link) {
            found = i;
            ++matches;
        }
    }
    if (matches != 1u)
        return -1;
    if (index_out)
        *index_out = found;
    return 0;
}

static int process_waitable_valid_locked(const struct pros_process *process)
{
    if (!process || process->object.type != PROS_OBJECT_PROCESS ||
        process->object.subtype != PROS_OBJECT_SUBTYPE_GENERIC ||
        process->object.reserved != 0u || process->object.refcount == 0u ||
        (process->object.flags & ~PROS_OBJECT_FLAGS_ALL) != 0u ||
        process->waitable_waiter_count > PROS_PROCESS_WAITERS_MAX ||
        process->waitable_waiter_refs < process->waitable_waiter_count)
        return 0;
    for (uint32_t i = 0u; i < process->waitable_waiter_count; ++i) {
        struct pros_wait_registration_link *link =
            process->waitable_waiters[i];
        struct pros_thread *thread =
            (link && link->registration) ? link->registration->thread : 0;
        if (!link || !thread || link->ops !=
                &process_coordinated_wait_ops_table ||
            !pros_wait_registration_link_valid(link, thread,
                link->generation, PROS_THREAD_WAIT_PROCESS,
                (void *)process) ||
            thread->wait_generation != link->generation ||
            (thread->state != PROS_THREAD_RUNNING &&
             thread->state != PROS_THREAD_BLOCKED) ||
            thread->wait_kind != PROS_THREAD_WAIT_NONE ||
            thread->wait_channel || thread->wait_ops)
            return 0;
        for (uint32_t j = i + 1u; j < process->waitable_waiter_count; ++j)
            if (process->waitable_waiters[j] == link)
                return 0;
    }
    for (uint32_t i = process->waitable_waiter_count;
         i < PROS_PROCESS_WAITERS_MAX; ++i)
        if (process->waitable_waiters[i])
            return 0;
    return 1;
}

static int process_waitable_publish_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_process *process =
        link ? (struct pros_process *)link->owner : 0;
    if (!process || !process_waitable_valid_locked(process) ||
        process->waitable_waiter_count >= PROS_PROCESS_WAITERS_MAX)
        return -1;
    for (uint32_t i = 0u; i < process->waitable_waiter_count; ++i)
        if (process->waitable_waiters[i] == link)
            return -1;
    process->waitable_waiters[process->waitable_waiter_count++] = link;
    return 0;
}

static int process_waitable_validate_locked(
    const struct pros_wait_registration_link *link)
{
    struct pros_process *process =
        link ? (struct pros_process *)link->owner : 0;
    struct pros_thread *thread =
        (link && link->registration) ? link->registration->thread : 0;
    return process && thread &&
        link->ops == &process_coordinated_wait_ops_table &&
        process_waitable_valid_locked(process) &&
        pros_wait_registration_link_valid(link, thread, link->generation,
            PROS_THREAD_WAIT_PROCESS, process) &&
        process_waiter_find_locked(process, link, 0) == 0 ? 0 : -1;
}

static int process_waitable_claim_locked(
    struct pros_wait_registration_link *link, uint32_t outcome)
{
    if (process_waitable_validate_locked(link) != 0)
        return -1;
    return pros_wait_registration_claim_link(link, outcome);
}

static int process_waitable_recheck_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_process *process =
        link ? (struct pros_process *)link->owner : 0;
    if (!process || process_waitable_validate_locked(link) != 0)
        return -1;
    uint32_t outcome = PROS_WAIT_OUTCOME_NONE;
    if (process->object.flags & PROS_OBJECT_FLAG_REVOKED)
        outcome = PROS_WAIT_OUTCOME_REVOKED;
    else if (process->state == PROS_PROCESS_ZOMBIE ||
             process->state == PROS_PROCESS_DEAD)
        outcome = PROS_WAIT_OUTCOME_SIGNALED;
    else if (process->state <= PROS_PROCESS_BLOCKED)
        return 0;
    else
        return -1;
    int rc = process_waitable_claim_locked(link, outcome);
    if (rc == 1)
        return 1;
    if (rc == 2)
        return 0; /* Persistent process state contributes one WaitAll bit. */
    if (rc == 0) {
        uint32_t state = PROS_WAIT_COORDINATOR_EMPTY;
        if (pros_wait_coordinator_read(&link->registration->coordinator,
                link->generation, &state, 0, 0) == 0 &&
            state >= PROS_WAIT_COORDINATOR_COMPLETED)
            return 1;
    }
    return rc < 0 ? -1 : 0;
}

static int process_waitable_detach_locked(
    struct pros_wait_registration_link *link)
{
    struct pros_process *process =
        link ? (struct pros_process *)link->owner : 0;
    uint32_t index = 0u;
    if (!process || process_waitable_validate_locked(link) != 0 ||
        process_waiter_find_locked(process, link, &index) != 0)
        return -1;
    for (uint32_t i = index + 1u; i < process->waitable_waiter_count; ++i)
        process->waitable_waiters[i - 1u] = process->waitable_waiters[i];
    --process->waitable_waiter_count;
    process->waitable_waiters[process->waitable_waiter_count] = 0;
    return 0;
}

static int process_waitable_lock_owner(void *owner, uint64_t *token)
{
    if (!owner || !token)
        return -1;
    *token = process_irq_save();
    return 0;
}

static void process_waitable_unlock_owner(void *owner, uint64_t token)
{
    (void)owner;
    process_irq_restore(token);
}

static int process_waitable_retain_owner(void *owner)
{
    struct pros_process *process = (struct pros_process *)owner;
    if (!process || process->waitable_waiter_refs == UINT32_MAX ||
        object_retain(&process->object) != 0)
        return -1;
    ++process->waitable_waiter_refs;
    return 0;
}

static int process_waitable_release_owner(void *owner)
{
    struct pros_process *process = (struct pros_process *)owner;
    if (!process || process->waitable_waiter_refs == 0u ||
        object_release(&process->object) != 0)
        return -1;
    --process->waitable_waiter_refs;
    return 0;
}

static int process_waitable_preflight_cancel(
    struct pros_wait_registration_link *link)
{
    return process_waitable_validate_locked(link);
}

static int process_waitable_cancel_locked(
    struct pros_wait_registration_link *link)
{
    return process_waitable_detach_locked(link);
}

static int process_waitable_notify_locked(
    struct pros_process *process, struct process_wait_notice *notices,
    uint32_t *notice_count)
{
    if (!process || !notices || !notice_count ||
        !process_waitable_valid_locked(process))
        return -1;
    if (process->state != PROS_PROCESS_ZOMBIE &&
        process->state != PROS_PROCESS_DEAD &&
        !(process->object.flags & PROS_OBJECT_FLAG_REVOKED))
        return 0;

    for (uint32_t i = 0u; i < process->waitable_waiter_count; ++i) {
        struct pros_wait_registration_link *link =
            process->waitable_waiters[i];
        struct pros_thread *thread = link->registration->thread;
        struct process_wait_notice notice = { { 0, 0u }, 0, 0u, 0u };
        if (*notice_count >= PROS_PROCESS_WAITERS_MAX)
            return -1;
        if (process_waitable_validate_locked(link) != 0)
            return -1;
        if (thread_wait_worker_reserve(&notice.reservation) != 0)
            continue;
        if (thread_wait_deferred_retain(thread) != 0) {
            (void)thread_wait_worker_cancel_reservation(
                &notice.reservation);
            continue;
        }
        uint32_t outcome =
            (process->object.flags & PROS_OBJECT_FLAG_REVOKED)
                ? PROS_WAIT_OUTCOME_REVOKED
                : PROS_WAIT_OUTCOME_SIGNALED;
        int claim = process_waitable_claim_locked(link, outcome);
        if (claim == 1) {
            notice.thread = thread;
            notice.generation = link->generation;
            notice.commit = 1u;
        } else {
            notice.thread = thread;
            notice.commit = 0u;
        }
        notices[(*notice_count)++] = notice;
    }
    return 0;
}

static int process_waitable_dispatch_notices(
    struct process_wait_notice *notices, uint32_t count)
{
    int result = 0;
    for (uint32_t i = 0u; i < count; ++i) {
        struct process_wait_notice *notice = &notices[i];
        if (notice->commit) {
            int rc;
            do {
                rc = thread_wait_worker_commit_pre_retained(
                    &notice->reservation, notice->thread,
                    notice->generation);
                if (rc == -4)
                    __asm__ volatile ("pause");
            } while (rc == -4);
            if (rc == 0 || rc == 1 || rc == -2)
                continue;
            if (thread_wait_worker_cancel_reservation(
                    &notice->reservation) == 0)
                thread_wait_deferred_release(notice->thread);
            result = -1;
        } else {
            if (thread_wait_worker_cancel_reservation(
                    &notice->reservation) != 0)
                result = -1;
            if (notice->thread)
                thread_wait_deferred_release(notice->thread);
        }
    }
    return result;
}

static int process_waitable_notify(struct pros_process *process)
{
    struct process_wait_notice notices[PROS_PROCESS_WAITERS_MAX] = { 0 };
    uint32_t count = 0u;
    uint64_t flags = process_irq_save();
    int rc = process_waitable_notify_locked(process, notices, &count);
    process_irq_restore(flags);
    int dispatch_rc = process_waitable_dispatch_notices(notices, count);
    return rc == 0 && dispatch_rc == 0 ? 0 : -1;
}

static int process_waitable_retry(struct pros_wait_registration_link *link)
{
    struct pros_process *process =
        link ? (struct pros_process *)link->owner : 0;
    return process ? process_waitable_notify(process) : -1;
}

static const struct pros_wait_owner_ops process_coordinated_wait_ops_table = {
    .kind = PROS_THREAD_WAIT_PROCESS,
    .retain_owner = process_waitable_retain_owner,
    .release_owner = process_waitable_release_owner,
    .publish_locked = process_waitable_publish_locked,
    .validate_locked = process_waitable_validate_locked,
    .claim_locked = process_waitable_claim_locked,
    .recheck_locked = process_waitable_recheck_locked,
    .retry = process_waitable_retry,
    .preflight_cancel = process_waitable_preflight_cancel,
    .detach_locked = process_waitable_detach_locked,
    .cancel_locked = process_waitable_cancel_locked,
    .lock_owner = process_waitable_lock_owner,
    .unlock_owner = process_waitable_unlock_owner,
};

const struct pros_wait_owner_ops *process_coordinated_wait_ops(void)
{
    return &process_coordinated_wait_ops_table;
}

int process_waitable_service(void)
{
    struct pros_process *snapshot[PROS_PROCESS_WAIT_SERVICE_MAX];
    uint32_t count = 0u;
    uint64_t flags = process_irq_save();
    int rc = 0;
    for (struct pros_process *process = process_list; process;
         process = process->next) {
        if (count == PROS_PROCESS_WAIT_SERVICE_MAX ||
            object_retain(&process->object) != 0) {
            rc = -1;
            break;
        }
        snapshot[count++] = process;
    }
    process_irq_restore(flags);
    for (uint32_t i = 0u; i < count; ++i) {
        struct pros_process *process = snapshot[i];
        if (process_waitable_notify(process) != 0)
            rc = -1;
        if (object_release(&process->object) != 0)
            rc = -1;
    }
    return rc;
}

uint64_t process_allowed_capabilities(const struct pros_process *process) {
    return process_is_live(process) ? process->capability_policy : 0;
}

uint64_t process_allowed_syscalls(const struct pros_process *process) {
    return process_is_live(process) ? process->syscall_policy : 0;
}

int process_set_syscall_policy(struct pros_process *process, uint64_t policy) {
    if (!process_is_active(process) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0)
        return -1;
    /* Only a Super process may tighten its own policy at this layer. */
    if (process->security_level != PROS_SECURITY_SUPER)
        return -1;
    process->syscall_policy = policy;
    return 0;
}

int process_apply_syscall_policy(struct pros_process *actor,
                                 struct pros_process *target,
                                 uint64_t policy) {
    if (!process_is_active(actor) || !process_is_active(target) ||
        (policy & ~PROSENJIT_SYSCALL_POLICY_ALL) != 0 ||
        actor->security_level != PROS_SECURITY_SUPER)
        return -1;
    target->syscall_policy = policy;
    return 0;
}

int process_grant_handle(struct pros_process *process,
                         struct pros_object *object,
                         uint64_t rights,
                         uint64_t *handle_out) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (handle_out)
        *handle_out = PROSENJIT_HANDLE_INVALID;
    if (!process_is_active(process) || !object || !handle_out || rights == 0u ||
        (rights & ~process->capability_policy) != 0u)
        goto out;
    uint64_t handle = handle_alloc(&process->handles, object, rights);
    if (handle == PROSENJIT_HANDLE_INVALID)
        goto out;
    *handle_out = handle;
    rc = 0;
out:
    process_irq_restore(irq_flags);
    return rc;
}

int process_check_handle(const struct pros_process *process,
                         uint64_t handle,
                         uint64_t required_rights,
                         uint16_t expected_type) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (process_is_active(process) &&
        (required_rights & ~process->capability_policy) == 0u)
        rc = handle_check(&process->handles, handle, required_rights,
                          expected_type);
    process_irq_restore(irq_flags);
    return rc;
}

int process_handle_type(const struct pros_process *process,
                        uint64_t handle,
                        uint16_t *type_out) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_active(process) || !type_out ||
        handle_check(&process->handles, handle, 0u, PROS_OBJECT_NONE) != 0)
        goto out;

    uint32_t slot = (uint32_t)(handle & 0xFFULL);
    const struct pros_handle_entry *entry = &process->handles.entries[slot];
    *type_out = entry->object->type;
    rc = 0;
out:
    process_irq_restore(irq_flags);
    return rc;
}

int process_revoke_handle(struct pros_process *process, uint64_t handle) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (!process_is_active(process) ||
        (process->capability_policy & PROSENJIT_CAP_ADMIN) == 0u ||
        handle_check(&process->handles, handle, PROSENJIT_CAP_ADMIN,
                     PROS_OBJECT_NONE) != 0)
        goto out;

    uint32_t slot = (uint32_t)(handle & 0xFFULL);
    struct pros_object *object = process->handles.entries[slot].object;
    if (object->type == PROS_OBJECT_IPC)
        rc = ipc_channel_revoke((struct pros_ipc_channel *)object);
    else
        rc = object_revoke_all(object);
out:
    process_irq_restore(irq_flags);
    return rc;
}

int process_close_handle(struct pros_process *process, uint64_t handle) {
    uint64_t irq_flags = process_irq_save();
    int rc = -1;
    if (process_is_active(process))
        rc = handle_close(&process->handles, handle);
    process_irq_restore(irq_flags);
    return rc;
}

uint64_t process_duplicate_handle(struct pros_process *process,
                                  uint64_t source_handle,
                                  uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(process) && requested_rights != 0u &&
        (requested_rights & ~process->capability_policy) == 0u)
        result = handle_duplicate(&process->handles, source_handle,
                                  requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_transfer_handle_copy(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(source) && process_is_active(target) &&
        source != target && requested_rights != 0u &&
        (requested_rights & ~target->capability_policy) == 0u)
        result = handle_transfer_copy(&source->handles, &target->handles,
                                      source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

uint64_t process_transfer_handle_move(struct pros_process *source,
                                      struct pros_process *target,
                                      uint64_t source_handle,
                                      uint64_t requested_rights) {
    uint64_t irq_flags = process_irq_save();
    uint64_t result = PROSENJIT_HANDLE_INVALID;
    if (process_is_active(source) && process_is_active(target) &&
        source != target && requested_rights != 0u &&
        (requested_rights & ~target->capability_policy) == 0u)
        result = handle_transfer_move(&source->handles, &target->handles,
                                      source_handle, requested_rights);
    process_irq_restore(irq_flags);
    return result;
}

void process_set_current(struct pros_process *process) {
    struct pros_process *next = process_is_active(process) ? process : 0;
    if (next == current_process) return;
    if (next) {
        if (address_space_switch(&next->address_space) != 0) return;
        current_process = next;
    } else {
        if (paging_switch_kernel() != 0) return;
        current_process = 0;
    }
}

struct pros_process *process_current(void) {
    return current_process;
}

static int process_selftest_mount_read(struct pros_block_device *device,
                                       uint64_t lba, uint32_t count,
                                       void *buffer) {
    (void)device;
    (void)lba;
    (void)count;
    (void)buffer;
    return PROS_BLOCK_OK;
}

static int process_windows_peb_selftest(void)
{
    struct pros_process process;
    uint64_t free_before = 0u;
    uint64_t free_after = 0u;
    uint64_t physical = 0u;
    uint64_t flags = 0u;
    uint64_t root_page = 0u, pdpt_page = 0u, pd_page = 0u, pt_page = 0u;
    uint64_t parameters_physical0 = 0u, parameters_physical1 = 0u;
    uint64_t parameters_flags = 0u;
    uint64_t ldr_physical = 0u, ldr_flags = 0u;
    const uint64_t parameters_va = 0x0000008000006000ULL;
    const uint64_t ldr_va = PROS_WIN_PEB_LDR_USER_VA;
    const uint64_t peb_va = 0x000000800000A000ULL;
    static const uint16_t cwd[] = {'C', ':', '\\'};
    static const uint16_t image[] = {'C', ':', '\\', 't', 'e', 's', 't', '.', 'e', 'x', 'e'};
    static const uint16_t command[] = {'"', 'C', ':', '\\', 't', 'e', 's', 't', '.', 'e', 'x', 'e', '"'};
    static const uint16_t environment[] = {'A', '=', '1', 0, 0};
    const struct pros_win_process_parameters_input parameters_input = {
        .current_directory = cwd,
        .current_directory_bytes = sizeof(cwd),
        .image_path = image,
        .image_path_bytes = sizeof(image),
        .command_line = command,
        .command_line_bytes = sizeof(command),
        .environment = environment,
        .environment_bytes = sizeof(environment)
    };
    const struct pros_win_ldr_data_input ldr_input = {
        .image_base = 0x0000008000000000ULL,
        .entry_point = 0x0000008000001000ULL,
        .image_size = 0x2000u,
        .full_image_path = image,
        .full_image_path_bytes = sizeof(image)
    };
    int rc = -41;

    /*
     * process_init() also allocates the guest handle/fd tables from kmalloc.
     * The kernel heap may retain those backing pages after kfree, so take the
     * PMM baseline after process_init and account only address-space pages.
     */
    if (process_init(&process, 0x7FFF0001u, PROS_SECURITY_LIMITED) != 0)
        return -41;
    free_before = physical_memory_free_pages();
    if (process_attach_windows_parameters(&process, parameters_va,
                                          &parameters_input) != 0) {
        rc = -42;
        goto cleanup;
    }
    if (process.windows_process_parameters_user_va != parameters_va ||
        process_attach_windows_parameters(&process, parameters_va + 0x2000u,
                                          &parameters_input) == 0 ||
        process_attach_windows_ldr(&process, ldr_va, &ldr_input) != 0 ||
        process.windows_ldr_user_va != ldr_va ||
        process_attach_windows_peb(&process, peb_va,
            0x0000008000000000ULL, ldr_va + PROS_WIN_PEB_PAGE_SIZE,
            parameters_va, 0x0000008000005000ULL, 4u) == 0 ||
        process_attach_windows_peb(&process, peb_va,
            0x0000008000000000ULL, ldr_va,
            parameters_va, 0x0000008000005000ULL, 4u) != 0) {
        rc = -42;
        goto cleanup;
    }
    if (process.windows_peb_user_va != peb_va ||
        process_attach_windows_peb(&process, peb_va + PROS_WIN_PEB_PAGE_SIZE,
            0u, 0u, 0u, 0u, 4u) == 0 ||
        process_attach_windows_peb(&process, peb_va + 1u,
            0u, 0u, 0u, 0u, 4u) == 0) {
        rc = -43;
        goto cleanup;
    }
    if (address_space_translate_user(&process.address_space, peb_va,
                                     &physical, &flags) != 0) {
        rc = -44;
        goto cleanup;
    }
    if (!physical_page_is_allocated(physical) ||
        !physical_page_is_user_mappable(physical) ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX)) {
        rc = -45;
        goto cleanup;
    }
    {
        const struct pros_win64_peb *peb =
            (const struct pros_win64_peb *)(uintptr_t)physical;
        if (peb->image_base_address != 0x0000008000000000ULL ||
            peb->ldr != ldr_va ||
            peb->process_parameters != parameters_va ||
            peb->process_heap != 0x0000008000005000ULL ||
            peb->number_of_processors != 4u) {
            rc = -46;
            goto cleanup;
        }
    }
    if (address_space_translate_user(&process.address_space, ldr_va,
                                     &ldr_physical, &ldr_flags) != 0 ||
        !physical_page_is_user_mappable(ldr_physical) ||
        (ldr_flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                      PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX)) {
        rc = -60;
        goto cleanup;
    }
    {
        const struct pros_win64_peb_ldr_data *ldr =
            (const struct pros_win64_peb_ldr_data *)(uintptr_t)ldr_physical;
        const struct pros_win64_ldr_data_table_entry *entry =
            (const struct pros_win64_ldr_data_table_entry *)
                ((const uint8_t *)(uintptr_t)ldr_physical + 0x80u);
        if (ldr->length != PROS_WIN_PEB_LDR_DATA_SIZE ||
            !ldr->initialized ||
            ldr->in_load_order_module_list.flink != ldr_va + 0x80u ||
            entry->dll_base != ldr_input.image_base ||
            entry->entry_point != ldr_input.entry_point ||
            entry->size_of_image != ldr_input.image_size ||
            entry->base_dll_name.length != 16u) {
            rc = -61;
            goto cleanup;
        }
    }
    if (address_space_translate_user(&process.address_space, parameters_va,
                                     &parameters_physical0,
                                     &parameters_flags) != 0 ||
        address_space_translate_user(&process.address_space,
            parameters_va + PROSENJIT_PAGE_SIZE,
            &parameters_physical1, &flags) != 0 ||
        parameters_physical1 != parameters_physical0 + PROSENJIT_PAGE_SIZE ||
        (parameters_flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                             PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        (flags & (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
                  PROSENJIT_PAGE_NX)) !=
            (PROSENJIT_PAGE_USER | PROSENJIT_PAGE_WRITABLE |
             PROSENJIT_PAGE_NX) ||
        !physical_page_is_user_mappable(parameters_physical0) ||
        !physical_page_is_user_mappable(parameters_physical1)) {
        rc = -56;
        goto cleanup;
    }
    {
        const struct pros_win64_process_parameters *parameters =
            (const struct pros_win64_process_parameters *)(uintptr_t)
                parameters_physical0;
        if (pros_win_process_parameters_validate(parameters) != 0 ||
            parameters->image_path_name.buffer < parameters_va ||
            parameters->command_line.buffer < parameters_va ||
            parameters->environment < parameters_va ||
            parameters->current_directory.dos_path.length != sizeof(cwd)) {
            rc = -57;
            goto cleanup;
        }
    }
    rc = 0;

cleanup:
    if (process.windows_peb_user_va == peb_va && process.address_space.root) {
        uint64_t pml4e = process.address_space.root[(peb_va >> 39) & 0x1FFu];
        root_page = (uint64_t)(uintptr_t)process.address_space.root;
        if (pml4e & PROSENJIT_PAGE_PRESENT) {
            uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4e & 0x000FFFFFFFFFF000ULL);
            uint64_t pdpte = pdpt[(peb_va >> 30) & 0x1FFu];
            pdpt_page = (uint64_t)(uintptr_t)pdpt;
            if (pdpte & PROSENJIT_PAGE_PRESENT) {
                uint64_t *pd = (uint64_t *)(uintptr_t)(pdpte & 0x000FFFFFFFFFF000ULL);
                uint64_t pde = pd[(peb_va >> 21) & 0x1FFu];
                pd_page = (uint64_t)(uintptr_t)pd;
                if (pde & PROSENJIT_PAGE_PRESENT)
                    pt_page = pde & 0x000FFFFFFFFFF000ULL;
            }
        }
    }
    if (process_spawn_abort(&process, 0) != 0)
        return -47;
    free_after = physical_memory_free_pages();
    if (process.address_space.root)
        return -48;
    if (process.address_space.owned_pages)
        return -49;
    if (physical_page_is_allocated(physical))
        return -50;
    if (ldr_physical && physical_page_is_allocated(ldr_physical))
        return -62;
    if (parameters_physical0 &&
        physical_page_is_allocated(parameters_physical0))
        return -58;
    if (parameters_physical1 &&
        physical_page_is_allocated(parameters_physical1))
        return -59;
    if (root_page && physical_page_is_allocated(root_page))
        return -52;
    if (pdpt_page && physical_page_is_allocated(pdpt_page))
        return -53;
    if (pd_page && physical_page_is_allocated(pd_page))
        return -54;
    if (pt_page && physical_page_is_allocated(pt_page))
        return -55;
    /*
     * The baseline is taken after process_init(), so it already includes
     * the process PML4 root. Mapping parameters, loader data and PEB allocates
     * four data leaves plus PDPT/PD/PT. Teardown also frees the pre-baseline
     * PML4 root, so the net PMM increase is exactly one page. Per-leaf checks
     * verify data-page release.
     */
    if (free_after != free_before + 1u) {
        if (free_after > free_before + 1u) {
            uint64_t extra_pages = free_after - free_before - 1u;
            return extra_pages <= 1000u ? -(1200 + (int)extra_pages) : -2400;
        }
        uint64_t missing_pages = free_before + 1u - free_after;
        return missing_pages <= 1000u ? -(100 + (int)missing_pages) : -1200;
    }
    return rc;
}

static int process_selftest_run(void)
{
    struct pros_process parent;
    struct pros_process child;
    struct pros_block_device mount_device = {0};
    struct pros_vfs_mount test_mount = {0};
    struct pros_vfs_mount replacement_mount = {0};
    struct pros_object handle_test_object;
    struct pros_object transfer_test_object;
    struct pros_object exit_guest_object;
    struct pros_object guest_transfer_object;
    uint64_t guest_source_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_target_process_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_target_denied_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_copy_handle = PROS_WIN_HANDLE_INVALID;
    uint64_t guest_move_handle = PROS_WIN_HANDLE_INVALID;
    struct pros_object *guest_transfer_acquired = 0;
    uint64_t guest_transfer_rights = 0u;
    struct pros_ipc_channel revoke_test_channel;
    uint64_t revoke_source_handle = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_read_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_admin_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_child_admin_probe = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_copy = PROSENJIT_HANDLE_INVALID;
    uint64_t revoke_move = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_value = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_duplicate = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_copy = PROSENJIT_HANDLE_INVALID;
    uint64_t handle_test_move = PROSENJIT_HANDLE_INVALID;
    uint16_t handle_test_type = PROS_OBJECT_NONE;
    struct pros_object guest_fd_test_object;
    struct pros_object *guest_fd_acquired = 0;
    uint64_t guest_fd_rights = 0u;
    uint32_t guest_fd_flags = 0u;
    int32_t guest_fd_test_fd = PROS_LINUX_FD_INVALID;
    int32_t exit_code = 0;

    if (process_manager_init() != 0)
        return -1;
    int windows_peb_rc = process_windows_peb_selftest();
    if (windows_peb_rc != 0)
        return windows_peb_rc;
    int windows_path_rc = process_spawn_path_contract_selftest();
    if (windows_path_rc != 0)
        return -2500 + windows_path_rc;
    if (process_create(0, &parent, 1001u, PROS_SECURITY_SUPER) != 0)
        return -2;

    object_init(&handle_test_object, PROS_OBJECT_FILE);
    if (process_grant_handle(&parent, &handle_test_object,
                             PROSENJIT_CAP_READ, &handle_test_value) != 0 ||
        process_handle_type(&parent, handle_test_value,
                            &handle_test_type) != 0 ||
        handle_test_type != PROS_OBJECT_FILE ||
        process_handle_type(&parent, handle_test_value | (1ULL << 32),
                            &handle_test_type) == 0 ||
        process_check_handle(&parent, handle_test_value,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_close_handle(&parent, handle_test_value) != 0 ||
        handle_test_object.refcount != 1u ||
        process_close_handle(&parent, handle_test_value) == 0)
        return -32;
    if (object_release_owner(&handle_test_object) != 0 ||
        handle_test_object.refcount != 0u ||
        handle_test_object.type != PROS_OBJECT_NONE)
        return -37;

    if (block_device_init(&mount_device, 512u, 1u,
                          process_selftest_mount_read, 0, 0) != PROS_BLOCK_OK ||
        vfs_mount_init(&test_mount, PROS_FS_PROSENJIT,
                       &mount_device, 0, 1u) != PROS_VFS_OK ||
        vfs_mount_activate(&test_mount) != PROS_VFS_OK ||
        process_set_root_mount(&parent, &test_mount) != 0 ||
        parent.root_mount != &test_mount || test_mount.lifetime_refs != 1u ||
        vfs_mount_deactivate(&test_mount) != PROS_VFS_EBUSY)
        return -20;
    if (vfs_mount_init(&replacement_mount, PROS_FS_PROSENJIT,
                       &mount_device, 0, 1u) != PROS_VFS_OK ||
        vfs_mount_activate(&replacement_mount) != PROS_VFS_OK ||
        process_set_root_mount(&parent, &replacement_mount) != 0 ||
        parent.root_mount != &replacement_mount ||
        test_mount.lifetime_refs != 0u ||
        replacement_mount.lifetime_refs != 1u ||
        process_set_root_mount(&parent, &test_mount) != 0 ||
        parent.root_mount != &test_mount ||
        test_mount.lifetime_refs != 1u ||
        replacement_mount.lifetime_refs != 0u ||
        vfs_mount_deactivate(&replacement_mount) != PROS_VFS_OK)
        return -22;
    /*
     * A failure immediately after process initialization occurs after root
     * mount inheritance. Abort must release the child's reference exactly
     * once while preserving the parent's binding.
     */
    {
        static struct pros_process spawn_child;
        static struct pros_thread spawn_thread;
        static const uint8_t spawn_image[] = {0x7fu, 0x45u, 0x4cu, 0x46u};
        struct pros_file_admission_record spawn_record = {0};
        pros_sha256(spawn_image, sizeof(spawn_image), spawn_record.sha256);
        process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_INIT);
        if (process_spawn(&parent, &spawn_child, &spawn_thread,
                          1003u, 1003u, PROS_SECURITY_LIMITED,
                          spawn_image, sizeof(spawn_image), &spawn_record,
                          0, 0u, 0, 0u) == 0 ||
            process_lookup(1003u) != 0 ||
            spawn_child.object.refcount != 0u ||
            spawn_child.root_mount != 0 ||
            spawn_child.address_space.root != 0 ||
            test_mount.lifetime_refs != 1u)
            return -23;
    }
    /*
     * Exercise the complete PE startup transaction through PEB, process
     * parameters, per-thread TEB and the first user IRET frame. Inject failure
     * immediately before queue admission so rollback must reclaim every
     * image/stack/runtime mapping and detach the unpublished thread.
     */
    {
        static struct pros_process windows_spawn_child;
        static struct pros_thread windows_spawn_thread;
        static uint8_t pe_image[0x800];
        struct pros_file_admission_record pe_admission = {0};
        const uint32_t pe_off = 0x80u;
        const uint32_t opt_off = pe_off + 24u;
        const uint32_t sec_off = opt_off + 240u;

#define PE_TEST_PUT16(off, value) do { \
    pe_image[(off)] = (uint8_t)(value); \
    pe_image[(off) + 1u] = (uint8_t)((value) >> 8); \
} while (0)
#define PE_TEST_PUT32(off, value) do { \
    uint32_t pe_v = (uint32_t)(value); \
    for (uint32_t pe_i = 0u; pe_i < 4u; ++pe_i) \
        pe_image[(off) + pe_i] = (uint8_t)(pe_v >> (pe_i * 8u)); \
} while (0)
#define PE_TEST_PUT64(off, value) do { \
    uint64_t pe_v = (uint64_t)(value); \
    for (uint32_t pe_i = 0u; pe_i < 8u; ++pe_i) \
        pe_image[(off) + pe_i] = (uint8_t)(pe_v >> (pe_i * 8u)); \
} while (0)
        for (uint32_t i = 0u; i < sizeof(pe_image); ++i)
            pe_image[i] = 0u;
        pe_image[0] = 'M';
        pe_image[1] = 'Z';
        PE_TEST_PUT32(0x3Cu, pe_off);
        pe_image[pe_off] = 'P';
        pe_image[pe_off + 1u] = 'E';
        PE_TEST_PUT16(pe_off + 4u, PROS_WIN_PE_MACHINE_AMD64);
        PE_TEST_PUT16(pe_off + 6u, 1u);
        PE_TEST_PUT16(pe_off + 20u, 240u);
        PE_TEST_PUT16(opt_off, PROS_WIN_PE_OPTIONAL_MAGIC_PE32_PLUS);
        PE_TEST_PUT32(opt_off + 16u, 0x1000u);
        PE_TEST_PUT64(opt_off + 24u, 0x0000000140000000ULL);
        PE_TEST_PUT32(opt_off + 32u, 0x1000u);
        PE_TEST_PUT32(opt_off + 36u, 0x200u);
        PE_TEST_PUT32(opt_off + 56u, 0x2000u);
        PE_TEST_PUT32(opt_off + 60u, 0x400u);
        PE_TEST_PUT16(opt_off + 68u, 3u);
        PE_TEST_PUT32(opt_off + 108u, 16u);
        PE_TEST_PUT32(opt_off + 112u + 5u * 8u, 0x1100u);
        PE_TEST_PUT32(opt_off + 112u + 5u * 8u + 4u, 12u);
        pe_image[sec_off] = '.';
        pe_image[sec_off + 1u] = 't';
        pe_image[sec_off + 2u] = 'e';
        pe_image[sec_off + 3u] = 'x';
        pe_image[sec_off + 4u] = 't';
        PE_TEST_PUT32(sec_off + 8u, 0x200u);
        PE_TEST_PUT32(sec_off + 12u, 0x1000u);
        PE_TEST_PUT32(sec_off + 16u, 0x200u);
        PE_TEST_PUT32(sec_off + 20u, 0x400u);
        PE_TEST_PUT32(sec_off + 36u, 0x60000020u);
        pe_image[0x400u] = 0xC3u;
        PE_TEST_PUT64(0x480u, 0x0000000140004321ULL);
        PE_TEST_PUT32(0x500u, 0x1000u);
        PE_TEST_PUT32(0x504u, 12u);
        PE_TEST_PUT16(0x508u, (uint16_t)((10u << 12) | 0x080u));
        PE_TEST_PUT16(0x50Au, 0u);
#undef PE_TEST_PUT16
#undef PE_TEST_PUT32
#undef PE_TEST_PUT64

        pe_admission.security.state = PROS_FILE_TRUSTED;
        pe_admission.security.action = PROS_FILE_ALLOW;
        pe_admission.security.evidence = PROS_FILE_EVIDENCE_FORMAT_VALID |
                                         PROS_FILE_EVIDENCE_LOCAL_TRUST;
        pros_sha256(pe_image, sizeof(pe_image), pe_admission.sha256);
        process_spawn_test_fail_once(PROS_PROCESS_SPAWN_FAIL_AFTER_USER_FRAME);
        int windows_spawn_rc = process_spawn_windows(
            &parent, &windows_spawn_child, &windows_spawn_thread,
            1004u, 1004u, PROS_SECURITY_LIMITED,
            pe_image, sizeof(pe_image), &pe_admission);
        if (windows_spawn_rc != -5005 ||
            process_lookup(1004u) != 0 ||
            windows_spawn_child.object.refcount != 0u ||
            windows_spawn_child.address_space.root != 0 ||
            windows_spawn_child.windows_peb_user_va != 0u ||
            windows_spawn_child.windows_process_parameters_user_va != 0u ||
            windows_spawn_thread.state != PROS_THREAD_DEAD ||
            windows_spawn_thread.user_gs_base != 0u ||
            test_mount.lifetime_refs != 1u)
            return -25;
    }
    if (parent.state != PROS_PROCESS_READY ||
        process_lookup(1001u) != &parent)
        return -3;
    object_init(&guest_fd_test_object, PROS_OBJECT_FILE);
    guest_fd_test_fd = pros_linux_fd_install(
        parent.linux_fds, &guest_fd_test_object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE, 0u, 3);
    if (guest_fd_test_fd != 3 ||
        process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) != 0)
        return -4;
    if (child.root_mount != &test_mount || test_mount.lifetime_refs != 2u)
        return -21;
    if (pros_linux_fd_acquire(child.linux_fds, guest_fd_test_fd,
            PROS_OBJECT_FILE, &guest_fd_acquired, &guest_fd_rights,
            &guest_fd_flags) != 0 ||
        guest_fd_acquired != &guest_fd_test_object ||
        guest_fd_rights != (PROSENJIT_CAP_READ | PROSENJIT_CAP_WRITE) ||
        guest_fd_flags != 0u ||
        object_release(guest_fd_acquired) != 0 ||
        pros_linux_fd_close(child.linux_fds, guest_fd_test_fd) != 0 ||
        pros_linux_fd_close(parent.linux_fds, guest_fd_test_fd) != 0 ||
        object_release_owner(&guest_fd_test_object) != 0)
        return -38;
    if (parent.uid != 0u || parent.gid != 0u ||
        child.uid != 1002u || child.gid != 1002u)
        return -30;
    if (!parent.fs_identity_valid || parent.fs_uid != 1001u ||
        parent.fs_gid != 1001u || !child.fs_identity_valid ||
        child.fs_uid != 1002u || child.fs_gid != 1002u)
        return -31;
    /* Process wrappers preserve the native attenuation/transfer contract. */
    object_init(&transfer_test_object, PROS_OBJECT_FILE);
    if (process_grant_handle(
            &parent, &transfer_test_object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE |
                PROSENJIT_CAP_TRANSFER,
            &handle_test_value) != 0)
        return -33;
    handle_test_duplicate = process_duplicate_handle(
        &parent, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_duplicate == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_check_handle(&parent, handle_test_duplicate,
                             PROSENJIT_CAP_DUPLICATE, PROS_OBJECT_FILE) == 0 ||
        process_duplicate_handle(&parent, handle_test_value,
                                 PROSENJIT_CAP_WRITE) !=
            PROSENJIT_HANDLE_INVALID)
        return -34;
    handle_test_copy = process_transfer_handle_copy(
        &parent, &child, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_copy == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_value,
                             PROSENJIT_CAP_TRANSFER, PROS_OBJECT_FILE) != 0 ||
        process_check_handle(&child, handle_test_copy,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_transfer_handle_copy(&parent, &child, handle_test_value,
                                     PROSENJIT_CAP_ADMIN) !=
            PROSENJIT_HANDLE_INVALID)
        return -35;
    handle_test_move = process_transfer_handle_move(
        &parent, &child, handle_test_value, PROSENJIT_CAP_READ);
    if (handle_test_move == PROSENJIT_HANDLE_INVALID ||
        process_check_handle(&parent, handle_test_value, 0u,
                             PROS_OBJECT_NONE) == 0 ||
        process_check_handle(&child, handle_test_move,
                             PROSENJIT_CAP_READ, PROS_OBJECT_FILE) != 0 ||
        process_close_handle(&parent, handle_test_duplicate) != 0 ||
        process_close_handle(&child, handle_test_copy) != 0 ||
        process_close_handle(&child, handle_test_move) != 0 ||
        transfer_test_object.refcount != 1u)
        return -36;
    if (object_release_owner(&transfer_test_object) != 0 ||
        transfer_test_object.refcount != 0u ||
        transfer_test_object.type != PROS_OBJECT_NONE)
        return -38;

    /*
     * Guest DuplicateHandle authority is mediated by a process HANDLE, not a
     * PID or caller-supplied process pointer. Copy attenuates; move consumes.
     */
    object_init(&guest_transfer_object, PROS_OBJECT_FILE);
    if (pros_win_handle_install(parent.windows_handles,
            &guest_transfer_object, PROS_WIN_ACCESS_DUP_HANDLE,
            PROSENJIT_CAP_TRANSFER, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_source_handle = pros_win_handle_install(
        parent.windows_handles, &guest_transfer_object,
        PROS_WIN_ACCESS_READ,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_TRANSFER, 0u);
    guest_target_process_handle = pros_win_handle_install(
        parent.windows_handles, &child.object,
        PROS_WIN_ACCESS_DUP_HANDLE, PROSENJIT_CAP_TRANSFER, 0u);
    guest_target_denied_handle = pros_win_handle_install(
        parent.windows_handles, &child.object,
        PROS_WIN_ACCESS_READ, PROSENJIT_CAP_READ, 0u);
    if (guest_source_handle == PROS_WIN_HANDLE_INVALID ||
        guest_target_process_handle == PROS_WIN_HANDLE_INVALID ||
        guest_target_denied_handle == PROS_WIN_HANDLE_INVALID)
        return -42;
    if (process_duplicate_guest_handle(
            &parent, guest_target_denied_handle, guest_source_handle,
            PROS_WIN_ACCESS_READ, 0u, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_copy_handle = process_duplicate_guest_handle(
        &parent, guest_target_process_handle, guest_source_handle,
        PROS_WIN_ACCESS_READ, 1u, 0u);
    if (guest_copy_handle == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(child.windows_handles, guest_copy_handle,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &guest_transfer_acquired, &guest_transfer_rights) != 0 ||
        guest_transfer_acquired != &guest_transfer_object ||
        guest_transfer_rights != PROSENJIT_CAP_READ ||
        object_release(guest_transfer_acquired) != 0)
        return -42;
    guest_transfer_acquired = 0;
    if (process_duplicate_guest_handle(
            &parent, guest_target_process_handle, guest_source_handle,
            PROS_WIN_ACCESS_WRITE, 0u, 0u) != PROS_WIN_HANDLE_INVALID)
        return -42;
    guest_move_handle = process_duplicate_guest_handle(
        &parent, guest_target_process_handle, guest_source_handle,
        PROS_WIN_ACCESS_READ, 0u, 1u);
    if (guest_move_handle == PROS_WIN_HANDLE_INVALID ||
        pros_win_handle_acquire(parent.windows_handles, guest_source_handle,
            PROS_WIN_ACCESS_READ, PROS_OBJECT_FILE,
            &guest_transfer_acquired, &guest_transfer_rights) == 0) {
        if (guest_transfer_acquired)
            (void)object_release(guest_transfer_acquired);
        return -42;
    }
    guest_transfer_acquired = 0;
    if (pros_win_handle_close(child.windows_handles, guest_copy_handle) != 0 ||
        pros_win_handle_close(child.windows_handles, guest_move_handle) != 0 ||
        pros_win_handle_close(parent.windows_handles,
                              guest_target_process_handle) != 0 ||
        pros_win_handle_close(parent.windows_handles,
                              guest_target_denied_handle) != 0 ||
        guest_transfer_object.refcount != 1u ||
        object_release_owner(&guest_transfer_object) != 0)
        return -42;

    /* ADMIN revocation invalidates every attenuated and transferred copy. */
    if (ipc_channel_init(&revoke_test_channel) != PROSENJIT_IPC_OK)
        return -39;
    if (process_grant_handle(
            &parent, &revoke_test_channel.object,
            PROSENJIT_CAP_READ | PROSENJIT_CAP_DUPLICATE |
                PROSENJIT_CAP_TRANSFER | PROSENJIT_CAP_ADMIN,
            &revoke_source_handle) != 0)
        return -39;
    revoke_read_duplicate = process_duplicate_handle(
        &parent, revoke_source_handle, PROSENJIT_CAP_READ);
    revoke_admin_duplicate = process_duplicate_handle(
        &parent, revoke_source_handle,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_ADMIN);
    revoke_copy = process_transfer_handle_copy(
        &parent, &child, revoke_source_handle, PROSENJIT_CAP_READ);
    revoke_move = process_transfer_handle_move(
        &parent, &child, revoke_source_handle, PROSENJIT_CAP_READ);
    if (revoke_read_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_admin_duplicate == PROSENJIT_HANDLE_INVALID ||
        revoke_copy == PROSENJIT_HANDLE_INVALID ||
        revoke_move == PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&parent, revoke_read_duplicate) == 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) != 0)
        return -40;
    /* A forged ADMIN table entry still cannot bypass a limited process policy. */
    revoke_child_admin_probe = handle_alloc(
        &child.handles, &revoke_test_channel.object,
        PROSENJIT_CAP_READ | PROSENJIT_CAP_ADMIN);
    if (revoke_child_admin_probe == PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&child, revoke_child_admin_probe) == 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) != 0 ||
        process_close_handle(&child, revoke_child_admin_probe) != 0 ||
        process_revoke_handle(&parent, revoke_admin_duplicate) != 0 ||
        process_check_handle(&parent, revoke_read_duplicate,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&parent, revoke_admin_duplicate,
                             PROSENJIT_CAP_ADMIN, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&child, revoke_copy,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_check_handle(&child, revoke_move,
                             PROSENJIT_CAP_READ, PROS_OBJECT_IPC) == 0 ||
        process_duplicate_handle(&parent, revoke_read_duplicate,
                                 PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID ||
        process_transfer_handle_copy(&parent, &child,
                                     revoke_read_duplicate,
                                     PROSENJIT_CAP_READ) !=
            PROSENJIT_HANDLE_INVALID ||
        process_revoke_handle(&parent, revoke_admin_duplicate) == 0)
        return -40;
    if (process_close_handle(&parent, revoke_read_duplicate) != 0 ||
        process_close_handle(&parent, revoke_admin_duplicate) != 0 ||
        process_close_handle(&child, revoke_copy) != 0 ||
        process_close_handle(&child, revoke_move) != 0 ||
        revoke_test_channel.object.refcount != 1u ||
        ipc_channel_destroy(&revoke_test_channel) != PROSENJIT_IPC_OK ||
        revoke_test_channel.object.refcount != 0u ||
        revoke_test_channel.object.type != PROS_OBJECT_NONE)
        return -41;

    if (child.parent != &parent || child.parent_pid != parent.pid)
        return -5;
    if (process_create(&parent, &child, 1002u, PROS_SECURITY_LIMITED) == 0)
        return -6;

    /* Quarantine must prevent an ordinary state transition from escaping
     * the security-enforced BLOCKED state. */
    child.quarantined = 1u;
    child.state = PROS_PROCESS_BLOCKED;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_set_state(&child, PROS_PROCESS_READY) == 0 ||
        process_state(&child) != PROS_PROCESS_BLOCKED)
        return -7;
    child.quarantined = 0u;
    child.quarantine_previous_state = 0u;
    child.state = PROS_PROCESS_READY;

    /* Parent cannot exit while it still has a live child. */
    if (process_exit(&parent, 7) == 0)
        return -7;

    /* Guest HANDLEs and FDs are closed at exit, before parent reap. */
    object_init(&exit_guest_object, PROS_OBJECT_FILE);
    if (pros_win_handle_install(child.windows_handles, &exit_guest_object,
            PROS_WIN_ACCESS_READ, PROSENJIT_CAP_READ, 1u) ==
            PROS_WIN_HANDLE_INVALID ||
        pros_linux_vfs_process_teardown_test_install(
            child.linux_fds, &test_mount) != 0)
        return -8;

    /*
     * Windows namespace cleanup succeeds first. The child's final VFS FD
     * provider close then fails once: exit must preserve a retryable zombie
     * and its Linux FD table rather than freeing either resource.
     */
    child.quarantined = 1u;
    child.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&child, 42) != -2 ||
        process_state(&child) != PROS_PROCESS_ZOMBIE ||
        process_lookup(child.pid) != &child ||
        !child.windows_handles || !child.linux_fds ||
        child.quarantined || child.quarantine_previous_state != 0u ||
        pros_win_handle_table_empty(child.windows_handles) != 0 ||
        pros_linux_fd_table_empty(child.linux_fds) == 0 ||
        pros_linux_vfs_process_teardown_test_close_calls() != 1u ||
        exit_guest_object.refcount != 1u ||
        object_release_owner(&exit_guest_object) != 0)
        return -8;
    /* A second waiter must not enter while the first owns unlocked cleanup. */
    child.teardown_busy = 1u;
    if (process_wait(&parent, child.pid, &exit_code) != -4)
        return -44;
    child.teardown_busy = 0u;
    if (process_wait(&parent, child.pid, &exit_code) != 0 ||
        exit_code != 42 || process_lookup(child.pid) != 0 ||
        child.root_mount != 0 || test_mount.lifetime_refs != 1u ||
        child.windows_handles != 0 || child.linux_fds != 0 ||
        pros_linux_vfs_process_teardown_test_close_calls() != 2u)
        return -9;

    parent.quarantined = 1u;
    parent.quarantine_previous_state = (uint8_t)PROS_PROCESS_READY + 1u;
    if (process_exit(&parent, 7) != 0 ||
        parent.quarantined ||
        parent.quarantine_previous_state != 0u ||
        process_state(&parent) != PROS_PROCESS_ZOMBIE)
        return -10;

    if (process_wait(&parent, child.pid, &exit_code) == 0)
        return -11;
    if (process_wait(&parent, parent.pid, &exit_code) == 0)
        return -12;
    if (process_release_resources(&parent) != 0 ||
        parent.root_mount != 0 || test_mount.lifetime_refs != 0u ||
        vfs_mount_deactivate(&test_mount) != PROS_VFS_OK)
        return -13;
    parent.state = PROS_PROCESS_DEAD;
    if (process_unregister(&parent) != 0)
        return -14;
    return 0;
}


/*
 * Isolated process lifecycle tests must not erase the live boot process
 * registry or current-process context while kernel startup is in progress.
 */
int process_selftest(void)
{
    uint64_t irq_flags = process_irq_save();
    int nested_context_rejected = !process_vfs_callback_context_safe();
    process_irq_restore(irq_flags);
    if (!nested_context_rejected || !process_vfs_callback_context_safe())
        return -900;

    struct pros_process *saved_process_list = process_list;
    struct pros_process *saved_current_process = current_process;
    uint64_t saved_next_pid = next_pid;

    int rc = process_selftest_run();
    int scheduler_rc = thread_manager_selftest_reset();

    process_list = saved_process_list;
    current_process = saved_current_process;
    next_pid = saved_next_pid;
    if (rc == 0 && scheduler_rc != 0)
        rc = -1;
    return rc;
}

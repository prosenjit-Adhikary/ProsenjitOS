#include "iommu.h"
#include "ticket_lock.h"

struct iommu_mapping {
    uint64_t iova;
    uint64_t physical;
    uint64_t length;
    uint8_t active;
    uint8_t quarantined;
};

struct iommu_domain {
    uint64_t device_id;
    uint8_t attached;
    struct iommu_mapping mappings[PROS_IOMMU_MAX_MAPPINGS];
};

static struct pros_ticket_lock iommu_lock = PROS_TICKET_LOCK_INITIALIZER;
static const struct pros_iommu_backend *iommu_backend;
static struct iommu_domain iommu_domains[PROS_IOMMU_MAX_DOMAINS];
static uint8_t iommu_enabled;
static uint8_t iommu_initializing;

static int iommu_power_of_two(uint64_t value)
{
    return value != 0u && (value & (value - 1u)) == 0u;
}

static int iommu_align_up(uint64_t value, uint64_t alignment,
                          uint64_t *out)
{
    uint64_t mask = alignment - 1u;
    if (!out || value > UINT64_MAX - mask)
        return 0;
    *out = (value + mask) & ~mask;
    return 1;
}

static uint64_t iommu_lock_acquire(void)
{
    return pros_ticket_lock_acquire(&iommu_lock);
}

static void iommu_lock_release(uint64_t flags)
{
    pros_ticket_lock_release(&iommu_lock, flags);
}

static uint32_t iommu_find_domain(uint64_t device_id, uint32_t *free_slot)
{
    uint32_t free_index = PROS_IOMMU_MAX_DOMAINS;
    for (uint32_t i = 0u; i < PROS_IOMMU_MAX_DOMAINS; ++i) {
        if (iommu_domains[i].attached &&
            iommu_domains[i].device_id == device_id) {
            if (free_slot) *free_slot = free_index;
            return i;
        }
        if (!iommu_domains[i].attached &&
            free_index == PROS_IOMMU_MAX_DOMAINS)
            free_index = i;
    }
    if (free_slot) *free_slot = free_index;
    return PROS_IOMMU_MAX_DOMAINS;
}

int pros_iommu_register_backend(const struct pros_iommu_backend *backend)
{
    uint64_t flags;
    int rc;
    if (!backend || !backend->name || !backend->enable ||
        !backend->attach || !backend->map || !backend->unmap)
        return PROS_IOMMU_EINVAL;

    flags = iommu_lock_acquire();
    if (iommu_backend || iommu_enabled || iommu_initializing) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ESTATE;
    }
    iommu_initializing = 1u;
    /* Keep the backend invisible until hardware reports translation enabled. */
    iommu_lock_release(flags);
    rc = backend->enable(backend->context);

    flags = iommu_lock_acquire();
    iommu_initializing = 0u;
    if (rc != 0) {
        iommu_lock_release(flags);
        return rc == PROS_IOMMU_ENOTSUP ? PROS_IOMMU_ENOTSUP :
                                          PROS_IOMMU_EIO;
    }
    if (iommu_backend || iommu_enabled) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ESTATE;
    }
    iommu_backend = backend;
    __atomic_store_n(&iommu_enabled, 1u, __ATOMIC_RELEASE);
    iommu_lock_release(flags);
    return PROS_IOMMU_OK;
}

int pros_iommu_isolation_active(void)
{
    return __atomic_load_n(&iommu_enabled, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t pros_iommu_domain_count(void)
{
    uint32_t count = 0u;
    uint64_t flags = iommu_lock_acquire();
    for (uint32_t i = 0u; i < PROS_IOMMU_MAX_DOMAINS; ++i)
        if (iommu_domains[i].attached)
            ++count;
    iommu_lock_release(flags);
    return count;
}

const char *pros_iommu_backend_name(void)
{
    const struct pros_iommu_backend *backend;
    uint64_t flags = iommu_lock_acquire();
    backend = iommu_backend;
    iommu_lock_release(flags);
    return backend ? backend->name : "identity-fallback";
}

static int iommu_allocate_iova(const struct iommu_domain *domain,
                               uint64_t length, uint64_t alignment,
                               uint64_t *out)
{
    uint64_t candidate;
    if (length > PROS_IOMMU_IOVA_MAX - PROS_IOMMU_IOVA_MIN ||
        !iommu_align_up(PROS_IOMMU_IOVA_MIN, alignment, &candidate))
        return 0;
    for (;;) {
        uint64_t end;
        int moved = 0;
        if (length == 0u || candidate > PROS_IOMMU_IOVA_MAX - length)
            return 0;
        end = candidate + length;
        for (uint32_t i = 0u; i < PROS_IOMMU_MAX_MAPPINGS; ++i) {
            const struct iommu_mapping *m = &domain->mappings[i];
            uint64_t m_end;
            if (!m->active)
                continue;
            if (m->length == 0u || m->iova > PROS_IOMMU_IOVA_MAX - m->length)
                return 0;
            m_end = m->iova + m->length;
            if (candidate < m_end && m->iova < end) {
                if (!iommu_align_up(m_end, alignment, &candidate))
                    return 0;
                moved = 1;
                break;
            }
        }
        if (!moved) {
            *out = candidate;
            return 1;
        }
    }
}

int pros_iommu_map(uint64_t device_id, uint64_t physical, uint64_t length,
                   uint64_t alignment, uint32_t permissions,
                   uint64_t *iova_out)
{
    uint64_t flags, iova;
    uint32_t domain_index, free_domain, mapping_slot = PROS_IOMMU_MAX_MAPPINGS;
    int rc;
    if (!device_id || !iova_out || !length ||
        physical > UINT64_MAX - length ||
        (physical & 0xFFFu) != 0u || (length & 0xFFFu) != 0u ||
        (permissions & ~(PROS_IOMMU_READ | PROS_IOMMU_WRITE)) != 0u ||
        permissions == 0u || alignment < 4096u ||
        !iommu_power_of_two(alignment))
        return PROS_IOMMU_EINVAL;

    flags = iommu_lock_acquire();
    if (!iommu_enabled || !iommu_backend) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ENOTSUP;
    }
    domain_index = iommu_find_domain(device_id, &free_domain);
    if (domain_index == PROS_IOMMU_MAX_DOMAINS) {
        if (free_domain == PROS_IOMMU_MAX_DOMAINS) {
            iommu_lock_release(flags);
            return PROS_IOMMU_ENOSPC;
        }
        rc = iommu_backend->attach(iommu_backend->context, device_id);
        if (rc != 0) {
            iommu_lock_release(flags);
            return PROS_IOMMU_EIO;
        }
        domain_index = free_domain;
        iommu_domains[domain_index].device_id = device_id;
        iommu_domains[domain_index].attached = 1u;
    }

    for (uint32_t i = 0u; i < PROS_IOMMU_MAX_MAPPINGS; ++i) {
        if (!iommu_domains[domain_index].mappings[i].active) {
            mapping_slot = i;
            break;
        }
    }
    if (mapping_slot == PROS_IOMMU_MAX_MAPPINGS ||
        !iommu_allocate_iova(&iommu_domains[domain_index], length,
                             alignment, &iova)) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ENOSPC;
    }

    rc = iommu_backend->map(iommu_backend->context, device_id, iova,
                            physical, length, permissions);
    if (rc == PROS_IOMMU_EQUARANTINED) {
        struct iommu_mapping *m =
            &iommu_domains[domain_index].mappings[mapping_slot];
        m->iova = iova;
        m->physical = physical;
        m->length = length;
        m->active = 1u;
        m->quarantined = 1u;
        *iova_out = iova;
        iommu_lock_release(flags);
        return PROS_IOMMU_EQUARANTINED;
    }
    if (rc != 0) {
        iommu_lock_release(flags);
        return rc == PROS_IOMMU_ENOTSUP ? PROS_IOMMU_ENOTSUP :
                                          PROS_IOMMU_EIO;
    }
    iommu_domains[domain_index].mappings[mapping_slot].iova = iova;
    iommu_domains[domain_index].mappings[mapping_slot].physical = physical;
    iommu_domains[domain_index].mappings[mapping_slot].length = length;
    iommu_domains[domain_index].mappings[mapping_slot].active = 1u;
    *iova_out = iova;
    iommu_lock_release(flags);
    return PROS_IOMMU_OK;
}

int pros_iommu_unmap(uint64_t device_id, uint64_t iova,
                     uint64_t physical, uint64_t length)
{
    uint64_t flags;
    uint32_t domain_index;
    if (!device_id || !iova || !physical || !length ||
        (iova & 0xFFFu) != 0u || (physical & 0xFFFu) != 0u ||
        (length & 0xFFFu) != 0u)
        return PROS_IOMMU_EINVAL;

    flags = iommu_lock_acquire();
    if (!iommu_enabled || !iommu_backend) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ENOTSUP;
    }
    domain_index = iommu_find_domain(device_id, 0);
    if (domain_index == PROS_IOMMU_MAX_DOMAINS) {
        iommu_lock_release(flags);
        return PROS_IOMMU_ESTATE;
    }
    for (uint32_t i = 0u; i < PROS_IOMMU_MAX_MAPPINGS; ++i) {
        struct iommu_mapping *m = &iommu_domains[domain_index].mappings[i];
        if (!m->active || m->iova != iova)
            continue;
        if (m->physical != physical || m->length != length ||
            m->quarantined) {
            iommu_lock_release(flags);
            return PROS_IOMMU_ESTATE;
        }
        /* Do not recycle the IOVA unless the backend confirms invalidation. */
        if (iommu_backend->unmap(iommu_backend->context, device_id,
                                 iova, physical, length) != 0) {
            iommu_lock_release(flags);
            return PROS_IOMMU_EIO;
        }
        *m = (struct iommu_mapping){0};
        iommu_lock_release(flags);
        return PROS_IOMMU_OK;
    }
    iommu_lock_release(flags);
    return PROS_IOMMU_ESTATE;
}

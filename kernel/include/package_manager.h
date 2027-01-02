#ifndef PROSENJIT_PACKAGE_MANAGER_H
#define PROSENJIT_PACKAGE_MANAGER_H
#include <stdint.h>
#define PROS_PKG_SERVICE_OK 0
#define PROS_PKG_SERVICE_EINVAL -1
#define PROS_PKG_SERVICE_ESTATE -2
#define PROS_PKG_SERVICE_EIO -3
#define PROS_PKG_SERVICE_ENOTSUP -4
#define PROS_PKG_SERVICE_EBUSY -5
#define PROS_PKG_SERVICE_IMAGE_MAX (8u * 1024u * 1024u)
#define PROS_PKG_SERVICE_FILE_MAX (1u * 1024u * 1024u)
/* Kernel-only package service; not a userspace syscall ABI. */
int pros_pkg_service_init(void);
int pros_pkg_service_status(void);
uint32_t pros_pkg_service_failure_stage(void);
int32_t pros_pkg_service_failure_rc(void);
uint32_t pros_pkg_service_failure_detail_stage(void);
int32_t pros_pkg_service_failure_detail_rc(void);
int pros_pkg_service_install_image(const uint8_t *, uint64_t);
int pros_pkg_service_inspect_image(const uint8_t *, uint64_t);
int pros_pkg_service_remove(const char *);
int pros_pkg_service_rollback(const char *);
int pros_pkg_service_verify(const char *);
int pros_pkg_service_resolve_entry(const char *, char *, uint64_t);
/* Caller supplies image storage (up to PROS_PKG_SERVICE_FILE_MAX) and 192-byte manifest storage. */
int pros_pkg_service_read_native_app(const char *, uint8_t *, uint64_t,
                                     uint64_t *, uint8_t *, uint64_t,
                                     uint64_t *);
#ifdef PROSENJIT_TEST_BOOT
/* Test-boot-only fixture-key acceptance against the published native RootFS. */
int pros_pkg_service_selftest(void);
#endif
#endif

#include "package_manager.h"
#include "package_service_gate.h"
#include "heap.h"
#include "rootfs.h"
#include "vfs.h"
#include "../user/pkg/pkg.h"
#include "security_file.h"
#ifdef PROSENJIT_TEST_BOOT
#include "pkg_fixtures.h"
#endif

#define PKG_STORE_ROOT "/var/lib/prosenjit/packages"
#define PKG_STORE_ROOT_LEN (sizeof(PKG_STORE_ROOT) - 1u)
enum { PKG_SERVICE_UNINITIALIZED, PKG_SERVICE_INITIALIZING, PKG_SERVICE_READY, PKG_SERVICE_FAILED };

struct pkg_service {
    struct pros_rootfs_snapshot snapshot;
    struct pros_pkg_fs fs;
    struct pros_pkg_policy policy;
    struct pros_pkg_manager manager;
    /* Serializes every service call that shares manager/workspace memory. */
    struct pros_pkg_service_gate api_gate;
    /* Core filesystem transaction admission remains a separate lock. */
    volatile uint32_t transaction_busy;
    uint8_t *scratch;
    uint8_t initialized;
};
static struct pkg_service package_service;
static struct pros_pkg_workspace package_workspace;
#ifdef PROSENJIT_TEST_BOOT
static struct pros_pkg_key package_service_test_key;
#endif
static volatile uint32_t package_service_state;
static volatile uint32_t package_service_failure_stage;
static volatile int32_t package_service_failure_rc;
static volatile uint32_t package_service_failure_detail_stage;
static volatile int32_t package_service_failure_detail_rc;

static void pkg_note_failure(uint32_t stage, int32_t rc)
{
    __atomic_store_n(&package_service_failure_detail_rc, rc, __ATOMIC_RELEASE);
    __atomic_store_n(&package_service_failure_detail_stage, stage, __ATOMIC_RELEASE);
}
static void pkg_zero(void *dst, uint64_t n) {
    uint8_t *p=(uint8_t *)dst;
    while(n--) *p++=0u;
}
static uint64_t pkg_path_len(const char *p) {
    uint64_t n=0u; if(!p) return 0u;
    while(n<PROS_VFS_PATH_MAX && p[n]) ++n;
    return n;
}
static int pkg_path_valid(const char *p) {
    uint64_t n,part,i;
    if(!p || p[0]!='/' || (n=pkg_path_len(p))<=PKG_STORE_ROOT_LEN ||
       n>=PROS_VFS_PATH_MAX || p[PKG_STORE_ROOT_LEN]!='/') return 0;
    for(i=0u;i<PKG_STORE_ROOT_LEN;++i) if(p[i]!=PKG_STORE_ROOT[i]) return 0;
    part=PKG_STORE_ROOT_LEN+1u;
    for(i=part;i<=n;++i) {
        char c=p[i];
        if(c=='\\' || (c!='\0' && ((uint8_t)c<0x20u || (uint8_t)c>0x7eu))) return 0;
        if(c=='/' || c=='\0') {
            uint64_t z=i-part;
            if(!z || (z==1u && p[part]=='.') ||
               (z==2u && p[part]=='.' && p[part+1u]=='.')) return 0;
            part=i+1u;
        }
    }
    return 1;
}
static int pkg_path_selftest(void)
{
    char unterminated[PROS_VFS_PATH_MAX];
    uint64_t i;
    for (i = 0u; i < PROS_VFS_PATH_MAX; ++i) unterminated[i] = 'x';
    for (i = 0u; i < PKG_STORE_ROOT_LEN; ++i) unterminated[i] = PKG_STORE_ROOT[i];
    unterminated[PKG_STORE_ROOT_LEN] = '/';
    return
        pkg_path_valid("/var/lib/prosenjit/packages/db") &&
        pkg_path_valid("/var/lib/prosenjit/packages/store/com.example.app/payload/bin/app") &&
        !pkg_path_valid("/etc/passwd") &&
        !pkg_path_valid("var/lib/prosenjit/packages/db") &&
        !pkg_path_valid("/var/lib/prosenjit/packages/../etc/passwd") &&
        !pkg_path_valid("/var/lib/prosenjit/packages//db") &&
        !pkg_path_valid("/var/lib/prosenjit/packages/db\\\\escape") &&
        !pkg_path_valid("/var/lib/prosenjit/packages/db\\001bad") &&
        !pkg_path_valid(unterminated);
}
static int pkg_read(void *ctx,const char *path,uint8_t *buf,uint64_t cap,uint64_t *out) {
    struct pkg_service *s=(struct pkg_service *)ctx;
    struct pros_vfs_file f;
    uint64_t pos=0u;
    int rc;

    if(!s || !s->initialized || !path || !buf || !out) {
        pkg_note_failure(41u, PROS_VFS_EINVAL);
        return PROS_PKG_FS_ERROR;
    }
    if(!pkg_path_valid(path)) {
        pkg_note_failure(42u, PROS_VFS_EINVAL);
        return PROS_PKG_FS_ERROR;
    }
    *out=0u;
    rc=vfs_kernel_file_open(s->snapshot.mount,path,PROS_VFS_O_READ,&f);
    if(rc!=PROS_VFS_OK) {
        if(rc==PROS_VFS_ENOENT) return PROS_PKG_FS_NOENT;
        pkg_note_failure(43u, (int32_t)rc);
        return PROS_PKG_FS_ERROR;
    }
    if(!f.vnode || f.vnode->type!=PROS_VFS_NODE_FILE || f.vnode->size>cap) {
        pkg_note_failure(44u, PROS_VFS_EIO);
        (void)vfs_file_close(&f);
        return PROS_PKG_FS_ERROR;
    }
    while(pos<f.vnode->size) {
        uint64_t remain=f.vnode->size-pos;
        uint32_t want=remain>65536u?65536u:(uint32_t)remain,got=0u;
        rc=vfs_file_read(&f,buf+pos,want,&got);
        if(rc!=PROS_VFS_OK || !got || got>want) {
            pkg_note_failure(45u, rc!=PROS_VFS_OK?(int32_t)rc:PROS_VFS_EIO);
            (void)vfs_file_close(&f);
            return PROS_PKG_FS_ERROR;
        }
        pos+=got;
    }
    rc=vfs_file_close(&f);
    if(rc!=PROS_VFS_OK) {
        pkg_note_failure(46u, (int32_t)rc);
        return PROS_PKG_FS_ERROR;
    }
    *out=pos;
    return PROS_PKG_FS_OK;
}

_Static_assert(sizeof(struct pros_vfs_file)<=sizeof(((struct pros_pkg_stream *)0)->opaque),"package stream handle storage");
static int pkg_read_open(void *ctx,const char *path,struct pros_pkg_stream *st) {
 struct pkg_service *s=ctx; struct pros_vfs_file *f; int rc;
 if(!s||!s->initialized||!st||!pkg_path_valid(path)) return PROS_PKG_FS_ERROR;
 pkg_zero(st,sizeof(*st)); f=(struct pros_vfs_file *)st->opaque;
 rc=vfs_kernel_file_open(s->snapshot.mount,path,PROS_VFS_O_READ,f);
 if(rc!=PROS_VFS_OK) return rc==PROS_VFS_ENOENT?PROS_PKG_FS_NOENT:PROS_PKG_FS_ERROR;
 if(!f->vnode||f->vnode->type!=PROS_VFS_NODE_FILE) { (void)vfs_file_close(f); pkg_zero(st,sizeof(*st)); return PROS_PKG_FS_ERROR; }
 st->size=f->vnode->size; return PROS_PKG_FS_OK;
}
static int pkg_read_next(void *ctx,struct pros_pkg_stream *st,uint8_t *buf,uint32_t cap,uint32_t *got) {
 struct pkg_service *s=ctx;
 if(!s||!s->initialized||!st||!buf||!cap||!got) return PROS_PKG_FS_ERROR;
 *got=0u;
 return vfs_file_read((struct pros_vfs_file *)st->opaque,buf,cap,got)==PROS_VFS_OK&&*got<=cap?PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
}
static int pkg_read_close(void *ctx,struct pros_pkg_stream *st) {
 struct pkg_service *s=ctx; int rc;
 if(!s||!s->initialized||!st) return PROS_PKG_FS_ERROR;
 rc=vfs_file_close((struct pros_vfs_file *)st->opaque); pkg_zero(st,sizeof(*st));
 return rc==PROS_VFS_OK?PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
}
static int pkg_write(void *ctx,const char *path,const uint8_t *buf,uint64_t len,int exec) {
    struct pkg_service *s=(struct pkg_service *)ctx; struct pros_vfs_file f;
    uint64_t pos=0u; int rc,close_rc;
    if(!s || !s->initialized || !pkg_path_valid(path) || (!buf && len) ||
       (exec!=0 && exec!=1)) return PROS_PKG_FS_ERROR;
    rc=vfs_kernel_file_open(s->snapshot.mount,path,PROS_VFS_O_WRITE|PROS_VFS_O_CREATE,&f);
    if(rc!=PROS_VFS_OK) return PROS_PKG_FS_ERROR;
    rc=vfs_file_truncate(&f,0u);
    while(rc==PROS_VFS_OK && pos<len) {
        uint64_t remain=len-pos;
        uint32_t want=remain>65536u?65536u:(uint32_t)remain,done=0u;
        rc=vfs_file_write(&f,buf+pos,want,&done);
        if(rc!=PROS_VFS_OK || !done || done>want) { rc=PROS_VFS_EIO; break; }
        pos+=done;
    }
    close_rc=vfs_file_close(&f);
    if(rc!=PROS_VFS_OK || close_rc!=PROS_VFS_OK || pos!=len) return PROS_PKG_FS_ERROR;
    if(vfs_kernel_chown(s->snapshot.mount,path,0u,0u)!=PROS_VFS_OK ||
       vfs_kernel_chmod(s->snapshot.mount,path,exec?0555u:0444u)!=PROS_VFS_OK)
        return PROS_PKG_FS_ERROR;
    return PROS_PKG_FS_OK;
}
static int pkg_mkdir(void *ctx,const char *path) {
    struct pkg_service *s=(struct pkg_service *)ctx; struct pros_vfs_vnode *v=0; int rc;
    if(!s || !s->initialized || !pkg_path_valid(path)) return PROS_PKG_FS_ERROR;
    rc=vfs_kernel_path_lookup(s->snapshot.mount,path,&v);
    if(rc==PROS_VFS_OK) {
        int ok=v && v->type==PROS_VFS_NODE_DIRECTORY;
        if(v) (void)vfs_vnode_put(v);
        return ok?PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
    }
    if(rc!=PROS_VFS_ENOENT) return PROS_PKG_FS_ERROR;
    return vfs_kernel_mkdir(s->snapshot.mount,path)==PROS_VFS_OK?PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
}
static int pkg_remove(void *ctx,const char *path) {
    struct pkg_service *s=(struct pkg_service *)ctx; struct pros_vfs_vnode *v=0;
    enum pros_vfs_node_type type; int rc;
    if(!s || !s->initialized || !pkg_path_valid(path)) return PROS_PKG_FS_ERROR;
    rc=vfs_kernel_path_lookup(s->snapshot.mount,path,&v);
    if(rc==PROS_VFS_ENOENT) return PROS_PKG_FS_NOENT;
    if(rc!=PROS_VFS_OK || !v) return PROS_PKG_FS_ERROR;
    type=v->type; (void)vfs_vnode_put(v);
    if(type==PROS_VFS_NODE_FILE) rc=vfs_kernel_unlink(s->snapshot.mount,path);
    else if(type==PROS_VFS_NODE_DIRECTORY) rc=vfs_kernel_rmdir(s->snapshot.mount,path);
    else return PROS_PKG_FS_ERROR;
    if(rc==PROS_VFS_OK) return PROS_PKG_FS_OK;
    return rc==PROS_VFS_ENOENT?PROS_PKG_FS_NOENT:PROS_PKG_FS_ERROR;
}
static int pkg_sync(void *ctx) {
    struct pkg_service *s=(struct pkg_service *)ctx;
    return s && s->initialized && vfs_kernel_sync(s->snapshot.mount)==PROS_VFS_OK
        ? PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
}
static int pkg_lock(void *ctx) {
    struct pkg_service *s=(struct pkg_service *)ctx; uint32_t expected=0u;
    if(!s || !s->initialized) return PROS_PKG_FS_ERROR;
    return __atomic_compare_exchange_n(&s->transaction_busy,&expected,1u,0,
        __ATOMIC_ACQUIRE,__ATOMIC_RELAXED)?PROS_PKG_FS_OK:PROS_PKG_FS_ERROR;
}
static void pkg_unlock(void *ctx) {
    struct pkg_service *s=(struct pkg_service *)ctx;
    if(s) __atomic_store_n(&s->transaction_busy,0u,__ATOMIC_RELEASE);
}
static int pkg_ensure_dir(struct pros_vfs_mount *m,const char *path,uint16_t mode) {
    struct pros_vfs_vnode *v=0; int rc=vfs_kernel_path_lookup(m,path,&v);
    if(rc==PROS_VFS_ENOENT) {
        rc=vfs_kernel_mkdir(m,path); if(rc!=PROS_VFS_OK) return rc;
        rc=vfs_kernel_path_lookup(m,path,&v);
    }
    if(rc!=PROS_VFS_OK || !v) return rc==PROS_VFS_OK?PROS_VFS_EIO:rc;
    if(v->type!=PROS_VFS_NODE_DIRECTORY) { (void)vfs_vnode_put(v); return PROS_VFS_ENOTDIR; }
    (void)vfs_vnode_put(v);
    if(vfs_kernel_chown(m,path,0u,0u)!=PROS_VFS_OK ||
       vfs_kernel_chmod(m,path,mode)!=PROS_VFS_OK) return PROS_VFS_EPERM;
    return PROS_VFS_OK;
}
static int pkg_prepare_store(struct pros_vfs_mount *m, volatile uint32_t *stage_out) {
    static const struct { const char *p; uint16_t mode; } d[]={
        {"/var",0755u},{"/var/lib",0755u},{"/var/lib/prosenjit",0755u},
        {PKG_STORE_ROOT,0700u}
    };
    for(uint32_t i=0;i<sizeof(d)/sizeof(d[0]);++i) {
        int rc;
        if(stage_out)
            __atomic_store_n(stage_out,10u+i,__ATOMIC_RELEASE);
        rc=pkg_ensure_dir(m,d[i].p,d[i].mode);
        if(rc!=PROS_VFS_OK) return rc;
    }
    if(stage_out)
        __atomic_store_n(stage_out,20u,__ATOMIC_RELEASE);
    return vfs_kernel_sync(m);
}

int pros_pkg_service_init(void) {
    uint32_t expected=PKG_SERVICE_UNINITIALIZED; struct pros_vfs_mount *m; int rc;
    if(!__atomic_compare_exchange_n(&package_service_state,&expected,PKG_SERVICE_INITIALIZING,
       0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        if(expected==PKG_SERVICE_READY) return PROS_PKG_SERVICE_OK;
        return expected==PKG_SERVICE_INITIALIZING?PROS_PKG_SERVICE_ESTATE:PROS_PKG_SERVICE_EIO;
    }
    pkg_zero(&package_service,sizeof(package_service));
    if(!pkg_path_selftest()) {
        __atomic_store_n(&package_service_failure_stage,3u,__ATOMIC_RELEASE);
        rc=PROS_PKG_SERVICE_EINVAL;
        goto fail;
    }
    __atomic_store_n(&package_service_failure_stage,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&package_service_failure_rc,0,__ATOMIC_RELEASE);
    __atomic_store_n(&package_service_failure_detail_stage,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&package_service_failure_detail_rc,0,__ATOMIC_RELEASE);
    pkg_zero(&package_workspace,sizeof(package_workspace));
    __atomic_store_n(&package_service_failure_stage,1u,__ATOMIC_RELEASE);
    rc=pros_rootfs_snapshot_acquire(&package_service.snapshot);
    if(rc!=PROS_ROOTFS_OK) goto fail;
    m=package_service.snapshot.mount;
    if(!m || m->type!=PROS_FS_PROSENJIT || m->read_only || !m->device || !m->device->flush) {
        __atomic_store_n(&package_service_failure_stage,2u,__ATOMIC_RELEASE);
        rc=PROS_PKG_SERVICE_ENOTSUP; goto fail;
    }
    rc=pkg_prepare_store(m,&package_service_failure_stage);
    if(rc!=PROS_VFS_OK) goto fail;
    __atomic_store_n(&package_service_failure_stage,30u,__ATOMIC_RELEASE);
    package_service.scratch=kmalloc(PROS_PKG_SERVICE_IO_CHUNK);
    if(!package_service.scratch) { rc=PROS_PKG_SERVICE_EIO; goto fail; }
    package_workspace.scratch=package_service.scratch;
    package_workspace.scratch_size=PROS_PKG_SERVICE_IO_CHUNK;
    package_service.fs.ctx=&package_service;
    package_service.fs.read=pkg_read; package_service.fs.read_open=pkg_read_open;
    package_service.fs.read_next=pkg_read_next; package_service.fs.read_close=pkg_read_close;
    package_service.fs.write=pkg_write;
    package_service.fs.mkdir=pkg_mkdir;
    package_service.fs.remove=pkg_remove; package_service.fs.sync=pkg_sync;
    package_service.fs.lock=pkg_lock; package_service.fs.unlock=pkg_unlock;
    /*
     * Production has no package publisher provisioned and remains fail-closed.
     * The deterministic com.test.* publisher exists only in PROSENJIT_TEST_BOOT
     * images so QEMU can exercise this service against the published RootFS.
     * It is unrelated to, and never derived from, the INIT_IMAGE trust key.
     */
#ifdef PROSENJIT_TEST_BOOT
    for (uint32_t i = 0u; i < 32u; ++i)
        package_service_test_key.public_key[i] = pkg_fixture_pub[i];
    package_service_test_key.id_prefix = "com.test.";
    package_service_test_key.revoked = 0;
    package_service.policy.keys = &package_service_test_key;
    package_service.policy.key_count = 1u;
#else
    package_service.policy.keys = 0;
    package_service.policy.key_count = 0u;
#endif
    package_service.policy.allow_unsigned_development = 0;
    package_service.manager.fs=&package_service.fs;
    package_service.manager.policy=&package_service.policy;
    package_service.manager.ws=&package_workspace;
    package_service.manager.root=PKG_STORE_ROOT;
    package_service.initialized=1u;
    __atomic_store_n(&package_service_failure_stage,40u,__ATOMIC_RELEASE);
    rc=pros_pkg_recover(&package_service.manager);
    if(rc!=PROS_PKG_OK) goto fail;
    __atomic_store_n(&package_service_failure_stage,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&package_service_state,PKG_SERVICE_READY,__ATOMIC_RELEASE);
    return PROS_PKG_SERVICE_OK;
fail:
    __atomic_store_n(&package_service_failure_rc,(int32_t)rc,__ATOMIC_RELEASE);
    package_service.initialized=0u;
    if(package_service.scratch) { kfree(package_service.scratch); package_service.scratch=0; }
    if(package_service.snapshot.active) (void)pros_rootfs_snapshot_release(&package_service.snapshot);
    __atomic_store_n(&package_service_state,PKG_SERVICE_FAILED,__ATOMIC_RELEASE);
    return rc==PROS_PKG_SERVICE_ENOTSUP?PROS_PKG_SERVICE_ENOTSUP:PROS_PKG_SERVICE_EIO;
}
uint32_t pros_pkg_service_failure_stage(void) { return __atomic_load_n(&package_service_failure_stage,__ATOMIC_ACQUIRE); }
int32_t pros_pkg_service_failure_rc(void) { return __atomic_load_n(&package_service_failure_rc,__ATOMIC_ACQUIRE); }
uint32_t pros_pkg_service_failure_detail_stage(void) { return __atomic_load_n(&package_service_failure_detail_stage,__ATOMIC_ACQUIRE); }
int32_t pros_pkg_service_failure_detail_rc(void) { return __atomic_load_n(&package_service_failure_detail_rc,__ATOMIC_ACQUIRE); }
int pros_pkg_service_status(void) {
    uint32_t s=__atomic_load_n(&package_service_state,__ATOMIC_ACQUIRE);
    return s==PKG_SERVICE_READY?PROS_PKG_SERVICE_OK:
           s==PKG_SERVICE_FAILED?PROS_PKG_SERVICE_EIO:PROS_PKG_SERVICE_ESTATE;
}
static int pkg_service_ready(void) {
    return __atomic_load_n(&package_service_state,__ATOMIC_ACQUIRE)==PKG_SERVICE_READY &&
           package_service.initialized;
}

/*
 * The package core has one shared workspace (manifests, database snapshots
 * and scratch storage). Serialize every service entry point, including
 * read-only inspect/verify/resolve calls. This is deliberately non-blocking:
 * a concurrent or re-entrant caller gets EBUSY rather than spinning or
 * depending on scheduler-aware mutex support.
 */
static int pkg_service_api_enter(void) {
    if (!pkg_service_ready())
        return PROS_PKG_SERVICE_ESTATE;
    if (pros_pkg_service_gate_try_enter(&package_service.api_gate) !=
        PROS_PKG_SERVICE_GATE_OK)
        return PROS_PKG_SERVICE_EBUSY;
    return PROS_PKG_SERVICE_OK;
}

static void pkg_service_api_leave(void) {
    pros_pkg_service_gate_leave(&package_service.api_gate);
}
int pros_pkg_service_install_image(const uint8_t *image,uint64_t length) {
    int rc;
    if(!pkg_service_ready()) return PROS_PKG_SERVICE_ESTATE;
    if(!image || !length) return PROS_PKG_EINVAL;
    rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    if(!package_service.policy.key_count) rc=PROS_PKG_ETRUST;
    else rc=pros_pkg_install(&package_service.manager,image,length,0u);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_inspect_image(const uint8_t *image,uint64_t length) {
    int rc;
    if(!pkg_service_ready()) return PROS_PKG_SERVICE_ESTATE;
    if(!image || !length || length>PROS_PKG_SERVICE_IMAGE_MAX) return PROS_PKG_EINVAL;
    rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    if(!package_service.policy.key_count) rc=PROS_PKG_ETRUST;
    else rc=pros_pkg_inspect(&package_service.manager,image,length);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_remove(const char *id) {
    int rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    rc=pros_pkg_remove(&package_service.manager,id);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_rollback(const char *id) {
    int rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    rc=pros_pkg_rollback(&package_service.manager,id);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_verify(const char *id) {
    int rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    rc=pros_pkg_verify(&package_service.manager,id);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_read_native_app(const char *id, uint8_t *image,
                                     uint64_t image_capacity, uint64_t *image_length,
                                     uint8_t *manifest, uint64_t manifest_capacity,
                                     uint64_t *manifest_length) {
    int rc;
    if (!id || !image || !image_length || !manifest || !manifest_length)
        return PROS_PKG_SERVICE_EINVAL;
    *image_length = 0u;
    *manifest_length = 0u;
    if (manifest_capacity < PROS_PKG_NATIVE_APP_MANIFEST_BYTES)
        return PROS_PKG_SERVICE_EINVAL;
    rc = pkg_service_api_enter();
    if (rc != PROS_PKG_SERVICE_OK) return rc;
    rc = pros_pkg_read_native_app(&package_service.manager, id, image,
        image_capacity, image_length, manifest, manifest_capacity,
        manifest_length);
    pkg_service_api_leave();
    return rc;
}
int pros_pkg_service_resolve_entry(const char *id,char *path,uint64_t capacity) {
    int rc=pkg_service_api_enter();
    if(rc!=PROS_PKG_SERVICE_OK) return rc;
    rc=pros_pkg_resolve_entry(&package_service.manager,id,path,capacity);
    pkg_service_api_leave();
    return rc;
}

#ifdef PROSENJIT_TEST_BOOT
int pros_pkg_service_selftest(void)
{
    char entry[PROS_PKG_FSPATH_LEN];
    int rc;

    if (!pkg_service_ready())
        return -1;

    rc = pros_pkg_service_remove("com.test.app");
    if (rc != PROS_PKG_OK && rc != PROS_PKG_ENOTFOUND)
        return -2;

    if (pros_pkg_service_inspect_image(pkg_fixture_v1,
                                       sizeof(pkg_fixture_v1)) != PROS_PKG_OK)
        return -3;
    if (pros_pkg_service_install_image(pkg_fixture_v1,
                                       sizeof(pkg_fixture_v1)) != PROS_PKG_OK)
        return -4;
    if (pros_pkg_service_verify("com.test.app") != PROS_PKG_OK)
        return -5;
    if (pros_pkg_service_resolve_entry("com.test.app", entry,
                                       sizeof(entry)) != PROS_PKG_OK)
        return -6;
    if (!pkg_path_valid(entry))
        return -7;

    if (pros_pkg_service_install_image(pkg_fixture_v2,
                                       sizeof(pkg_fixture_v2)) != PROS_PKG_OK)
        return -8;
    if (pros_pkg_service_verify("com.test.app") != PROS_PKG_OK)
        return -9;
    if (pros_pkg_service_rollback("com.test.app") != PROS_PKG_OK)
        return -10;
    if (pros_pkg_service_verify("com.test.app") != PROS_PKG_OK)
        return -11;
    if (pros_pkg_service_remove("com.test.app") != PROS_PKG_OK)
        return -12;
    if (pros_pkg_service_verify("com.test.app") != PROS_PKG_ENOTFOUND)
        return -13;

    /* A nested service call must fail cleanly instead of racing shared state. */
    if (pkg_service_api_enter() != PROS_PKG_SERVICE_OK)
        return -14;
    if (pros_pkg_service_verify("com.test.app") != PROS_PKG_SERVICE_EBUSY) {
        pkg_service_api_leave();
        return -15;
    }
    pkg_service_api_leave();

    return 0;
}
#endif

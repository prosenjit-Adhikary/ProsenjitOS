#include "display.h"

static uint8_t display_ready;

static const struct pros_display_backend *backend_of(const struct pros_driver_device *d)
{
    if (!d || d->class_id != PROS_DEVICE_CLASS_DISPLAY ||
        d->state != PROS_DEVICE_BOUND || !d->driver_data) return 0;
    const struct pros_display_backend *b =
        (const struct pros_display_backend *)d->driver_data;
    if (b->magic != PROS_DISPLAY_BACKEND_MAGIC ||
        b->abi_version != PROS_DISPLAY_ABI_VERSION ||
        !b->get_info || !b->present) return 0;
    return b;
}

int pros_display_init(void) { display_ready = 1u; return PROS_DRIVER_OK; }

int pros_display_bind(uint32_t id)
{
    if (!display_ready || id == 0u) return PROS_DRIVER_EINVAL;
    const struct pros_driver_device *d = pros_device_get_ref(id);
    if (!d) return PROS_DRIVER_ENODEV;

    int rc;
    if (d->class_id != PROS_DEVICE_CLASS_DISPLAY)
        rc = PROS_DRIVER_ENOTSUP;
    else if (!d->driver || d->state != PROS_DEVICE_BOUND)
        rc = PROS_DRIVER_ENODEV;
    else
        rc = backend_of(d) ? PROS_DRIVER_OK : PROS_DRIVER_ENOTSUP;

    (void)pros_device_put(id, d);
    return rc;
}

int pros_display_unbind(uint32_t id)
{
    if (!display_ready || id == 0u) return PROS_DRIVER_EINVAL;
    const struct pros_driver_device *d = pros_device_get_ref(id);
    if (!d) return PROS_DRIVER_ENODEV;
    int rc = d->class_id == PROS_DEVICE_CLASS_DISPLAY ?
        PROS_DRIVER_OK : PROS_DRIVER_ENOTSUP;
    (void)pros_device_put(id, d);
    return rc;
}

static int display_info_validate(const struct pros_display_info *info)
{
    uint64_t minimum_pitch, required_size;
    if (!info || !info->width || !info->height ||
        info->width > PROS_DISPLAY_MAX_WIDTH ||
        info->height > PROS_DISPLAY_MAX_HEIGHT ||
        !info->framebuffer || !info->framebuffer_size ||
        (info->format != PROS_DISPLAY_FORMAT_XRGB8888 &&
         info->format != PROS_DISPLAY_FORMAT_RGBX8888 &&
         info->format != PROS_DISPLAY_FORMAT_BGRX8888))
        return PROS_DRIVER_EIO;

    minimum_pitch = (uint64_t)info->width * 4u;
    if ((uint64_t)info->pitch < minimum_pitch)
        return PROS_DRIVER_EIO;
    required_size = (uint64_t)info->pitch * info->height;
    if (required_size > info->framebuffer_size ||
        info->framebuffer_size > UINT64_MAX - info->framebuffer)
        return PROS_DRIVER_EIO;
    return PROS_DRIVER_OK;
}

int pros_display_get_info(uint32_t id, struct pros_display_info *info)
{
    if (!display_ready || !info || id == 0u) return PROS_DRIVER_EINVAL;
    const struct pros_driver_device *device = pros_device_get_ref(id);
    if (!device) return PROS_DRIVER_ENODEV;

    const struct pros_display_backend *backend = backend_of(device);
    int rc = backend ? backend->get_info(backend->ctx, info) :
                       PROS_DRIVER_ENODEV;
    if (rc == PROS_DRIVER_OK)
        rc = display_info_validate(info);
    (void)pros_device_put(id, device);
    return rc;
}

int pros_display_present(uint32_t id, const void *pixels, uint64_t size)
{
    if (!display_ready || !pixels || !size || id == 0u)
        return PROS_DRIVER_EINVAL;

    const struct pros_driver_device *device = pros_device_get_ref(id);
    if (!device)
        return PROS_DRIVER_ENODEV;
    const struct pros_display_backend *backend = backend_of(device);
    if (!backend) {
        (void)pros_device_put(id, device);
        return PROS_DRIVER_ENODEV;
    }

    struct pros_display_info info;
    int rc = backend->get_info(backend->ctx, &info);
    if (rc == PROS_DRIVER_OK)
        rc = display_info_validate(&info);
    if (rc == PROS_DRIVER_OK &&
        (size < (uint64_t)info.width * info.height * 4u ||
         size > info.framebuffer_size))
        rc = PROS_DRIVER_EINVAL;
    if (rc == PROS_DRIVER_OK)
        rc = backend->present(backend->ctx, pixels, size);

    (void)pros_device_put(id, device);
    return rc;
}

struct display_test_state { uint32_t presents; struct pros_display_info info; };
static int test_info(void *ctx, struct pros_display_info *i)
{ struct display_test_state *s=ctx; if(!s||!i)return PROS_DRIVER_EINVAL;*i=s->info;return 0; }
static int test_present(void *ctx, const void *p, uint64_t n)
{ struct display_test_state *s=ctx; if(!s||!p||!n)return PROS_DRIVER_EINVAL;++s->presents;return 0; }
static int test_probe(struct pros_driver_device *d)
{
    static struct display_test_state s;
    static struct pros_display_backend b;
    if(!d)return PROS_DRIVER_EINVAL;
    s.presents=0u; s.info.width=640u; s.info.height=480u; s.info.pitch=2560u;
    s.info.format=PROS_DISPLAY_FORMAT_XRGB8888; s.info.framebuffer=0xE0000000ULL; s.info.framebuffer_size=1228800ULL;
    b.magic=PROS_DISPLAY_BACKEND_MAGIC;b.abi_version=PROS_DISPLAY_ABI_VERSION;
    b.get_info=test_info;b.present=test_present;b.ctx=&s;d->driver_data=&b;return 0;
}
static int test_remove(struct pros_driver_device *d)
{ if(!d)return PROS_DRIVER_EINVAL;d->driver_data=0;return 0; }

int pros_display_selftest(void)
{
    static const struct pros_driver_id ids[]={{PROS_DRIVER_BUS_VIRTUAL,0xD15Au,1u,3u,0u,0u}};
    static const struct pros_driver_ops ops={test_probe,test_remove,0,0};
    static const struct pros_driver drv={
        "display-selftest","1.0.0",PROS_DRIVER_ABI_VERSION,PROS_DRIVER_FLAG_NATIVE,
        PROS_DRIVER_ORIGIN_NATIVE,ids,1u,&ops,0,{0}
    };
    static struct pros_driver_device dev={
        0,PROS_DRIVER_BUS_VIRTUAL,PROS_DEVICE_CLASS_DISPLAY,PROS_DEVICE_DISCOVERED,
        {PROS_DRIVER_BUS_VIRTUAL,0xD15Au,1u,3u,0u,0u},"display-selftest",0,0,0
    };
    static uint8_t px[1228800]; struct pros_display_info i;
    if(pros_display_init()!=0)return -1;
    if(pros_driver_register(&drv)!=0)return -2;
    if(pros_device_register(&dev)!=0)return -3;
    if(pros_driver_bind(dev.id)!=0)return -4;
    if(pros_display_bind(dev.id)!=0)return -5;
    if(pros_display_get_info(dev.id,&i)!=0||i.width!=640u||i.height!=480u)return -6;
    if(pros_display_present(dev.id,px,sizeof(px))!=0)return -7;
    if(pros_display_present(dev.id,px,4u)!=PROS_DRIVER_EINVAL)return -8;
    if(pros_display_present(dev.id,px,1228801ULL)!=PROS_DRIVER_EINVAL)return -9;
    {
        struct pros_display_info invalid = i;
        invalid.pitch = 2559u;
        if (display_info_validate(&invalid) != PROS_DRIVER_EIO) return -10;
        invalid = i;
        invalid.framebuffer_size = 1228799u;
        if (display_info_validate(&invalid) != PROS_DRIVER_EIO) return -11;
        invalid = i;
        invalid.format = 99u;
        if (display_info_validate(&invalid) != PROS_DRIVER_EIO) return -12;
        invalid = i;
        invalid.framebuffer = UINT64_MAX - 100u;
        if (display_info_validate(&invalid) != PROS_DRIVER_EIO) return -13;
    }
    if(pros_driver_unbind(dev.id)!=0)return -14;
    if(pros_display_bind(dev.id)!=PROS_DRIVER_ENODEV)return -15;
    if(pros_device_unregister(dev.id)!=0)return -16;
    if(pros_driver_unregister(&drv)!=0)return -17;
    return 0;
}

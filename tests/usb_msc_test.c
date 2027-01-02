#include <stdio.h>
#include "health.h"
#include "usb_msc.h"

/* block.c reports failures to the health log, which is not under test here. */
int pros_health_record(uint32_t severity, uint32_t category,
                       uint32_t source, uint32_t code, uint64_t value)
{
    (void)severity; (void)category; (void)source; (void)code; (void)value;
    return 0;
}

int main(void)
{
    int rc = pros_usb_msc_selftest();
    if (rc != PROS_USB_MSC_OK) {
        fprintf(stderr, "USB MSC Bulk-Only Transport regression failed (rc=%d)\n", rc);
        return 1;
    }
    puts("USB MSC Bulk-Only Transport regression passed");
    return 0;
}

#include "usb_xhci_ring.h"

int main(void)
{
    return pros_xhci_ring_selftest() == PROS_XHCI_RING_OK ? 0 : 1;
}

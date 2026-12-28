#include "netdev.h"
#include "netproto.h"
#include <stdio.h>

int main(void)
{
    if (pros_netdev_selftest() != PROS_NETDEV_OK) {
        fputs("network device foundation test failed\n", stderr);
        return 1;
    }
    if (pros_arp_selftest() != PROS_NETPROTO_OK) {
        fputs("Ethernet/ARP foundation test failed\n", stderr);
        return 1;
    }
    if (pros_ipv4_selftest() != PROS_NETPROTO_OK) {
        fputs("IPv4 header/checksum foundation test failed\n", stderr);
        return 1;
    }
    puts("ProsenjitOS network foundation tests passed");
    return 0;
}

#pragma once

#if defined(QEMU_OPENETH)
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Khởi tạo card mạng ảo QEMU open_eth (0x600CD000) và gắn vào esp_netif/DHCP.
bool qemuOpenEthStart(void);
bool qemuOpenEthConnected(void);

#ifdef __cplusplus
}
#endif
#endif

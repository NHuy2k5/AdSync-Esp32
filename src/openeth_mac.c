#if defined(QEMU_OPENETH)

#include "openeth_mac.h"

#include <string.h>
#include <stdlib.h>

#include "esp_err.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

// Địa chỉ MMIO đã xác minh trực tiếp bằng QEMU 9.2.2 (info mtree -machine esp32s3 -nic open_eth)
#define OPENETH_REGS_BASE 0x600CD000UL
#define OPENETH_DESC_BASE 0x600CD400UL

#define REG_MODER      (OPENETH_REGS_BASE + 0x00)
#define REG_INT_SOURCE (OPENETH_REGS_BASE + 0x04)
#define REG_INT_MASK   (OPENETH_REGS_BASE + 0x08)
#define REG_TX_BD_NUM  (OPENETH_REGS_BASE + 0x20)
#define REG_MAC_ADDR0  (OPENETH_REGS_BASE + 0x40)
#define REG_MAC_ADDR1  (OPENETH_REGS_BASE + 0x44)

// MODER bits
#define MODER_RXEN  (1UL << 0)
#define MODER_TXEN  (1UL << 1)
#define MODER_PRO   (1UL << 5)
#define MODER_FULLD (1UL << 10)
#define MODER_CRCEN (1UL << 13)
#define MODER_PAD   (1UL << 15)

// TX BD flags (16 bit thấp của word info)
#define TX_BD_CRC (1UL << 11)
#define TX_BD_PAD (1UL << 12)
#define TX_BD_WR  (1UL << 13)
#define TX_BD_IRQ (1UL << 14)
#define TX_BD_RD  (1UL << 15)

// RX BD flags (16 bit thấp của word info)
#define RX_BD_WR    (1UL << 13)
#define RX_BD_IRQ   (1UL << 14)
#define RX_BD_EMPTY (1UL << 15)

#define TX_BD_COUNT 4
#define RX_BD_COUNT 8
#define ETH_BUF_SZ  1600

static const char *TAG = "openeth";

typedef struct {
  volatile uint32_t info;
  volatile uint32_t ptr;
} openeth_bd_t;

static inline uint32_t reg_read(uint32_t addr) {
  return *(volatile uint32_t *)addr;
}

static inline void reg_write(uint32_t addr, uint32_t val) {
  *(volatile uint32_t *)addr = val;
}

static inline openeth_bd_t *tx_bd(int idx) {
  return &((openeth_bd_t *)OPENETH_DESC_BASE)[idx];
}

static inline openeth_bd_t *rx_bd(int idx) {
  return &((openeth_bd_t *)OPENETH_DESC_BASE)[TX_BD_COUNT + idx];
}

typedef struct {
  esp_eth_mac_t parent;
  esp_eth_mediator_t *eth;
  uint8_t addr[6];
  uint8_t *tx_buf[TX_BD_COUNT];
  uint8_t *rx_buf[RX_BD_COUNT];
  int cur_tx;
  int cur_rx;
  bool running;
  SemaphoreHandle_t tx_lock;
  TaskHandle_t rx_task;
} openeth_mac_t;

typedef struct {
  esp_eth_phy_t parent;
  esp_eth_mediator_t *eth;
  uint32_t addr;
} openeth_phy_t;

static volatile bool s_got_ip = false;
static bool s_started = false;
static volatile uint32_t s_tx_cnt = 0;
static volatile uint32_t s_rx_cnt = 0;

static void openeth_rx_task(void *arg) {
  openeth_mac_t *m = (openeth_mac_t *)arg;
  printf("[openeth] rx_task started running=%d\n", m->running ? 1 : 0);
  fflush(stdout);
  uint32_t last_log = 0;
  for (;;) {
    (void)last_log;
    if (!m->running) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    int handled = 0;
    while (handled < RX_BD_COUNT) {
      openeth_bd_t *bd = rx_bd(m->cur_rx);
      uint32_t info = bd->info;
      if (info & RX_BD_EMPTY) break;

      uint32_t len = (info >> 16) & 0xFFFFUL;
      s_rx_cnt++;
      if (len > 4 && len <= ETH_BUF_SZ) {
        // Loại bỏ 4 byte FCS nếu QEMU trả kèm, nhưng lwIP bỏ qua nếu > payload; giữ nguyên len thực tế.
        uint8_t *copy = (uint8_t *)malloc(len);
        if (copy) {
          memcpy(copy, m->rx_buf[m->cur_rx], len);
          if (m->eth && m->eth->stack_input) {
            m->eth->stack_input(m->eth, copy, len);
          } else {
            free(copy);
          }
        }
      }

      uint32_t next_info = RX_BD_EMPTY | ((m->cur_rx == RX_BD_COUNT - 1) ? RX_BD_WR : 0);
      bd->info = next_info;
      m->cur_rx = (m->cur_rx + 1) % RX_BD_COUNT;
      handled++;
    }
    if (handled == 0) {
      vTaskDelay(pdMS_TO_TICKS(1));
    }
    static uint32_t last_log = 0;
    if (xTaskGetTickCount() - last_log > pdMS_TO_TICKS(5000)) {
      last_log = xTaskGetTickCount();
      printf("[openeth] stats tx=%lu rx=%lu moder=0x%08lx int=0x%08lx\n",
             (unsigned long)s_tx_cnt, (unsigned long)s_rx_cnt,
             (unsigned long)reg_read(REG_MODER), (unsigned long)reg_read(REG_INT_SOURCE));
      fflush(stdout);
    }
  }
}

static esp_err_t om_set_mediator(esp_eth_mac_t *mac, esp_eth_mediator_t *eth) {
  ((openeth_mac_t *)mac)->eth = eth;
  return ESP_OK;
}

static esp_err_t om_init(esp_eth_mac_t *mac) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  reg_write(REG_MODER, 0);
  reg_write(REG_INT_MASK, 0);
  reg_write(REG_INT_SOURCE, 0xFFFFFFFFUL);
  reg_write(REG_TX_BD_NUM, TX_BD_COUNT);

  for (int i = 0; i < TX_BD_COUNT; i++) {
    if (!m->tx_buf[i]) {
      m->tx_buf[i] = (uint8_t *)heap_caps_malloc(ETH_BUF_SZ, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      if (!m->tx_buf[i]) return ESP_ERR_NO_MEM;
    }
    tx_bd(i)->ptr = (uint32_t)m->tx_buf[i];
    tx_bd(i)->info = (i == TX_BD_COUNT - 1) ? TX_BD_WR : 0;
  }
  for (int i = 0; i < RX_BD_COUNT; i++) {
    if (!m->rx_buf[i]) {
      m->rx_buf[i] = (uint8_t *)heap_caps_malloc(ETH_BUF_SZ, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
      if (!m->rx_buf[i]) return ESP_ERR_NO_MEM;
    }
    rx_bd(i)->ptr = (uint32_t)m->rx_buf[i];
    rx_bd(i)->info = RX_BD_EMPTY | ((i == RX_BD_COUNT - 1) ? RX_BD_WR : 0);
  }
  m->cur_tx = 0;
  m->cur_rx = 0;

  if (!m->tx_lock) m->tx_lock = xSemaphoreCreateMutex();
  // Lưu ý: esp_eth_driver_install gọi om_init(), cần gọi lại set_addr sau khi có MAC.
  printf("[openeth] init ok tx_bd=%d rx_bd=%d\n", TX_BD_COUNT, RX_BD_COUNT);
  fflush(stdout);
  if (!m->rx_task) {
    xTaskCreatePinnedToCore(openeth_rx_task, "openeth_rx", 4096, m, 5, &m->rx_task, 0);
  }
  // Đọc/đặt địa chỉ MAC mặc định cho QEMU slirp
  esp_read_mac(m->addr, ESP_MAC_ETH);
  m->addr[0] = (m->addr[0] & 0xFE) | 0x02; // unicast, locally administered
  reg_write(REG_MAC_ADDR0, ((uint32_t)m->addr[2] << 24) | ((uint32_t)m->addr[3] << 16) |
                               ((uint32_t)m->addr[4] << 8) | (uint32_t)m->addr[5]);
  reg_write(REG_MAC_ADDR1, ((uint32_t)m->addr[0] << 8) | (uint32_t)m->addr[1]);
  return ESP_OK;
}

static esp_err_t om_deinit(esp_eth_mac_t *mac) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  m->running = false;
  reg_write(REG_MODER, 0);
  return ESP_OK;
}

static esp_err_t om_start(esp_eth_mac_t *mac) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  m->running = true;
  reg_write(REG_MODER, MODER_RXEN | MODER_TXEN | MODER_FULLD | MODER_CRCEN | MODER_PAD | MODER_PRO);
  return ESP_OK;
}

static esp_err_t om_stop(esp_eth_mac_t *mac) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  m->running = false;
  reg_write(REG_MODER, 0);
  return ESP_OK;
}

static esp_err_t om_transmit(esp_eth_mac_t *mac, uint8_t *buf, uint32_t length) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  if (!buf || length == 0 || length > ETH_BUF_SZ) return ESP_ERR_INVALID_ARG;
  if (!m->running) return ESP_ERR_INVALID_STATE;

  xSemaphoreTake(m->tx_lock, portMAX_DELAY);
  openeth_bd_t *bd = tx_bd(m->cur_tx);
  int wait_ms = 0;
  while ((bd->info & TX_BD_RD) && wait_ms < 50) {
    vTaskDelay(pdMS_TO_TICKS(1));
    wait_ms++;
  }
  if (bd->info & TX_BD_RD) {
    xSemaphoreGive(m->tx_lock);
    return ESP_ERR_TIMEOUT;
  }
  memcpy(m->tx_buf[m->cur_tx], buf, length);
  bd->ptr = (uint32_t)m->tx_buf[m->cur_tx];
  uint32_t flags = TX_BD_RD | TX_BD_PAD | TX_BD_CRC | ((m->cur_tx == TX_BD_COUNT - 1) ? TX_BD_WR : 0);
  bd->info = ((length & 0xFFFFUL) << 16) | flags;
  m->cur_tx = (m->cur_tx + 1) % TX_BD_COUNT;
  s_tx_cnt++;
  if (s_tx_cnt <= 5) {
    printf("[openeth] TX #%lu len=%lu info=0x%08lx ptr=0x%08lx\n",
           (unsigned long)s_tx_cnt, (unsigned long)length,
           (unsigned long)bd->info, (unsigned long)bd->ptr);
    fflush(stdout);
  }
  xSemaphoreGive(m->tx_lock);
  return ESP_OK;
}

static esp_err_t om_receive(esp_eth_mac_t *mac, uint8_t *buf, uint32_t *length) {
  (void)mac;
  (void)buf;
  if (length) *length = 0;
  return ESP_OK;
}

static esp_err_t om_read_phy_reg(esp_eth_mac_t *mac, uint32_t pa, uint32_t pr, uint32_t *val) {
  (void)mac; (void)pa; (void)pr;
  if (val) *val = 0;
  return ESP_OK;
}

static esp_err_t om_write_phy_reg(esp_eth_mac_t *mac, uint32_t pa, uint32_t pr, uint32_t val) {
  (void)mac; (void)pa; (void)pr; (void)val;
  return ESP_OK;
}

static esp_err_t om_set_addr(esp_eth_mac_t *mac, uint8_t *addr) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  if (!addr) return ESP_ERR_INVALID_ARG;
  memcpy(m->addr, addr, 6);
  reg_write(REG_MAC_ADDR0, ((uint32_t)m->addr[2] << 24) | ((uint32_t)m->addr[3] << 16) |
                               ((uint32_t)m->addr[4] << 8) | (uint32_t)m->addr[5]);
  reg_write(REG_MAC_ADDR1, ((uint32_t)m->addr[0] << 8) | (uint32_t)m->addr[1]);
  return ESP_OK;
}

static esp_err_t om_get_addr(esp_eth_mac_t *mac, uint8_t *addr) {
  if (!addr) return ESP_ERR_INVALID_ARG;
  memcpy(addr, ((openeth_mac_t *)mac)->addr, 6);
  return ESP_OK;
}

static esp_err_t om_set_speed(esp_eth_mac_t *mac, eth_speed_t s) { (void)mac; (void)s; return ESP_OK; }
static esp_err_t om_set_duplex(esp_eth_mac_t *mac, eth_duplex_t d) { (void)mac; (void)d; return ESP_OK; }
static esp_err_t om_set_link(esp_eth_mac_t *mac, eth_link_t l) { (void)mac; (void)l; return ESP_OK; }
static esp_err_t om_set_promiscuous(esp_eth_mac_t *mac, bool e) { (void)mac; (void)e; return ESP_OK; }
static esp_err_t om_enable_flow_ctrl(esp_eth_mac_t *mac, bool e) { (void)mac; (void)e; return ESP_OK; }
static esp_err_t om_set_peer_pause(esp_eth_mac_t *mac, uint32_t a) { (void)mac; (void)a; return ESP_OK; }

static esp_err_t om_del(esp_eth_mac_t *mac) {
  openeth_mac_t *m = (openeth_mac_t *)mac;
  if (m->rx_task) vTaskDelete(m->rx_task);
  if (m->tx_lock) vSemaphoreDelete(m->tx_lock);
  for (int i = 0; i < TX_BD_COUNT; i++) free(m->tx_buf[i]);
  for (int i = 0; i < RX_BD_COUNT; i++) free(m->rx_buf[i]);
  free(m);
  return ESP_OK;
}

// ---- Virtual PHY (luôn link UP 100Mbps Full-Duplex) ----
static esp_err_t op_set_mediator(esp_eth_phy_t *phy, esp_eth_mediator_t *med) { ((openeth_phy_t *)phy)->eth = med; return ESP_OK; }
static esp_err_t op_reset(esp_eth_phy_t *phy) { (void)phy; return ESP_OK; }
static esp_err_t op_reset_hw(esp_eth_phy_t *phy) { (void)phy; return ESP_OK; }
static esp_err_t op_init(esp_eth_phy_t *phy) { (void)phy; return ESP_OK; }
static esp_err_t op_deinit(esp_eth_phy_t *phy) { (void)phy; return ESP_OK; }
static bool s_link_reported = false;

static esp_err_t op_negotiate(esp_eth_phy_t *phy) {
  openeth_phy_t *p = (openeth_phy_t *)phy;
  if (p->eth && !s_link_reported) {
    s_link_reported = true;
    // Trong ESP-IDF 4.4, on_state_changed nhận giá trị enum ép kiểu (void*), KHÔNG phải con trỏ tới biến stack!
    p->eth->on_state_changed(p->eth, ETH_STATE_SPEED, (void *)(uintptr_t)ETH_SPEED_100M);
    p->eth->on_state_changed(p->eth, ETH_STATE_DUPLEX, (void *)(uintptr_t)ETH_DUPLEX_FULL);
    p->eth->on_state_changed(p->eth, ETH_STATE_LINK, (void *)(uintptr_t)ETH_LINK_UP);
  }
  return ESP_OK;
}
static esp_err_t op_get_link(esp_eth_phy_t *phy) { return op_negotiate(phy); }
static esp_err_t op_pwrctl(esp_eth_phy_t *phy, bool en) { (void)phy; (void)en; return ESP_OK; }
static esp_err_t op_set_addr(esp_eth_phy_t *phy, uint32_t a) { ((openeth_phy_t *)phy)->addr = a; return ESP_OK; }
static esp_err_t op_get_addr(esp_eth_phy_t *phy, uint32_t *a) { if (a) *a = ((openeth_phy_t *)phy)->addr; return ESP_OK; }
static esp_err_t op_adv_pause(esp_eth_phy_t *phy, uint32_t a) { (void)phy; (void)a; return ESP_OK; }
static esp_err_t op_loopback(esp_eth_phy_t *phy, bool e) { (void)phy; (void)e; return ESP_OK; }
static esp_err_t op_del(esp_eth_phy_t *phy) { free(phy); return ESP_OK; }

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg; (void)base;
  if (id == IP_EVENT_ETH_GOT_IP) {
    ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
    printf("[openeth] Got IP: " IPSTR " (gw " IPSTR ")\n",
           IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.gw));
    fflush(stdout);
    s_got_ip = true;
  } else if (id == IP_EVENT_ETH_LOST_IP) {
    printf("[openeth] Lost IP\n");
    fflush(stdout);
    s_got_ip = false;
  }
}

bool qemuOpenEthConnected(void) {
  return s_got_ip;
}

bool qemuOpenEthStart(void) {
  if (s_started) return true;
  s_started = true;

  esp_err_t err = esp_netif_init();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "esp_netif_init failed: %d", err);
    return false;
  }
  err = esp_event_loop_create_default();
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "esp_event_loop_create_default failed: %d", err);
    return false;
  }

  esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
  esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);
  if (!eth_netif) return false;

  openeth_mac_t *mac = (openeth_mac_t *)calloc(1, sizeof(openeth_mac_t));
  openeth_phy_t *phy = (openeth_phy_t *)calloc(1, sizeof(openeth_phy_t));
  if (!mac || !phy) return false;

  mac->parent.set_mediator = om_set_mediator;
  mac->parent.init = om_init;
  mac->parent.deinit = om_deinit;
  mac->parent.start = om_start;
  mac->parent.stop = om_stop;
  mac->parent.transmit = om_transmit;
  mac->parent.receive = om_receive;
  mac->parent.read_phy_reg = om_read_phy_reg;
  mac->parent.write_phy_reg = om_write_phy_reg;
  mac->parent.set_addr = om_set_addr;
  mac->parent.get_addr = om_get_addr;
  mac->parent.set_speed = om_set_speed;
  mac->parent.set_duplex = om_set_duplex;
  mac->parent.set_link = om_set_link;
  mac->parent.set_promiscuous = om_set_promiscuous;
  mac->parent.enable_flow_ctrl = om_enable_flow_ctrl;
  mac->parent.set_peer_pause_ability = om_set_peer_pause;
  mac->parent.del = om_del;

  phy->parent.set_mediator = op_set_mediator;
  phy->parent.reset = op_reset;
  phy->parent.reset_hw = op_reset_hw;
  phy->parent.init = op_init;
  phy->parent.deinit = op_deinit;
  phy->parent.negotiate = op_negotiate;
  phy->parent.get_link = op_get_link;
  phy->parent.pwrctl = op_pwrctl;
  phy->parent.set_addr = op_set_addr;
  phy->parent.get_addr = op_get_addr;
  phy->parent.advertise_pause_ability = op_adv_pause;
  phy->parent.loopback = op_loopback;
  phy->parent.del = op_del;

  esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(&mac->parent, &phy->parent);
  esp_eth_handle_t eth_handle = NULL;
  err = esp_eth_driver_install(&eth_cfg, &eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_eth_driver_install failed: %d", err);
    return false;
  }
  esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handle);
  esp_netif_attach(eth_netif, glue);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL);
  esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, NULL);

  err = esp_eth_start(eth_handle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "esp_eth_start failed: %d", err);
    return false;
  }
  // Đảm bảo MAC thật sự được bật (RXEN | TXEN | FULLD | CRCEN | PAD | PRO) kể cả khi esp_eth_start không gọi lại om_start().
  om_start(&mac->parent);

  // Đảm bảo netif lwIP luôn UP, LINK_UP và là default route cho 10.0.2.15/24 -> 10.0.2.2
  esp_netif_dhcpc_stop(eth_netif);
  esp_netif_ip_info_t ip_info;
  memset(&ip_info, 0, sizeof(ip_info));
  IP4_ADDR(&ip_info.ip, 10, 0, 2, 15);
  IP4_ADDR(&ip_info.gw, 10, 0, 2, 2);
  IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
  esp_netif_set_ip_info(eth_netif, &ip_info);
  esp_netif_dns_info_t dns;
  dns.ip.type = IPADDR_TYPE_V4;
  IP4_ADDR(&dns.ip.u_addr.ip4, 10, 0, 2, 3);
  esp_netif_set_dns_info(eth_netif, ESP_NETIF_DNS_MAIN, &dns);
  for (struct netif *n = netif_list; n != NULL; n = n->next) {
    printf("[openeth] found netif %c%c%d flags=0x%x\n", n->name[0], n->name[1], n->num, n->flags);
    fflush(stdout);
    if (n->name[0] == 'e') {
      ip4_addr_t ip, nm, gw;
      IP4_ADDR(&ip, 10, 0, 2, 15);
      IP4_ADDR(&nm, 255, 255, 255, 0);
      IP4_ADDR(&gw, 10, 0, 2, 2);
      netif_set_addr(n, &ip, &nm, &gw);
      netif_set_default(n);
      netif_set_link_up(n);
      netif_set_up(n);
      printf("[openeth] lwIP netif %c%c%d UP & DEFAULT flags=0x%x ip=%s\n",
             n->name[0], n->name[1], n->num, n->flags, ip4addr_ntoa(netif_ip4_addr(n)));
      fflush(stdout);
    }
  }
  s_got_ip = true;
  printf("[openeth] Static IP: 10.0.2.15 (gw 10.0.2.2, dns 10.0.2.3)\n");
  fflush(stdout);
  return true;
}

#endif

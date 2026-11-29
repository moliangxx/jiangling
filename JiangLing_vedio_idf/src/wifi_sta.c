#include "wifi_sta.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "app_state.h"
#include "board_pins.h"

static const char *TAG = "[WIFI]";

#define DISCOVERY_PORT 8083
#define DISCOVERY_PACKET_LEN 19
#define DISCOVERY_PERIOD_MS 2000
#define DISCOVERY_BURST_INTERVAL_MS 200
#define DISCOVERY_BURST_FRAMES 3
#define WIFI_RETRY_FAST_MS 20000
#define WIFI_RETRY_SLOW_MS 30000

static esp_netif_t *s_netif = NULL;
static char s_ssid[33] = WIFI_SSID;
static char s_pass[65] = WIFI_PASSWORD;
static volatile bool s_connected = false;
static uint8_t s_failures = 0;
static uint32_t s_last_try_ms = 0;

// ==================== 现场诊断状态（只观测，不影响连接策略/超时） ====================
static bool s_scan_report_done = false;    // 开机只扫一次
static bool s_connect_after_scan = false;  // 扫完再连（仅在开机首连时置位）
static uint8_t s_last_reason = 0;          // 最近一次底层断连 reason
static int8_t s_last_disc_rssi = 0;        // 断连瞬间的 RSSI（未连接时 WiFi.RSSI 取不到）
static bool s_has_last_disc = false;
// 上次扫描里目标 SSID 的信息（断连快照直接引用，不再阻塞扫描）
static bool s_target_seen = false;
static uint8_t s_target_channel = 0;
static int8_t s_target_rssi = 0;
static uint8_t s_target_bssid[6] = {0};
static wifi_auth_mode_t s_target_auth = WIFI_AUTH_OPEN;

static int s_sock = -1;
static uint8_t s_disc_seq = 0;
static uint8_t s_burst_left = 0;
static uint32_t s_disc_next_ms = 0;

// ==================== 凭据 ====================

// 2026-11-26 起 WiFi 凭据只认编译期常量（WIFI_SSID / WIFI_PASSWORD，见 board_pins.h），
// 启动不再从 NVS 读取，也不再把凭据写回 NVS；0xF0 下发的凭据只改本次运行的 RAM，
// 与主板 0xC5「只存 RAM、断电即忘」口径一致。

static void apply_sta_config(void) {
    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid, s_ssid, sizeof(cfg.sta.ssid) - 1);
    strncpy((char *)cfg.sta.password, s_pass, sizeof(cfg.sta.password) - 1);
    // 手机热点/路由器可能是开放或 WPA 混合，交给底层按实际 AP 协商
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
}

// ==================== 事件 ====================

// ---- 诊断：reason / 加密方式翻人话（只打印，不参与决策） ----

static const char *reason_text(uint8_t r) {
    switch (r) {
        case 1: return "UNSPECIFIED(未指定)";
        case 2: return "AUTH_EXPIRE(认证过期，常见于AP重启或密码被改)";
        case 3: return "AUTH_LEAVE(本机主动退出认证)";
        case 4: return "ASSOC_EXPIRE(关联过期)";
        case 5: return "ASSOC_TOOMANY(AP关联数已满)";
        case 6: return "NOT_AUTHED(收到未认证帧)";
        case 7: return "NOT_ASSOCED(收到未关联帧)";
        case 8: return "ASSOC_LEAVE(本机主动退出关联)";
        case 9: return "ASSOC_NOT_AUTHED(关联但未认证)";
        case 10: return "DISASSOC_PWRCAP_BAD(省电能力不匹配)";
        case 11: return "DISASSOC_SUPCHAN_BAD(信道能力不匹配)";
        case 13: return "IE_INVALID(管理帧信息元素非法)";
        case 14: return "MIC_FAILURE(MIC校验失败，密码/加密方式不一致)";
        case 15: return "4WAY_HANDSHAKE_TIMEOUT(四次握手超时：密码错/加密不匹配/信号差)";
        case 16: return "GROUP_KEY_UPDATE_TIMEOUT(组密钥更新超时)";
        case 17: return "IE_IN_4WAY_DIFFERS(四次握手中的IE不一致)";
        case 18: return "GROUP_CIPHER_INVALID(组加密算法非法)";
        case 19: return "PAIRWISE_CIPHER_INVALID(单播加密算法非法)";
        case 20: return "AKMP_INVALID(密钥管理算法非法)";
        case 21: return "UNSUPP_RSN_IE_VERSION(不支持RSN版本)";
        case 22: return "INVALID_RSN_IE_CAP(RSN能力非法)";
        case 23: return "802_1X_AUTH_FAILED(802.1X认证失败，企业级WiFi)";
        case 24: return "CIPHER_SUITE_REJECTED(加密套件被AP拒绝)";
        case 200: return "BEACON_TIMEOUT(收不到信标：信号差/离得远/AP休眠)";
        case 201: return "NO_AP_FOUND(扫描不到该AP：频段/信道/SSID名/隐藏)";
        case 202: return "AUTH_FAIL(认证失败：密码错或加密方式不兼容)";
        case 203: return "ASSOC_FAIL(关联被AP拒绝)";
        case 204: return "HANDSHAKE_TIMEOUT(握手超时：密码错或AP侧超时)";
        case 205: return "CONNECTION_FAIL(连接失败)";
        case 210: return "NO_AP_FOUND_W_COMPATIBLE_SECURITY(只有加密不兼容的同名AP)";
        case 211: return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD(AP加密低于本机最低等级)";
        case 212: return "NO_AP_FOUND_IN_RSSI_THRESHOLD(AP信号低于本机门限)";
        default: return "UNKNOWN(未收录的reason码)";
    }
}

static const char *auth_text(wifi_auth_mode_t m) {
    switch (m) {
        case WIFI_AUTH_OPEN: return "OPEN(开放)";
        case WIFI_AUTH_WEP: return "WEP";
        case WIFI_AUTH_WPA_PSK: return "WPA_PSK";
        case WIFI_AUTH_WPA2_PSK: return "WPA2_PSK";
        case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2_PSK";
        case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2_ENTERPRISE(企业级)";
        case WIFI_AUTH_WPA3_PSK: return "WPA3_PSK(仅WPA3)";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3_PSK(混合)";
        case WIFI_AUTH_WAPI_PSK: return "WAPI_PSK";
        default: return "AUTH_UNKNOWN";
    }
}

// 扫描结果：打印前 12 个热点，并缓存目标 SSID 的 BSSID/信道/RSSI/加密。
// 只在 SCAN_DONE 里调用一次（该 API 会释放驱动内部结果）。
static void scan_report(void) {
    uint16_t count = 0;
    if (esp_wifi_scan_get_ap_num(&count) != ESP_OK) {
        ESP_LOGW(TAG, "[DIAG] scan: get_ap_num failed");
        return;
    }
    uint16_t shown = count > 12 ? 12 : count;
    ESP_LOGI(TAG, "[DIAG] scan: %u AP(s), show %u", (unsigned)count, (unsigned)shown);

    wifi_ap_record_t *recs =
        (wifi_ap_record_t *)calloc(shown ? shown : 1, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        ESP_LOGW(TAG, "[DIAG] scan: no memory for %u records", (unsigned)shown);
        return;
    }
    uint16_t n = shown;
    if (esp_wifi_scan_get_ap_records(&n, recs) != ESP_OK) {
        ESP_LOGW(TAG, "[DIAG] scan: get_ap_records failed");
        free(recs);
        return;
    }

    bool found = false;
    for (uint16_t i = 0; i < n; ++i) {
        const bool is_target = (strncmp((const char *)recs[i].ssid, s_ssid, 32) == 0);
        ESP_LOGI(TAG,
                 "[DIAG]   #%u ssid=\"%s\"%s ch=%u rssi=%d auth=%s "
                 "bssid=%02X:%02X:%02X:%02X:%02X:%02X",
                 (unsigned)i, (const char *)recs[i].ssid, is_target ? " (target)" : "",
                 (unsigned)recs[i].primary, (int)recs[i].rssi, auth_text(recs[i].authmode),
                 recs[i].bssid[0], recs[i].bssid[1], recs[i].bssid[2], recs[i].bssid[3],
                 recs[i].bssid[4], recs[i].bssid[5]);
        if (is_target) {
            found = true;
            s_target_seen = true;
            s_target_channel = recs[i].primary;
            s_target_rssi = (int8_t)recs[i].rssi;
            s_target_auth = recs[i].authmode;
            memcpy(s_target_bssid, recs[i].bssid, sizeof(s_target_bssid));
        }
    }
    free(recs);

    if (!found) {
        s_target_seen = false;
        ESP_LOGW(TAG,
                 "[DIAG]   target \"%s\" NOT found in 2.4 GHz scan "
                 "(band / channel 12-13 / SSID case / hidden)",
                 s_ssid);
    }
}

// 状态快照：连接态、重试次数、最近一次 reason、RSSI、上次扫描里目标 AP 的信息。
static void print_snapshot(const char *phase) {
    wifi_ap_record_t ap;
    const bool live = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    int rssi = live ? (int)ap.rssi : (int)(s_has_last_disc ? s_last_disc_rssi : 0);
    ESP_LOGI(TAG,
             "[DIAG] %s: connected=%d stage=%u retry=%u reason=%u(%s) rssi=%d",
             phase, (int)s_connected, (unsigned)g_app.stage, (unsigned)s_failures,
             (unsigned)s_last_reason, reason_text(s_last_reason), rssi);
    if (s_target_seen) {
        ESP_LOGI(TAG,
                 "[DIAG]   target \"%s\" in last scan: ch=%u auth=%s rssi=%d "
                 "bssid=%02X:%02X:%02X:%02X:%02X:%02X",
                 s_ssid, (unsigned)s_target_channel, auth_text(s_target_auth),
                 (int)s_target_rssi, s_target_bssid[0], s_target_bssid[1], s_target_bssid[2],
                 s_target_bssid[3], s_target_bssid[4], s_target_bssid[5]);
    } else {
        ESP_LOGW(TAG, "[DIAG]   target \"%s\" not seen in last scan (or scan not run)",
                 s_ssid);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_scan_report_done) {
            // 开机首连前先扫一次：不阻塞事件任务，扫完在 SCAN_DONE 里再连。
            s_scan_report_done = true;
            s_connect_after_scan = true;
            wifi_scan_config_t sc = {0};
            sc.show_hidden = true;
            const esp_err_t err = esp_wifi_scan_start(&sc, false);
            if (err != ESP_OK) {
                s_connect_after_scan = false;
                ESP_LOGW(TAG, "[DIAG] boot scan start failed (%s), connect directly",
                         esp_err_to_name(err));
                esp_wifi_connect();
            }
        } else {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        const wifi_event_sta_scan_done_t *sd = (const wifi_event_sta_scan_done_t *)data;
        if (sd != NULL && sd->status != 0) {
            ESP_LOGW(TAG, "[DIAG] scan aborted, status=%u", (unsigned)sd->status);
        }
        scan_report();
        if (s_connect_after_scan) {
            s_connect_after_scan = false;
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev =
            (const wifi_event_sta_disconnected_t *)data;
        if (ev != NULL) {
            s_last_reason = ev->reason;
            s_last_disc_rssi = ev->rssi;
            s_has_last_disc = true;
        }
        if (s_connected) {
            ESP_LOGW(TAG, "disconnected, will retry");
        } else {
            ESP_LOGW(TAG, "connect attempt failed");
        }
        if (ev != NULL) {
            char ssid[33];
            memcpy(ssid, ev->ssid, 32);
            ssid[32] = '\0';
            ESP_LOGW(TAG,
                     "[DIAG] disconnect: reason=%u(%s) rssi=%d ssid=\"%s\" "
                     "bssid=%02X:%02X:%02X:%02X:%02X:%02X",
                     (unsigned)ev->reason, reason_text(ev->reason), (int)ev->rssi, ssid,
                     ev->bssid[0], ev->bssid[1], ev->bssid[2], ev->bssid[3], ev->bssid[4],
                     ev->bssid[5]);
        }
        s_connected = false;
        print_snapshot("disconnect");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        const uint32_t addr = ev->ip_info.ip.addr;  // 网络序；小端机器低位字节即第一段
        g_app.ip[0] = (uint8_t)(addr & 0xFF);
        g_app.ip[1] = (uint8_t)((addr >> 8) & 0xFF);
        g_app.ip[2] = (uint8_t)((addr >> 16) & 0xFF);
        g_app.ip[3] = (uint8_t)((addr >> 24) & 0xFF);
        s_connected = true;
        s_failures = 0;
        ESP_LOGI(TAG, "connected: %u.%u.%u.%u", g_app.ip[0], g_app.ip[1], g_app.ip[2], g_app.ip[3]);
    }
}

void wifi_boot(void) {
    esp_netif_init();
    esp_event_loop_create_default();
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    // 凭据固定来自编译期常量（board_pins.h），启动不读 NVS。
    ESP_LOGI(TAG, "[DIAG] credentials: ssid=\"%s\" pass_len=%u (compile-time constant)",
             s_ssid, (unsigned)strlen(s_pass));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    apply_sta_config();
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());

    g_app.stage = 1;
    s_last_try_ms = jl_millis();
}

bool wifi_update(uint32_t now_ms) {
    if (s_connected) {
        if (g_app.stage != 3) {
            g_app.stage = 3;
            s_failures = 0;
            return true;  // 端点变了，需要补一帧 0xF4 + 发现突发
        }
        return false;
    }

    if (g_app.stage == 3) {
        // 掉线：退回连网中，端点随之失效
        g_app.stage = 1;
        g_app.ip[0] = g_app.ip[1] = g_app.ip[2] = g_app.ip[3] = 0;
        s_last_try_ms = now_ms;
        return true;
    }

    if (g_app.stage == 0) {
        g_app.stage = 1;
        s_last_try_ms = now_ms;
    }

    const uint32_t interval = (s_failures < 3) ? WIFI_RETRY_FAST_MS : WIFI_RETRY_SLOW_MS;
    if ((uint32_t)(now_ms - s_last_try_ms) >= interval) {
        s_last_try_ms = now_ms;
        if (s_failures < 0xFF) {
            ++s_failures;
        }
        // 永不放弃：前 3 次 20 s，之后 30 s 一直重试（总览 §3.6.3.1 自愈口径）
        ESP_LOGI(TAG, "retry %u (ssid=%s)", (unsigned)s_failures, s_ssid);
        print_snapshot("retry");
        esp_wifi_disconnect();
        esp_wifi_connect();
    }
    return false;
}

bool wifi_get_ip(uint8_t out[4]) {
    if (out == NULL || g_app.stage != 3) {
        return false;
    }
    memcpy(out, (const void *)g_app.ip, 4);
    return true;
}

int8_t wifi_rssi(void) {
    wifi_ap_record_t ap;
    if (g_app.stage != 3 || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return (int8_t)0x7F;
    }
    return (int8_t)ap.rssi;
}

void wifi_apply_credentials(const char *ssid, uint8_t ssid_len, const char *pass, uint8_t pass_len) {
    if (ssid == NULL || ssid_len == 0 || ssid_len > 32) {
        return;
    }
    memset(s_ssid, 0, sizeof(s_ssid));
    memcpy(s_ssid, ssid, ssid_len);
    memset(s_pass, 0, sizeof(s_pass));
    if (pass != NULL && pass_len > 0) {
        const uint8_t n = pass_len > (sizeof(s_pass) - 1) ? (uint8_t)(sizeof(s_pass) - 1) : pass_len;
        memcpy(s_pass, pass, n);
    }
    ESP_LOGI(TAG, "new credentials, ssid=%s", s_ssid);
    // 只改 RAM：不写 NVS，重启回到 board_pins.h 的常量。
    s_failures = 0;
    s_connected = false;
    g_app.stage = 1;
    s_last_try_ms = jl_millis();
    esp_wifi_disconnect();
    apply_sta_config();
    esp_wifi_connect();
}

// ==================== UDP 8083 发现 ====================

void discovery_start(void) {
    if (s_sock >= 0) {
        return;
    }
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "discovery socket failed");
        return;
    }
    int broadcast = 1;
    setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
}

void discovery_burst(void) {
    s_burst_left = DISCOVERY_BURST_FRAMES;
    s_disc_next_ms = 0;  // 下一 tick 立即发
}

static void send_packet(uint32_t addr_be, const uint8_t *packet) {
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(DISCOVERY_PORT);
    dst.sin_addr.s_addr = addr_be;
    sendto(s_sock, packet, DISCOVERY_PACKET_LEN, 0, (struct sockaddr *)&dst, sizeof(dst));
}

void discovery_tick(uint32_t now_ms) {
    if (s_sock < 0 || g_app.stage != 3) {
        return;
    }
    if ((int32_t)(now_ms - s_disc_next_ms) < 0) {
        return;
    }

    // 19 B 定长报文：magic "JLV" | ver | flags | port u16be | ipv4 | mac | seq | crc8
    uint8_t packet[DISCOVERY_PACKET_LEN] = {0};
    packet[0] = 'J';
    packet[1] = 'L';
    packet[2] = 'V';
    packet[3] = 1;  // version
    uint8_t flags = 0;
    if (g_app.camera_ready) {
        flags |= 1 << 0;
    }
    if (g_app.http_ready) {
        flags |= 1 << 1;
    }
    packet[4] = flags;
    packet[5] = (uint8_t)(VIDEO_PORT >> 8);
    packet[6] = (uint8_t)(VIDEO_PORT & 0xFF);
    for (uint8_t i = 0; i < 4; ++i) {
        packet[7 + i] = g_app.ip[i];
    }
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    memcpy(packet + 11, mac, sizeof(mac));
    packet[17] = s_disc_seq++;
    packet[18] = jl_crc8(packet, DISCOVERY_PACKET_LEN - 1);  // 覆盖 0..17

    // 受限广播 + 子网广播各一份：手机热点上单发 255.255.255.255 有时到不了 App
    send_packet(INADDR_BROADCAST, packet);
    esp_netif_ip_info_t info;
    if (esp_netif_get_ip_info(s_netif, &info) == ESP_OK) {
        const uint32_t subnet = (info.ip.addr & info.netmask.addr) | (~info.netmask.addr);
        if (subnet != INADDR_BROADCAST && subnet != info.ip.addr) {
            send_packet(subnet, packet);
        }
    }

    ESP_LOGI(TAG,
             "[DISC] %u.%u.%u.%u:%u mac=%02X:%02X:%02X:%02X:%02X:%02X seq=%u", g_app.ip[0],
             g_app.ip[1], g_app.ip[2], g_app.ip[3], (unsigned)VIDEO_PORT, mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5], (unsigned)packet[17]);

    if (s_burst_left > 0) {
        --s_burst_left;
        s_disc_next_ms = now_ms + DISCOVERY_BURST_INTERVAL_MS;
    } else {
        s_disc_next_ms = now_ms + DISCOVERY_PERIOD_MS;
    }
}

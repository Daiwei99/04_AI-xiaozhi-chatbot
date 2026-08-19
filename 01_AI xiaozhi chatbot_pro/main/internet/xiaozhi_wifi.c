#include "internet/xiaozhi_wifi.h"
#include "display/xiaozhi_display.h"
#include "display/xiaozhi_lvgl_pro.h"
#include "esp_sntp.h"
#include <stdlib.h>
#include <time.h>

#define TAG "xiaozhi_wifi"

static EventGroupHandle_t s_wifi_event_group;
static bool s_time_sync_started;

static void start_time_sync(void)
{
    if (s_time_sync_started) {
        return;
    }
    setenv("TZ", "CST-8", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_init();
    s_time_sync_started = true;
}

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_PROV_DEINIT_BIT BIT1

#define PROV_QR_VERSION "v1"
#define QRCODE_BASE_URL "https://espressif.github.io/esp-jumpstart/qrcode.html"

void xiaozhi_wifi_nvs_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

static void get_device_service_name(char *service_name, size_t max)
{
    uint8_t eth_mac[6];
    const char *ssid_prefix = "PROV_";
    esp_wifi_get_mac(WIFI_IF_STA, eth_mac);
    snprintf(service_name, max, "%s%02X%02X%02X",
             ssid_prefix, eth_mac[3], eth_mac[4], eth_mac[5]);
}

static void wifi_prov_show_qr(const char *name, const char *username, const char *pop, const char *transport)
{
    if (!name || !transport)
    {
        ESP_LOGW(TAG, "Cannot generate QR code payload. Data missing.");
        return;
    }
    char payload[150] = {0};
    if (pop)
    {
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\""
                                           ",\"pop\":\"%s\",\"transport\":\"%s\"}",
                 PROV_QR_VERSION, name, pop, transport);
    }
    else
    {
        snprintf(payload, sizeof(payload), "{\"ver\":\"%s\",\"name\":\"%s\""
                                           ",\"transport\":\"%s\"}",
                 PROV_QR_VERSION, name, transport);
    }
    ESP_LOGI(TAG, "Scan this QR code from the provisioning application for Provisioning.");
    // esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
    // esp_qrcode_generate(&cfg, payload);
    xiaozhi_display_tip("请扫描二维码配网");
    xiaozhi_display_show_qrcode(payload, strlen(payload));
    ESP_LOGI(TAG, "If QR code is not visible, copy paste the below URL in a browser.\n%s?data=%s", QRCODE_BASE_URL, payload);
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT)
    {
        if (event_id == WIFI_EVENT_STA_START)
        {
            // 如果能够成功进入Station模式
            ESP_LOGI(TAG, "wifi已经进入station模式 正在尝试发起连接");
            esp_wifi_connect();
        }

        if (event_id == WIFI_EVENT_STA_DISCONNECTED)
        {
            ESP_LOGW(TAG, "wifi断了 再次尝试发起连接...");
            esp_wifi_connect();
        }
    }

    if (event_base == IP_EVENT)
    {
        if (event_id == IP_EVENT_STA_GOT_IP)
        {
            ESP_LOGI(TAG, "哇，连上了！");
            // 下面这两行是抄的例程 看上去可以打印IP地址
            ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
            ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));
            start_time_sync();
            xiaozhi_lvgl_pro_toast("Wi-Fi connected");
            xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
        }
    }

    if (event_base == WIFI_PROV_EVENT)
    {
        switch (event_id)
        {
        case WIFI_PROV_START: // 配网开始事件 啥也不干 只打日志
            ESP_LOGI(TAG, "Provisioning started");
            break;
        case WIFI_PROV_CRED_RECV:
        { // 配网收到了wifi名和密码 但是 啥也不干 只打日志
            wifi_sta_config_t *wifi_sta_cfg = (wifi_sta_config_t *)event_data;
            ESP_LOGI(TAG, "Received Wi-Fi credentials"
                          "\n\tSSID     : %s\n\tPassword : %s",
                     (const char *)wifi_sta_cfg->ssid,
                     (const char *)wifi_sta_cfg->password);
            break;
        }
        case WIFI_PROV_CRED_FAIL:
        { // 如果失败才会走这个逻辑 打印一下失败的原因 然后把配网管理器的状态重置
            wifi_prov_sta_fail_reason_t *reason = (wifi_prov_sta_fail_reason_t *)event_data;
            ESP_LOGE(TAG, "Provisioning failed!\n\tReason : %s"
                          "\n\tPlease reset to factory and retry provisioning",
                     (*reason == WIFI_PROV_STA_AUTH_ERROR) ? "Wi-Fi station authentication failed" : "Wi-Fi access-point not found");
            // 如果配网失败了 就把配网管理器复位一下
            wifi_prov_mgr_reset_sm_state_on_failure();
            break;
        }
        case WIFI_PROV_CRED_SUCCESS: // 配网成功了 wifi名和密码是对的
            ESP_LOGI(TAG, "Provisioning successful");
            break;
        case WIFI_PROV_END: // 配网结束了 杀死配网的任务 释放内存和资源
            /* De-initialize manager once provisioning is finished */
            wifi_prov_mgr_deinit();
            break;
        case WIFI_PROV_DEINIT:
            // FREE_BTDM 在 manager deinit 过程中释放蓝牙内存。必须等到这里，
            // 后续 I2S DMA 才有足够的内部 DMA RAM。
            ESP_LOGI(TAG, "配网管理器和 BTDM 内存已释放");
            xEventGroupSetBits(s_wifi_event_group, WIFI_PROV_DEINIT_BIT);
            break;
        default:
            break;
        }
    }

    if (event_base == PROTOCOMM_TRANSPORT_BLE_EVENT)
    {
        switch (event_id)
        {
        case PROTOCOMM_TRANSPORT_BLE_CONNECTED:
            ESP_LOGI(TAG, "BLE transport: Connected!");
            break;
        case PROTOCOMM_TRANSPORT_BLE_DISCONNECTED:
            ESP_LOGI(TAG, "BLE transport: Disconnected!");
            break;
        default:
            break;
        }
    }

    if (event_base == PROTOCOMM_SECURITY_SESSION_EVENT)
    {
        switch (event_id)
        {
        case PROTOCOMM_SECURITY_SESSION_SETUP_OK:
            ESP_LOGI(TAG, "Secured session established!");
            break;
        case PROTOCOMM_SECURITY_SESSION_INVALID_SECURITY_PARAMS:
            ESP_LOGE(TAG, "Received invalid security parameters for establishing secure session!");
            break;
        case PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH:
            ESP_LOGE(TAG, "Received incorrect username and/or PoP for establishing secure session!");
            break;
        default:
            break;
        }
    }
}

void xiaozhi_wifi_init(void)
{
    xiaozhi_wifi_nvs_init();
    ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
    s_wifi_event_group = xEventGroupCreate();

    // 创建网络任务
    ESP_ERROR_CHECK(esp_netif_init());
    // 创建默认的事件循环任务
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    // 创建一个wifi任务
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // 给事件循环注册回调函数
    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_event_handler_instance_t instance_security_session;
    esp_event_handler_instance_t instance_ble_transport;
    esp_event_handler_instance_t instance_wifi_prov;

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &event_handler,
                                                        NULL,
                                                        &instance_got_ip));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_wifi_prov));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_ble_transport));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_security_session));

    // 配网管理器的配置

    wifi_prov_mgr_config_t config = {
        // IDF 5.3.4 的 wifi_prov_mgr_config_t 只有 scheme / scheme_event_handler
        // / app_event_handler 三个成员，没有 wifi_prov_conn_cfg（那是更高版本才加的），
        // 原来的 .wifi_conn_attempts = 5 在这里编译不过，已删除
        .scheme = wifi_prov_scheme_ble,

        .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM};
    // 初始化配网管理器
    ESP_ERROR_CHECK(wifi_prov_mgr_init(config));

    // 布尔值 用来判断有没有配过网
    bool provisioned = false;

    // 执行是否配过网的检查
    ESP_ERROR_CHECK(wifi_prov_mgr_is_provisioned(&provisioned));

    if (!provisioned)
    {
        // 如果没有配过网
        // 1. 打印日志 说开始配网
        ESP_LOGI(TAG, "Starting provisioning");
        // 2. 定义一个设备名称 蓝牙搜索的时候会显示这个设备名
        char service_name[12];
        get_device_service_name(service_name, sizeof(service_name));

        // 3. 启动安全会话版本1
        wifi_prov_security_t security = WIFI_PROV_SECURITY_1;
        // 4. 定义一个用以对称加密的pop值
        const char *pop = "abcd1234";
        // 5. 把pop放到安全配置中
        wifi_prov_security1_params_t *sec_params = pop;
        //
        const char *username = NULL;
        // 7. 给蓝牙的数据字段定义一个uuid，这个uuid不能随便改的
        //    因为esp的配网软件会直接从这个uuid下查数据
        uint8_t custom_service_uuid[] = {
            /* LSB <---------------------------------------
             * ---------------------------------------> MSB */
            0xb4,
            0xdf,
            0x5a,
            0x1c,
            0x3f,
            0x6b,
            0xf4,
            0xbf,
            0xea,
            0x4a,
            0x82,
            0x03,
            0x04,
            0x90,
            0x1a,
            0x02,
        };
        // 8. 把刚才的uuid直接设置进去
        wifi_prov_scheme_ble_set_service_uuid(custom_service_uuid);
        // 9. 开启配网服务
        ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(security, (const void *)sec_params, service_name, NULL));
        wifi_prov_show_qr(service_name, username, pop, "ble");
    }
    else
    {
        // 如果配过网
        ESP_LOGI(TAG, "Already provisioned, starting Wi-Fi STA");
        // 屏上说清楚为什么没有二维码，否则只能靠串口才知道是走了这条分支
        xiaozhi_display_tip("已配网 长按SW3可清除");
        // 反初始化配网管理器
        wifi_prov_mgr_deinit();
        // 启动wifi 进入sta模式
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_start();
    }

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    ESP_LOGI(TAG, "主程序 正在等待wifi连接");

    xEventGroupWaitBits(s_wifi_event_group,
                        WIFI_CONNECTED_BIT,
                        pdFALSE,
                        pdFALSE,
                        portMAX_DELAY);

    if (!provisioned)
    {
        ESP_LOGI(TAG, "等待 BLE 配网资源完全释放...");
        xEventGroupWaitBits(s_wifi_event_group,
                            WIFI_PROV_DEINIT_BIT,
                            pdFALSE,
                            pdFALSE,
                            portMAX_DELAY);
    }

    ESP_LOGI(TAG, "整个wifi初始化流程 彻底结束了！而且已经有网络了！");
}

void xiaozhi_wifi_reset(void)
{
    // wifi_prov_mgr_is_provisioned() 判断的就是 esp_wifi_get_config(WIFI_IF_STA) 里 ssid 的长度
    //（IDF manager.c:1217-1223），所以把 NVS 里的 sta 配置清掉就够了，
    // 重启后 provisioned 会变成 false，于是重新走"显示二维码配网"那条分支
    esp_err_t err = esp_wifi_restore();
    if (err != ESP_OK)
    {
        // esp_wifi_init() 还没执行时会返回 ESP_ERR_WIFI_NOT_INIT，此时一个字节都没清掉。
        // 不打日志的话，现象就是"长按了但毫无反应"，很难查
        ESP_LOGE(TAG, "清除配网信息失败: %s，本次长按没有清掉任何东西", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "配网信息已清除，即将重启");
    // 重启esp32单片机
    esp_restart();
}

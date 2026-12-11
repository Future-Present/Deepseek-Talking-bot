#include "esp_Wifi.h"
#include "esp_log.h"
#include "nvs_flash.h"

// 请填写自己的热点/WIFI 账户名和密码，要求全英文
#define STA_SSID "xxx"
#define STA_PASSWORD "xxxxxx"
#define AP_SSID "esp_xxx"
#define AP_PASSWORD "xxxxxx"

bool WIFI_STA_IsConnected = false; // STA 是否连接成功的标志位

/* STA 事件函数原型： event_base 事件组 event_id 事件编号 event_data 所有相关数据。可以绑定多个事件为同一个回调函数。*/
// STA-11. 接收到事件 WIFI_EVENT_STA_START 后进行 WIFI 连接。成功将接收 WIFI_EVENT_STA_CONNECTED 失败则接收 WIFI_EVENT_STA_DISCONNECTED
void WIFI_STAStart_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    ESP_LOGI("WIFI", "STA Start Connecting");
    esp_wifi_connect();
}

// STA-12. 接收到事件 WIFI_EVENT_STA_CONNECTED
void WIFI_STAConnected_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    ESP_LOGI("WIFI", "STA Connect Succeeded");
    WIFI_STA_IsConnected = true;
}

// STA-13. 接收到事件 WIFI_EVENT_STA_DISCONNECTED 此事件可能由 esp_wifi_connect 引发也可能由 esp_wifi_disconnect 引发
void WIFI_STADisconnected_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    /* 此事件的 event_data 类型为 wifi_event_sta_disconnected_t */
    wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
    /* 
        打印原因码，例如 15 表示四次握手超时，201 表示没找到 AP，3 表示被 AP 踢掉
        原因码的定义在 components/esp_wifi/include/esp_wifi_types_generic.h
    */
    ESP_LOGW("WIFI", "STA Disconnected, reason = %d", disc->reason);

    esp_wifi_connect(); // 重新连接
}

// STA-14. 连接成功后，等待接收到此事件 IP_EVENT_STA_GOT_IP
void WIFI_STAGotIP_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    // 获取 IP 地址，通过事件回调函数的 event_data 传入
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
    esp_netif_ip_info_t ip_info;
    esp_netif_get_ip_info(event->esp_netif, &ip_info);
    // 使用 IP2STR 将 esp_ip4_addr_t 类型中的IP地址成员（u32）转为 4 个 u16 整型，即 192.168.1.1 的形式
    ESP_LOGI("WIFI", "STA Get IP " IPSTR, IP2STR(&ip_info.ip));
}

/* 初始化 NVS 分区。
   WiFi 驱动在 esp_wifi_init 内部必须打开命名空间 "nvs.net80211"，
   读取和保存 sta.ssid、ap.ssid、opmode、country 等配置项，
   所以 nvs_flash_init 必须在 esp_wifi_init 之前执行。
   重复调用本函数不会出错：分区已经初始化时 nvs_flash_init 直接返回 ESP_OK。 */
static esp_err_t WIFI_NVS_Init(void)
{
    /* 按默认分区名 "nvs" 初始化 NVS，返回 ESP_OK 表示成功 */
    esp_err_t ret = nvs_flash_init();

    /* 分区里没有空页（通常由换过分区表、或者反复写满引起），
       或者分区里的数据格式比当前 IDF 版本新，这两种情况都要擦除后重建 */
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* 擦除整个 nvs 分区，原有的键值全部丢失，这是恢复 NVS 可用的标准处理 */
        ESP_ERROR_CHECK(nvs_flash_erase());
        /* 擦除之后重新初始化一次 */
        ret = nvs_flash_init();
    }

    /* 把最终结果交给调用者检查 */
    return ret;
}

void WIFI_STA_Init()
{
    // STA-1. 初始化 NVS
    /* 失败时直接返回，否则后面的 esp_wifi_init 一定失败 */
    esp_err_t ret = WIFI_NVS_Init();
    if (ret != ESP_OK) {
        /* 打印失败原因码和文字说明，便于判断是分区表问题还是初始化问题 */
        ESP_LOGE("WIFI", "NVS init failed: %s", esp_err_to_name(ret));
        return;
    }

    // STA-2. 初始化 LWIP 协议栈
    esp_netif_init();

    // STA-3. 创建循环事件组（写在 main.c 中，多个组件都要使用）
    esp_event_loop_create_default();

    // STA-4. 事件绑定。最后一个参数将传入事件函数的第一个参数。事件函数有固定的原型（函数指针 typedef esp_event_handler_t）
    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_STA_START 与事件函数 WIFI_STAStart_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, WIFI_STAStart_EventFunc, NULL);
    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_STA_CONNECTED 与事件函数 WIFI_STAConnected_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, WIFI_STAConnected_EventFunc, NULL);
    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_STA_DISCONNECTED 与事件函数 WIFI_STAConnected_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, WIFI_STADisconnected_EventFunc, NULL);
    // 监听并将IP事件组 IP_EVENT 中的事件编号 IP_EVENT_STA_GOT_IP 与事件函数 WIFI_STAGotIP_EventFunc 绑定
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, WIFI_STAGotIP_EventFunc, NULL);

    // STA-5. 创建有 TCP/IP 堆栈的默认网络接口实例并绑定 station 模块
    esp_netif_create_default_wifi_sta();

    // STA-6. 使用默认配置初始化 WIFI
    wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
    // 这一步内部会打开 NVS 命名空间、初始化射频，返回值必须检查
    ret = esp_wifi_init(&wifi_init_config);
    if (ret != ESP_OK) {
        // 初始化失败时后面的 set_mode、set_config、start 都会返回 ESP_ERR_WIFI_NOT_INIT
        ESP_LOGE("WIFI", "esp_wifi_init failed: %s", esp_err_to_name(ret));
        return;
    }

    // STA-7. 设置 WIFI 为 STA 模式
    esp_wifi_set_mode(WIFI_MODE_STA);

    // STA-8. 配置 STA 参数（这两个参数是字符数组，需要通过这种方式初始化参数）
    wifi_config_t wifi_config = {
        .sta = {
            .ssid = STA_SSID,
            .password = STA_PASSWORD,
        }
    };
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);

    // STA-9. 设置协议为 802.11gn WIFI3/4 ，带宽 40 MHz
    esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B|WIFI_PROTOCOL_11G|WIFI_PROTOCOL_11N);
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW40);

    ESP_LOGI("WIFI", "STA Config Succeeded");
}

/* AP 事件函数原型 */
void WIFI_APStart_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    ESP_LOGI("WIFI", "AP Start");
}

void WIFI_APConnected_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    const wifi_event_ap_staconnected_t* sta_info = (const wifi_event_ap_staconnected_t*)event_data;
    
    ESP_LOGI("WIFI", "AP Get STA Connect, MAC: %x.%x.%x.%x.%x.%x", sta_info->mac[0], sta_info->mac[1], sta_info->mac[2], sta_info->mac[3], sta_info->mac[4], sta_info->mac[5]);
}

void WIFI_APDisconnected_EventFunc(void* event_handler_arg, esp_event_base_t event_base, int32_t event_id, void* event_data)
{
    ESP_LOGI("WIFI", "AP Find STA Disconnect");
}

void WIFI_AP_Init()
{
    /* NVS 是全局共享资源，与 STA 那份是同一个分区，重复初始化不会出错，只会直接返回 ESP_OK */
    esp_err_t ret = WIFI_NVS_Init();
    if (ret != ESP_OK) {
        /* NVS 初始化失败，WiFi 驱动无法保存和读取配置，直接返回 */
        ESP_LOGE("WIFI", "NVS init failed: %s", esp_err_to_name(ret));
        return;
    }

    esp_netif_init();

    esp_event_loop_create_default();

    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_AP_START 与事件函数 WIFI_APStart_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START, WIFI_APStart_EventFunc, NULL);
    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_AP_STACONNECTED 与事件函数 WIFI_STAConnected_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, WIFI_APConnected_EventFunc, NULL);
    // 监听并将WIFI事件组 WIFI_EVENT 中的事件编号 WIFI_EVENT_AP_STADISCONNECTED 与事件函数 WIFI_STAConnected_EventFunc 绑定
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, WIFI_APDisconnected_EventFunc, NULL);

    esp_netif_create_default_wifi_ap();

    wifi_init_config_t wifi_init_config = WIFI_INIT_CONFIG_DEFAULT();
    /* 这一步内部会打开 NVS 命名空间、初始化射频，返回值必须检查 */
    ret = esp_wifi_init(&wifi_init_config);
    if (ret != ESP_OK) {
        /* 打印失败原因，便于定位是不是 NVS 或者是射频初始化的问题 */
        ESP_LOGE("WIFI", "esp_wifi_init failed: %s", esp_err_to_name(ret));
        return;
    }

    // 设置 WIFI 为 AP 模式
    esp_wifi_set_mode(WIFI_MODE_AP);

    // 8. 配置 AP 参数（这两个参数是字符数组，需要通过这种方式初始化参数）
    wifi_config_t wifi_config = {
        .ap = {
            .ssid = AP_SSID,
            .ssid_len = 7,
            .password = AP_PASSWORD,
            .max_connection = 2,
            .authmode = WIFI_AUTH_WPA2_PSK,
        }
    };
    esp_wifi_set_config(WIFI_IF_AP, &wifi_config);

    esp_wifi_set_protocol(WIFI_IF_AP, WIFI_PROTOCOL_11B|WIFI_PROTOCOL_11G|WIFI_PROTOCOL_11N);
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW40);

    ESP_LOGI("WIFI", "AP Config Succeeded");
}

// STA-10. 启动 WIFI
void WIFI_Start()
{
    // 关闭 WiFi 省电模式
    esp_wifi_set_ps(WIFI_PS_NONE);
    
    esp_wifi_start();

    // 等待连接成功
    while (WIFI_STA_IsConnected == false)
    {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// 关闭 WIFI 功能
void WIFI_Stop()
{
    // 断开 WIFI 连接
    esp_wifi_disconnect();
    // 终止 WIFI 驱动
    esp_wifi_stop();
    // 清理 WIFI 驱动
    esp_wifi_deinit();
}

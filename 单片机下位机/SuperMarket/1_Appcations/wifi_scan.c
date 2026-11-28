#include "wifi_scan.h"
#include "main.h"       /* HAL_GetTick */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "printf.h"
#include "errno.h"
#include <string.h>

/* ==================== WiFi 列表刷新 ====================
 *
 * 参考 ESP_Epoch 工程的 app_wifi_list_refreshtask：
 *   后台任务按条件扫描（页面可见 && 开关打开），结果通过长度 1 的队列投递给 UI；
 *   UI 线程在 SettingsPage2Wireless1 的 tick 里非阻塞取队列并刷新 list_1
 *   （见 tickscreen.c）。队列只保留最新一份结果，UI 来不及时覆盖旧结果。
 */

#define WIFI_SCAN_PERIOD_MS   10000     /* 刷新周期（条件满足期间） */
#define WIFI_SCAN_TIMEOUT_MS  10000     /* 单次扫描应答超时（芯片扫描本身需数秒） */

/* 连接/发送命令：UI 线程 → 扫描任务（与 WSCAN 共用 AT 通道，必须串行） */
#define WIFI_CMD_CONNECT   0        /* 连接 WiFi 热点（SSID + 密码） */
#define WIFI_CMD_TCP       1        /* 连接远程 TCP 服务器（IP，端口固定） */
#define WIFI_CMD_SEND      2        /* 向已连接的 TCP 服务器发送数据 */

/* TCP 连接成功后自动发送的注册帧：每成功建立一个 TCP 连接发送一次。
 * 发送失败说明 socket 实际不可用，本次连接按失败处理（见 TCP 命令分支）。 */
#define WIFI_TCP_CONNECT_HELLO       "101001"
#define WIFI_TCP_CONNECT_HELLO_LEN   (sizeof(WIFI_TCP_CONNECT_HELLO) - 1)

typedef struct
{
    unsigned char type;                       /* WIFI_CMD_CONNECT / WIFI_CMD_TCP / WIFI_CMD_SEND */
    char ssid[33];
    char password[WIFI_CONNECT_PWD_MAX];
    char ip[16];                              /* 点分十进制 IPv4 最长 15 字符 */
    char data[WIFI_TCP_SEND_MAX + 1];         /* WIFI_CMD_SEND 的发送内容 */
} WiFiConnectCmd;

static WiFiBtDevice *s_wifi = NULL;
static TaskHandle_t s_task = NULL;
static QueueHandle_t s_queue = NULL;       /* 扫描任务 → UI 线程，长度 1，元素 WiFiScanResult */
static QueueHandle_t s_cmd_queue = NULL;   /* UI 线程 → 扫描任务，长度 1，元素 WiFiConnectCmd */
static QueueHandle_t s_res_queue = NULL;   /* 扫描任务 → UI 线程，长度 1，元素 unsigned char（WiFi 连接结果） */
static QueueHandle_t s_tcp_res_queue = NULL; /* 扫描任务 → UI 线程，长度 1，元素 unsigned char（TCP 连接结果） */
static QueueHandle_t s_send_res_queue = NULL; /* 扫描任务 → UI 线程，长度 1，元素 unsigned char（TCP 发送结果） */

static volatile unsigned char s_active = 0;     /* 刷新条件：页面可见 && 开关打开 */
static volatile unsigned char s_ready = 0;      /* WiFi 芯片初始化完成（连接请求可受理） */
static volatile unsigned char s_connecting = 0; /* 已受理连接请求、结果尚未回传 */
static volatile unsigned char s_tcp_inflight = 0; /* 已受理且未完成的 TCP 连接请求（区分于 WiFi 连接） */

/* 当前已连接的热点名：连接成功时由本任务写入，失败时清空。
 * 放在任务侧而不是 UI 侧，是为了即使用户在连接完成前离开密码页
 * （UI 会丢弃结果队列），列表页仍能正确显示“已连接并排第一”。
 * 任务写、UI 读，用临界区保护 33 字节的拷贝。 */
static char s_connected_ssid[33];

/* 当前 TCP 已连接的服务器 IP（空串 = 未连接）：连接成功时由本任务写入。
 * 同样放在任务侧：即使用户在结果到达前离开页面（UI 丢弃结果队列），
 * 重新进入远程管理页时仍能显示“连接成功”。任务写、UI 读，临界区保护。 */
static char s_tcp_connected_ip[16];

static void WifiScanSetConnectedSsid(const char *ssid)
{
    taskENTER_CRITICAL();
    memset(s_connected_ssid, 0, sizeof(s_connected_ssid));
    if(NULL != ssid)
    {
        strncpy(s_connected_ssid, ssid, sizeof(s_connected_ssid) - 1);
    }
    taskEXIT_CRITICAL();
}

static void WifiScanSetTcpConnectedIp(const char *ip)
{
    taskENTER_CRITICAL();
    memset(s_tcp_connected_ip, 0, sizeof(s_tcp_connected_ip));
    if(NULL != ip)
    {
        strncpy(s_tcp_connected_ip, ip, sizeof(s_tcp_connected_ip) - 1);
    }
    taskEXIT_CRITICAL();
}

/* 扫描任务：条件满足时每 WIFI_SCAN_PERIOD_MS 扫描一次，结果投递给 UI */
static void WifiScanTask(void *argument)
{
    (void)argument;

    static WiFiApInfo apList[WIFI_SCAN_MAX_AP];
    static WiFiScanResult result;
    unsigned int last_scan = 0;

    /* 芯片初始化（含AT测试/RST/关回显/AP_STA模式/主动接收） */
    s_wifi = GetWIFIBTDevice();
    if(NULL == s_wifi || ESUCCESS != s_wifi->Init(s_wifi))
    {
        debugprintf("WiFi init failed, scan task stop\r\n");
        vTaskDelete(NULL);
        return;
    }
    debugprintf("WiFi init ok, scan every %dms while condition met\r\n", WIFI_SCAN_PERIOD_MS);
    s_ready = 1;

    while(1)
    {
        WiFiConnectCmd cmd;

        vTaskDelay(pdMS_TO_TICKS(200));

        /* 连接命令优先处理：与 WSCAN 共用 pUart/pRxBuffer，同一任务内天然串行。
         * 若已有扫描在进行，命令会等本次扫描结束后再执行（最长约一个扫描周期）。 */
        if(NULL != s_cmd_queue && pdTRUE == xQueueReceive(s_cmd_queue, &cmd, 0))
        {
            unsigned char ok = 0;

            if(WIFI_CMD_SEND == cmd.type)
            {
                /* 管理系统：向已连接的 TCP 服务器发送数据。
                 * 仅当任务侧记录了已连接 IP 时才发送（避免 UI 侧状态过期、
                 * 或连接在途时写错 socket），否则直接回失败。 */
                int data_len = (int)strlen(cmd.data);
                int ret = -1;

                if('\0' != s_tcp_connected_ip[0] && data_len > 0)
                {
                    ret = s_wifi->Write(s_wifi, WIFI_TCP_REMOTE_PORT,
                                        (unsigned char *)cmd.data, (unsigned int)data_len);
                }
                ok = (data_len > 0 && ret == data_len) ? 1 : 0;
                debugprintf("TCP send %s, len=%d, ret=%d\r\n", ok ? "OK" : "FAIL", data_len, ret);
                xQueueOverwrite(s_send_res_queue, &ok);
                continue;
            }

            if(WIFI_CMD_TCP == cmd.type)
            {
                /* 远程管理：TCP Client 连接 ip:WIFI_TCP_REMOTE_PORT。
                 * 先断开同端口的旧连接（无旧连接时直接返回），避免反复进入页面时
                 * 芯片侧 socket 与驱动侧 NetNode 不断累积。 */
                debugprintf("TCP connecting: %s:%d\r\n", cmd.ip, WIFI_TCP_REMOTE_PORT);
                WifiScanSetTcpConnectedIp(NULL);       /* 新连接在途：旧连接视为失效 */
                (void)s_wifi->NetDisconnect(s_wifi, WIFI_TCP_REMOTE_PORT);
                ok = (ESUCCESS == s_wifi->NetConnect(s_wifi, TCPClient,
                                                     cmd.ip, WIFI_TCP_REMOTE_PORT)) ? 1 : 0;

                /* 每成功连接一个 TCP 服务器，自动发送注册帧 "101001"。
                 * 发送失败：socket 实际不可用（或未进入发送状态），本次连接按失败处理，
                 * 避免 UI 显示“连接成功”但服务器没有收到注册帧。 */
                if(ok)
                {
                    int hello_ret = s_wifi->Write(s_wifi, WIFI_TCP_REMOTE_PORT,
                                                  (unsigned char *)WIFI_TCP_CONNECT_HELLO,
                                                  (unsigned int)WIFI_TCP_CONNECT_HELLO_LEN);
                    ok = ((int)WIFI_TCP_CONNECT_HELLO_LEN == hello_ret) ? 1 : 0;
                    debugprintf("TCP hello %s, ret=%d\r\n", ok ? "OK" : "FAIL", hello_ret);
                }
                WifiScanSetTcpConnectedIp(ok ? cmd.ip : NULL);
                debugprintf("TCP connect %s\r\n", ok ? "OK" : "FAIL");
                xQueueOverwrite(s_tcp_res_queue, &ok);
                s_connecting = 0;
                s_tcp_inflight = 0;    /* 必须最后清：UI 见 0 即保证结果已入队 */
                continue;
            }

            debugprintf("WiFi connecting: SSID=%s\r\n", cmd.ssid);
            WifiScanSetTcpConnectedIp(NULL);   /* WJAP 会断开原 socket，TCP 连接随之失效 */
            int ret = s_wifi->WIFIConnect(s_wifi, cmd.ssid, cmd.password);
            /* 只认返回值；dev_status 可能反映的是芯片历史状态，不能作为本次连接结果 */
            ok = (ESUCCESS == ret) ? 1 : 0;
            /* 成功记下热点名；失败时旧连接已被本次 WJAP 断开，清空（与 dev_status 同步） */
            WifiScanSetConnectedSsid(ok ? cmd.ssid : NULL);
            debugprintf("WiFi connect %s, ret=%d\r\n", ok ? "OK" : "FAIL", ret);
            xQueueOverwrite(s_res_queue, &ok);
            s_connecting = 0;
            last_scan = 0;         /* 回到列表页后立即重新扫描 */
            continue;
        }

        if(!s_active)              /* 条件不满足：不扫描；复位计时，下次使能立即扫 */
        {
            last_scan = 0;
            continue;
        }

        if(0 != last_scan && (HAL_GetTick() - last_scan) < WIFI_SCAN_PERIOD_MS)
            continue;

        last_scan = HAL_GetTick();
        int n = s_wifi->WIFIScan(s_wifi, apList, WIFI_SCAN_MAX_AP, WIFI_SCAN_TIMEOUT_MS);
        last_scan = HAL_GetTick();   /* 从扫描结束重新计时，避免扫描耗时≥周期时背靠背连续扫描 */

        if(!s_active)   continue;  /* 扫描期间条件失效（离开页面/关闭开关）：丢弃结果 */

        if(n < 0)
        {
            debugprintf("WSCAN failed, ret=%d\r\n", n);
            continue;
        }

        /* 投递结果给 UI 线程（队列长度 1：覆盖旧结果，永远保留最新一份） */
        result.count = (unsigned char)n;
        memcpy(result.list, apList, (unsigned int)n * sizeof(WiFiApInfo));
        xQueueOverwrite(s_queue, &result);

        /* 串口打印 */
        debugprintf("\r\n===== WSCAN: %d AP(s) =====\r\n", n);
        for(int i = 0; i < n; i++)
        {
            debugprintf("[%02d] SSID:%-20s CH:%-3d SEC:%-10s RSSI:%4d BSSID:%s\r\n",
                        i,
                        apList[i].ssid,
                        apList[i].channel,
                        apList[i].security,
                        apList[i].rssi,
                        apList[i].bssid);
        }
        debugprintf("==========================\r\n");
    }
}

void WifiScan_Init(void)
{
    if(NULL != s_task)   return;

    if(NULL == s_queue)
    {
        s_queue = xQueueCreate(1, sizeof(WiFiScanResult));
        if(NULL == s_queue)
        {
            debugprintf("WiFi refresh queue create failed\r\n");
            return;
        }
    }

    /* 连接命令/结果队列（长度 1：UI 侧保证一次只有一个连接在途） */
    if(NULL == s_cmd_queue)
        s_cmd_queue = xQueueCreate(1, sizeof(WiFiConnectCmd));
    if(NULL == s_res_queue)
        s_res_queue = xQueueCreate(1, sizeof(unsigned char));
    if(NULL == s_tcp_res_queue)
        s_tcp_res_queue = xQueueCreate(1, sizeof(unsigned char));
    if(NULL == s_send_res_queue)
        s_send_res_queue = xQueueCreate(1, sizeof(unsigned char));
    if(NULL == s_cmd_queue || NULL == s_res_queue || NULL == s_tcp_res_queue || NULL == s_send_res_queue)
    {
        debugprintf("WiFi connect queue create failed\r\n");
        return;
    }

    /* 优先级必须低于 configTIMER_TASK_PRIORITY（当前为 2）！
     * LVGL 节拍由 1ms 软件定时器 lv_tick_inc 提供，而软件定时器运行在 timer daemon 任务中；
     * 扫描驱动用 HAL_Delay 忙等轮询串口（不阻塞），若本任务优先级更高，扫描期间（数秒~10秒）
     * timer daemon 得不到调度 → lv_tick 停止 → 触摸/刷新/滚动动画全部停摆，表现为界面卡死。
     * 取 1：低于 timer daemon(2) 和 UI 任务(4)，扫描期间二者均可正常抢占。 */
    if(pdPASS != xTaskCreate(WifiScanTask, "WifiScanTask", 512, NULL, 1, &s_task))
    {
        debugprintf("WifiScanTask create failed\r\n");
        s_task = NULL;
    }
}

int WifiScan_UpdateActive(unsigned char active)
{
    active = active ? 1 : 0;
    if(active == s_active)   return 0;

    s_active = active;
    return active ? 1 : -1;
}

unsigned char WifiScan_Fetch(WiFiScanResult *out)
{
    if(NULL == out || NULL == s_queue)   return 0;

    return (pdTRUE == xQueueReceive(s_queue, out, 0)) ? 1 : 0;
}

int WifiScan_Connect(const char *ssid, const char *password)
{
    WiFiConnectCmd cmd;
    size_t ssid_len;
    size_t pwd_len;

    if(!s_ready || NULL == s_cmd_queue || NULL == ssid || NULL == password)   return 0;
    if(s_connecting)   return 2;              /* 已有连接在途：调用方应按“忙”提示，而非失败 */

    ssid_len = strlen(ssid);
    pwd_len  = strlen(password);
    if(0 == ssid_len || ssid_len >= sizeof(cmd.ssid))   return 0;
    if(pwd_len >= sizeof(cmd.password))                 return 0;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_CONNECT;
    memcpy(cmd.ssid, ssid, ssid_len);
    memcpy(cmd.password, password, pwd_len);

    s_connecting = 1;
    if(pdTRUE != xQueueSend(s_cmd_queue, &cmd, 0))
    {
        s_connecting = 0;
        return 0;
    }
    return 1;
}

unsigned char WifiScan_FetchConnectResult(unsigned char *success)
{
    unsigned char ok;

    if(NULL == success || NULL == s_res_queue)   return 0;
    if(pdTRUE != xQueueReceive(s_res_queue, &ok, 0))   return 0;

    *success = ok;
    return 1;
}

unsigned char WifiScan_GetConnectedSsid(char *out, unsigned int size)
{
    unsigned char has_connected;

    if(NULL == out || 0 == size)   return 0;

    taskENTER_CRITICAL();
    has_connected = ('\0' != s_connected_ssid[0]) ? 1 : 0;
    if(has_connected)
    {
        strncpy(out, s_connected_ssid, size - 1);
        out[size - 1] = '\0';
    }
    else
    {
        out[0] = '\0';
    }
    taskEXIT_CRITICAL();

    return has_connected;
}

int WifiScan_TcpConnect(const char *ip)
{
    WiFiConnectCmd cmd;
    size_t ip_len;

    if(!s_ready || NULL == s_cmd_queue || NULL == ip)   return 0;
    if(s_connecting)   return 2;              /* 已有连接在途：调用方应按“忙”提示，而非失败 */

    ip_len = strlen(ip);
    if(0 == ip_len || ip_len >= sizeof(cmd.ip))   return 0;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_TCP;
    memcpy(cmd.ip, ip, ip_len);

    s_connecting = 1;
    s_tcp_inflight = 1;   /* 先置位再入队：任务完成后会清掉，期间 UI 可据此跨页面跟踪结果 */
    if(pdTRUE != xQueueSend(s_cmd_queue, &cmd, 0))
    {
        s_connecting = 0;
        s_tcp_inflight = 0;
        return 0;
    }
    return 1;
}

unsigned char WifiScan_TcpBusy(void)
{
    /* 供远程管理页在重新进入时判断：之前的 TCP 连接请求是否仍在后台处理中。
     * 若仍处理中，页面应继续保持“等待结果”状态，而不是丢弃结果。 */
    return s_tcp_inflight;
}

unsigned char WifiScan_FetchTcpResult(unsigned char *success)
{
    unsigned char ok;

    if(NULL == success || NULL == s_tcp_res_queue)   return 0;
    if(pdTRUE != xQueueReceive(s_tcp_res_queue, &ok, 0))   return 0;

    *success = ok;
    return 1;
}

unsigned char WifiScan_GetTcpConnectedIp(char *out, unsigned int size)
{
    unsigned char has_connected;

    if(NULL == out || 0 == size)   return 0;

    taskENTER_CRITICAL();
    has_connected = ('\0' != s_tcp_connected_ip[0]) ? 1 : 0;
    if(has_connected)
    {
        strncpy(out, s_tcp_connected_ip, size - 1);
        out[size - 1] = '\0';
    }
    else
    {
        out[0] = '\0';
    }
    taskEXIT_CRITICAL();

    return has_connected;
}

int WifiScan_TcpSend(const char *data)
{
    WiFiConnectCmd cmd;
    size_t data_len;

    if(!s_ready || NULL == s_cmd_queue || NULL == s_send_res_queue || NULL == data)   return 0;
    if(s_connecting)   return 0;              /* 连接在途：socket 状态未定，拒绝发送 */

    data_len = strlen(data);
    if(0 == data_len || data_len > WIFI_TCP_SEND_MAX)   return 0;

    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_SEND;
    memcpy(cmd.data, data, data_len);

    return (pdTRUE == xQueueSend(s_cmd_queue, &cmd, 0)) ? 1 : 0;
}

unsigned char WifiScan_FetchTcpSendResult(unsigned char *success)
{
    unsigned char ok;

    if(NULL == success || NULL == s_send_res_queue)   return 0;
    if(pdTRUE != xQueueReceive(s_send_res_queue, &ok, 0))   return 0;

    *success = ok;
    return 1;
}

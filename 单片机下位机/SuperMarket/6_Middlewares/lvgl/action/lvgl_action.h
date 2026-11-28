/*
 * lvgl_action.h
 * LVGL 控件事件回调模块（应用层 UI 行为独立成层，与 GUI Guider 生成的
 * events_init.c 分开，避免 GUI Guider 重新生成代码时被覆盖）。
 *
 * - 全局 UI 对象 guider_ui 由 lvgl_action.c 定义，本头文件 extern 声明，
 *   任何模块（如 gpio_test.c 的 DispTask）包含本头文件即可访问。
 * - 各控件事件回调函数在本文件声明、在 lvgl_action.c 实现；
 *   "绑定"这一行写在对应屏幕的 setup_scr_XXX() 函数里。
 */

#ifndef LVGL_ACTION_H
#define LVGL_ACTION_H

#ifdef __cplusplus
extern "C" {
#endif

#include "gui_guider.h"   /* lv_ui 结构体类型 + 各屏控件句柄定义 */
#include "dev_wifi.h"     /* WiFiApInfo：WiFi 列表显示 */

/* 全局 UI 对象：外部模块用这个变量访问各屏控件（如 guider_ui.HomeScreen） */
extern lv_ui guider_ui;

/* ==================== 控件事件回调函数 ==================== */
/* 在对应的 setup_scr_XXX() 末尾绑定到控件，例如：
 *   lv_obj_add_event_cb(ui->HomeScreen_title_label,
 *                       home_screen_title_click, LV_EVENT_CLICKED, NULL);
 */

/* SettingsPage1「基本设置」卡片点击 → 进入 SettingsPage2Basic */
void settings_p1_enter_basic(lv_event_t *e);

/* SettingsPage1「无线设置」cont_1 点击 → 进入 SettingsPage2Wireless1 */
void settings_p1_enter_wireless1(lv_event_t *e);

/* SettingsPage1「远程管理」cont_2 点击 → 进入 SettingsPage3Remote1 */
void settings_p1_enter_remote1(lv_event_t *e);

/* SettingsPage1「管理系统」cont_3 点击 → 进入 SettingsPage4_Mannge。
 * 仅当 WiFi 与 TCP 都已连接时才允许进入（未满足时忽略）。 */
void settings_p1_enter_manage(lv_event_t *e);

/* SettingsPage1：按连接状态使能/禁用联网相关卡片。
 * cont_2「远程管理」需要 WiFi 已连接；cont_3「管理系统」需要 WiFi + TCP 都已连接。
 * 未满足时卡片不可点击并显示为灰色；满足后自动恢复。
 * 由 tickscreen 的 SettingsPage1 tick 周期调用。 */
void settings_p1_net_cards_update(void);

/* 各子页面右上角「<-返回」btn_1 点击 → 返回上一个界面（导航历史栈出栈） */
void settings_back(lv_event_t *e);

/* SettingsPage2Basic 亮度滑条 → 调节屏幕背光（0~100） */
void settings_p2_slider_brightness(lv_event_t *e);

/* SettingsPage2Basic 按键声音开关 → 使能/关闭触摸提示音 */
void settings_p2_switch_beep(lv_event_t *e);

/* ==================== SettingsPage2Wireless1：WiFi 列表 ==================== */
/* list_1 中预建 15 个容器（每容器一个连接复选框 + 一个 SSID label），默认全部隐藏 */
#define WIFI_LIST_ROW_NUM   15

/* 创建 15 个列表容器（幂等，首次进入无线设置页时调用） */
void wifi_list_ui_create(void);

/* 显示整个列表并填充前 count 个热点名称，其余行隐藏（count=0 即空列表） */
void wifi_list_ui_show(const WiFiApInfo *aps, int count);

/* 隐藏整个列表（开关关闭时调用，参考 ESP_Epoch 工程行为） */
void wifi_list_ui_hide_all(void);

/* ==================== SettingsPage2Wireless2：WiFi 密码输入 + 连接 ==================== */
/* 页面 tick（UI 线程）：轮询后台连接结果。
 * 成功 → 自动返回 SettingsPage2Wireless1；失败 → ta_1 输入框内显示“密码错误” */
void wireless2_ui_tick(void);

/* 离开密码页时调用（UI 线程）：清除在途标记、丢弃残留连接结果，
 * 避免“连接中按返回离开”后列表行点击被永久屏蔽 */
void wireless2_ui_deactivate(void);

/* ==================== SettingsPage3Remote1：远程 IP 输入 + TCP 连接 ==================== */
/* 数字键盘 btnm_1 按键（LV_EVENT_VALUE_CHANGED）：
 * 数字/小数点填入 ta_1；enter 用 ta_1 中的 IP 连接 TCP 服务器（端口见 wifi_scan.h） */
void remote1_btnm_key(lv_event_t *e);

/* ta_1 长按：清空已输入的 IP（键盘没有删除键，输错可长按重输） */
void remote1_ta_clear(lv_event_t *e);

/* 远程管理页 tick（UI 线程）：轮询后台 TCP 连接结果。
 * 成功 → 弹出“连接成功”弹窗，点“确认”返回主页 SettingsPage1；
 * 失败 → ta_1 上显示 Connect failed */
void remote1_ui_tick(void);

/* ==================== SettingsPage4_Mannge：管理系统（卡号输入 + TCP 发送） ==================== */
/* 数字键盘 btnm_1 按键（LV_EVENT_VALUE_CHANGED）：
 * 数字/小数点填入 ta_1；enter 把 ta_1 内容发送给已连接的 TCP 服务器
 * （发送时自动补默认前缀 '1'：输入 8888 → 实际发送 18888） */
void manage_btnm_key(lv_event_t *e);

/* ta_1 长按：清空已输入的卡号（键盘没有删除键，输错可长按重输） */
void manage_ta_clear(lv_event_t *e);

/* 管理系统页 tick（UI 线程）：轮询后台 TCP 发送结果。
 * 成功 → ta_1 上显示 Send OK；失败 → 显示 Send failed */
void manage_ui_tick(void);

#ifdef __cplusplus
}
#endif

#endif /* LVGL_ACTION_H */

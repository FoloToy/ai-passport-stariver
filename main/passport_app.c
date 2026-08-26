#include "passport_app.h"

#include "bsp_button.h"
#include "bsp_battery.h"
#include "bsp_display.h"
#include "passport_asr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "passport_wifi.h"
#include "stariver_client.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LV_FONT_DECLARE(lv_font_stariver_16);

#define COLOR_BG       0x110B20
#define COLOR_CARD     0x25173D
#define COLOR_SELECTED 0x7C3AED
#define COLOR_ACCENT   0xF4C95D
#define COLOR_TEXT     0xF8F5FF
#define COLOR_MUTED    0xB9A7D6
#define COLOR_GOOD     0x56D6A9
#define COLOR_BAD      0xFF7F87

static const char *TAG = "passport_app";
static const lv_font_t *FONT = &lv_font_stariver_16;

typedef enum {
    VIEW_STATUS,
    VIEW_HOME,
    VIEW_FEATURE_MENU,
    VIEW_HISTORY_LIST,
    VIEW_REPORTS_DAILY,
    VIEW_REPORTS_MIRROR,
    VIEW_MIRROR_TYPE,
    VIEW_INPUT,
    VIEW_LOADING,
    VIEW_RESULT,
    VIEW_DAILY,
    VIEW_SETUP,
} view_t;

typedef enum {
    COMMAND_DAILY,
    COMMAND_ASK,
    COMMAND_HISTORY_LIST,
    COMMAND_HISTORY_SHOW,
} command_type_t;

typedef enum {
    FEATURE_DAILY,
    FEATURE_MEIHUA,
    FEATURE_LUOGUA,
    FEATURE_MIRROR,
} feature_t;

typedef struct {
    command_type_t type;
    stariver_query_kind_t kind;
    feature_t feature;
    int history_index;
    char report_id[48];
    char question[512];
} app_command_t;

static QueueHandle_t s_commands;
static view_t s_view = VIEW_STATUS;
static lv_obj_t *s_screen;
static lv_obj_t *s_cards[4];
static lv_obj_t *s_labels[4];
static lv_obj_t *s_footer;
static lv_obj_t *s_scroll;
static lv_obj_t *s_battery_label;
static int s_selected;
static int s_battery_percent = -1;
static feature_t s_feature;
static bool s_result_returns_history;
static bool s_daily_returns_history;

static stariver_report_t s_reports[STARIVER_MAX_REPORTS];
static size_t s_report_count;
static char s_mirror_report_id[48];
static stariver_query_kind_t s_input_kind;
static stariver_history_item_t *s_history_items;
static size_t s_history_count;

typedef enum {
    VOICE_READY,
    VOICE_CONNECTING,
    VOICE_RECORDING,
    VOICE_RECOGNIZING,
    VOICE_PREVIEW,
    VOICE_ERROR,
    VOICE_CANCELING,
} voice_state_t;

static voice_state_t s_voice_state;
static lv_obj_t *s_voice_body;
static volatile bool s_voice_stop;
static volatile bool s_voice_cancel;
static TaskHandle_t s_voice_task;
static char s_voice_text[512];
static char s_voice_error[160];

static void submit_question_text(const char *question);
static void show_feature_menu(feature_t feature);
static void show_history_list(void);
static void show_loading(const char *operation);

static void release_history(void)
{
    stariver_history_items_clear(s_history_items, s_history_count);
    free(s_history_items);
    s_history_items = NULL;
    s_history_count = 0;
}

static void clear_screen(void)
{
    if(s_screen) lv_obj_delete(s_screen);
    s_screen = NULL;
    s_scroll = NULL;
    s_voice_body = NULL;
    s_battery_label = NULL;
    memset(s_cards, 0, sizeof(s_cards));
    memset(s_labels, 0, sizeof(s_labels));
    s_footer = NULL;
}

static lv_obj_t *new_screen(uint32_t background)
{
    clear_screen();
    s_screen = lv_obj_create(NULL);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(background), 0);
    lv_obj_set_style_border_width(s_screen, 0, 0);
    lv_obj_set_style_pad_all(s_screen, 0, 0);
    lv_screen_load(s_screen);
    return s_screen;
}

static lv_obj_t *label_create(lv_obj_t *parent, const char *text, uint32_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, FONT, 0);
    lv_obj_set_style_text_color(label, lv_color_hex(color), 0);
    return label;
}

static lv_obj_t *title_create(const char *text)
{
    lv_obj_t *title = label_create(s_screen, text, COLOR_TEXT);
    lv_obj_set_width(title, 180);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 8, 8);
    char battery[16];
    if(s_battery_percent >= 0) snprintf(battery, sizeof(battery), "%d%%", s_battery_percent);
    else strlcpy(battery, "--%", sizeof(battery));
    s_battery_label = label_create(s_screen, battery,
                                   s_battery_percent >= 0 && s_battery_percent <= 15 ? COLOR_BAD : COLOR_MUTED);
    lv_obj_set_width(s_battery_label, 46);
    lv_obj_set_style_text_align(s_battery_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(s_battery_label, LV_ALIGN_TOP_RIGHT, -7, 8);
    return title;
}

static void battery_task(void *arg)
{
    (void)arg;
    if(bsp_battery_init() != ESP_OK) {
        ESP_LOGW(TAG, "Battery gauge unavailable");
        vTaskDelete(NULL);
        return;
    }
    while(true) {
        int percent = bsp_battery_soc();
        if(percent >= 0 && percent <= 100) {
            s_battery_percent = percent;
            if(bsp_lvgl_lock(500)) {
                if(s_battery_label) {
                    char text[16];
                    snprintf(text, sizeof(text), "%d%%", percent);
                    lv_label_set_text(s_battery_label, text);
                    lv_obj_set_style_text_color(s_battery_label,
                                                lv_color_hex(percent <= 15 ? COLOR_BAD : COLOR_MUTED), 0);
                }
                bsp_lvgl_unlock();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

static lv_obj_t *card_create(int x, int y, int width, int height)
{
    lv_obj_t *card = lv_obj_create(s_screen);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(card, x, y);
    lv_obj_set_size(card, width, height);
    lv_obj_set_style_radius(card, 12, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x493467), 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_pad_all(card, 5, 0);
    return card;
}

static void set_card_selected(lv_obj_t *card, bool selected)
{
    lv_obj_set_style_bg_color(card, lv_color_hex(selected ? COLOR_SELECTED : COLOR_CARD), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(selected ? COLOR_ACCENT : 0x493467), 0);
}

static void footer_create(const char *text)
{
    s_footer = label_create(s_screen, text, COLOR_MUTED);
    lv_obj_set_width(s_footer, 230);
    lv_obj_set_style_text_align(s_footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_footer, LV_ALIGN_BOTTOM_MID, 0, -6);
}

static void show_status(const char *title, const char *message, uint32_t color)
{
    s_view = VIEW_STATUS;
    new_screen(COLOR_BG);
    title_create(title);
    lv_obj_t *panel = card_create(10, 62, 220, 176);
    lv_obj_t *body = label_create(panel, message, color);
    lv_obj_set_width(body, 194);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(body);
}

static const char *HOME_ITEMS[] = {"星河日签", "梅花易数", "星河落卦", "镜像星河"};

static void home_refresh(void)
{
    for(int i = 0; i < 4; i++) set_card_selected(s_cards[i], i == s_selected);
}

static void show_home(void)
{
    release_history();
    s_view = VIEW_HOME;
    s_selected = 0;
    new_screen(COLOR_BG);
    title_create("渡星河 · AI 工牌");
    for(int i = 0; i < 4; i++) {
        int x = 9 + (i % 2) * 116;
        int y = 54 + (i / 2) * 92;
        s_cards[i] = card_create(x, y, 106, 76);
        s_labels[i] = label_create(s_cards[i], HOME_ITEMS[i], COLOR_TEXT);
        lv_obj_set_style_text_align(s_labels[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(s_labels[i]);
    }
    footer_create("↑↓ 选择 · 确定进入 · 长按下键配网");
    home_refresh();
}

static const char *feature_name(feature_t feature)
{
    if(feature == FEATURE_DAILY) return "星河日签";
    if(feature == FEATURE_MEIHUA) return "梅花易数";
    if(feature == FEATURE_LUOGUA) return "星河落卦";
    return "镜像星河";
}

static void feature_menu_refresh(void)
{
    for(int i = 0; i < 2; i++) set_card_selected(s_cards[i], i == s_selected);
}

static void show_feature_menu(feature_t feature)
{
    release_history();
    s_view = VIEW_FEATURE_MENU;
    s_feature = feature;
    s_selected = 0;
    new_screen(COLOR_BG);
    title_create(feature_name(feature));
    const char *second = feature == FEATURE_DAILY ? "查看今日日签" : "重新开始";
    const char *items[] = {"查看历史记录", second};
    for(int i = 0; i < 2; i++) {
        s_cards[i] = card_create(18, 80 + i * 86, 204, 66);
        s_labels[i] = label_create(s_cards[i], items[i], COLOR_TEXT);
        lv_obj_center(s_labels[i]);
    }
    footer_create("↑↓ 选择 · 确定进入 · 长按确定返回");
    feature_menu_refresh();
}

static int history_window_start(void)
{
    if(s_selected < 4) return 0;
    int start = s_selected - 3;
    int maximum = (int)s_history_count - 4;
    return start < maximum ? start : maximum;
}

static void history_item_text(size_t index, char *output, size_t capacity)
{
    const char *date = "";
    const char *title = "";
    date = s_history_items[index].created_at;
    title = s_history_items[index].question;
    char short_date[17] = {0};
    strlcpy(short_date, date, sizeof(short_date));
    snprintf(output, capacity, "%s  %s", short_date, title);
}

static void history_refresh(void)
{
    int start = history_window_start();
    for(int slot = 0; slot < 4; slot++) {
        int index = start + slot;
        if(index < (int)s_history_count) {
            char text[192];
            history_item_text((size_t)index, text, sizeof(text));
            lv_label_set_text(s_labels[slot], text);
            lv_obj_remove_flag(s_cards[slot], LV_OBJ_FLAG_HIDDEN);
            set_card_selected(s_cards[slot], index == s_selected);
        }
        else lv_obj_add_flag(s_cards[slot], LV_OBJ_FLAG_HIDDEN);
    }
}

static void show_history_list(void)
{
    s_view = VIEW_HISTORY_LIST;
    s_selected = 0;
    new_screen(COLOR_BG);
    char title[48];
    snprintf(title, sizeof(title), "%s · 历史", feature_name(s_feature));
    title_create(title);
    for(int i = 0; i < 4; i++) {
        s_cards[i] = card_create(8, 48 + i * 57, 224, 49);
        s_labels[i] = label_create(s_cards[i], "", COLOR_TEXT);
        lv_obj_set_width(s_labels[i], 202);
        lv_label_set_long_mode(s_labels[i], LV_LABEL_LONG_DOT);
        lv_obj_center(s_labels[i]);
    }
    footer_create("↑↓ 选择 · 确定查看 · 长按确定返回");
    history_refresh();
}

static void queue_history_list(feature_t feature)
{
    app_command_t command = {.type = COMMAND_HISTORY_LIST, .feature = feature};
    if(xQueueSend(s_commands, &command, 0) == pdTRUE) show_loading("正在读取历史记录");
}

static int report_window_start(void)
{
    if(s_selected < 4) return 0;
    int start = s_selected - 3;
    int maximum = (int)s_report_count - 4;
    return start < maximum ? start : maximum;
}

static void reports_refresh(void)
{
    int start = report_window_start();
    for(int slot = 0; slot < 4; slot++) {
        int index = start + slot;
        bool visible = index < (int)s_report_count;
        if(visible) {
            lv_label_set_text(s_labels[slot], s_reports[index].label);
            lv_obj_remove_flag(s_cards[slot], LV_OBJ_FLAG_HIDDEN);
            set_card_selected(s_cards[slot], index == s_selected);
        }
        else lv_obj_add_flag(s_cards[slot], LV_OBJ_FLAG_HIDDEN);
    }
}

static void show_reports(bool mirror)
{
    if(!s_report_count) {
        show_status("没有可选报告", "账号内没有已完成的紫微本命报告。", COLOR_BAD);
        footer_create("确定返回");
        return;
    }
    s_view = mirror ? VIEW_REPORTS_MIRROR : VIEW_REPORTS_DAILY;
    s_selected = 0;
    new_screen(COLOR_BG);
    title_create(mirror ? "镜像星河 · 选择报告" : "日签 · 选择紫微报告");
    for(int i = 0; i < 4; i++) {
        s_cards[i] = card_create(8, 48 + i * 57, 224, 49);
        s_labels[i] = label_create(s_cards[i], "", COLOR_TEXT);
        lv_obj_set_width(s_labels[i], 202);
        lv_label_set_long_mode(s_labels[i], LV_LABEL_LONG_DOT);
        lv_obj_center(s_labels[i]);
    }
    footer_create("↑↓ 选择 · 确定继续 · 长按确定返回");
    reports_refresh();
}

static void mirror_type_refresh(void)
{
    for(int i = 0; i < 2; i++) set_card_selected(s_cards[i], i == s_selected);
}

static void show_mirror_type(void)
{
    s_view = VIEW_MIRROR_TYPE;
    s_selected = 0;
    new_screen(COLOR_BG);
    title_create("想与谁对话？");
    const char *types[] = {"过去的自己", "未来的自己"};
    for(int i = 0; i < 2; i++) {
        s_cards[i] = card_create(18, 80 + i * 86, 204, 66);
        s_labels[i] = label_create(s_cards[i], types[i], COLOR_TEXT);
        lv_obj_center(s_labels[i]);
    }
    footer_create("↑↓ 选择 · 确定进入 · 长按确定返回");
    mirror_type_refresh();
}

static const char *input_title(stariver_query_kind_t kind)
{
    if(kind == STARIVER_QUERY_MEIHUA) return "梅花易数 · 所占何事";
    if(kind == STARIVER_QUERY_LUOGUA) return "星河落卦 · 眼下处境";
    return kind == STARIVER_QUERY_MIRROR_FUTURE ? "对未来的自己说" : "对过去的自己说";
}

static void voice_refresh(void)
{
    if(!s_voice_body) return;
    const char *message = "";
    uint32_t color = COLOR_TEXT;
    switch(s_voice_state) {
        case VOICE_READY:
            message = passport_asr_is_configured() ?
                      "按确定开始说话\n\n录音最长 30 秒\n下键返回首页" :
                      "尚未配置硅基流动 API Key\n\n请重新生成并刷写固件";
            color = passport_asr_is_configured() ? COLOR_ACCENT : COLOR_BAD;
            break;
        case VOICE_CONNECTING:
            message = "正在连接语音服务…\n\n连接成功后自动开始收音\n下键取消";
            color = COLOR_ACCENT;
            break;
        case VOICE_RECORDING:
            message = "正在聆听…\n\n请自然说出你的问题\n\n确定：结束并识别\n下键：取消";
            color = COLOR_GOOD;
            break;
        case VOICE_RECOGNIZING:
            message = "录音完成\n\n正在识别文字…\n下键取消";
            color = COLOR_ACCENT;
            break;
        case VOICE_PREVIEW:
            message = s_voice_text;
            color = COLOR_TEXT;
            break;
        case VOICE_ERROR:
            message = s_voice_error;
            color = COLOR_BAD;
            break;
        case VOICE_CANCELING:
            message = "正在取消…";
            color = COLOR_MUTED;
            break;
    }
    lv_label_set_text(s_voice_body, message);
    lv_obj_set_style_text_color(s_voice_body, lv_color_hex(color), 0);
    if(s_footer) {
        if(s_voice_state == VOICE_PREVIEW) lv_label_set_text(s_footer, "确定发送 · 上键重录 · 下键取消");
        else if(s_voice_state == VOICE_ERROR) lv_label_set_text(s_footer, "确定重试 · 下键返回首页");
        else lv_label_set_text(s_footer, "语音仅用于本次识别，不保存在设备");
    }
}

static void show_input(stariver_query_kind_t kind)
{
    s_view = VIEW_INPUT;
    s_input_kind = kind;
    s_voice_state = VOICE_READY;
    s_voice_stop = false;
    s_voice_cancel = false;
    s_voice_text[0] = s_voice_error[0] = '\0';
    new_screen(COLOR_BG);
    title_create(input_title(kind));
    lv_obj_t *panel = card_create(10, 48, 220, 226);
    s_voice_body = label_create(panel, "", COLOR_TEXT);
    lv_obj_set_width(s_voice_body, 194);
    lv_label_set_long_mode(s_voice_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_voice_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_voice_body);
    footer_create("");
    voice_refresh();
}

static void voice_progress(passport_asr_progress_t progress, void *user)
{
    (void)user;
    if(!bsp_lvgl_lock(1000)) return;
    if(s_view == VIEW_INPUT && !s_voice_cancel) {
        s_voice_state = progress == PASSPORT_ASR_RECORDING ? VOICE_RECORDING :
                        progress == PASSPORT_ASR_RECOGNIZING ? VOICE_RECOGNIZING :
                        VOICE_CONNECTING;
        voice_refresh();
    }
    bsp_lvgl_unlock();
}

static void voice_task(void *arg)
{
    (void)arg;
    esp_err_t err = passport_asr_transcribe(&s_voice_stop, &s_voice_cancel,
                                            voice_progress, NULL,
                                            s_voice_text, sizeof(s_voice_text),
                                            s_voice_error, sizeof(s_voice_error));
    if(bsp_lvgl_lock(1000)) {
        s_voice_task = NULL;
        if(s_view == VIEW_INPUT) {
            if(s_voice_cancel) show_home();
            else {
                s_voice_state = err == ESP_OK ? VOICE_PREVIEW : VOICE_ERROR;
                voice_refresh();
            }
        }
        bsp_lvgl_unlock();
    }
    vTaskDelete(NULL);
}

static void voice_start(void)
{
    if(s_voice_task || !passport_asr_is_configured()) return;
    s_voice_stop = false;
    s_voice_cancel = false;
    s_voice_text[0] = s_voice_error[0] = '\0';
    s_voice_state = VOICE_CONNECTING;
    voice_refresh();
    if(xTaskCreate(voice_task, "passport_asr", 10240, NULL, 6, &s_voice_task) != pdPASS) {
        s_voice_task = NULL;
        strlcpy(s_voice_error, "无法启动语音任务，请重试", sizeof(s_voice_error));
        s_voice_state = VOICE_ERROR;
        voice_refresh();
    }
}

static void show_loading(const char *operation)
{
    s_view = VIEW_LOADING;
    new_screen(COLOR_BG);
    title_create("星河流转中…");
    lv_obj_t *panel = card_create(18, 92, 204, 105);
    lv_obj_t *text = label_create(panel, operation, COLOR_ACCENT);
    lv_obj_set_width(text, 180);
    lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(text);
    footer_create("生成可能需要约两分钟，请保持联网");
}

static void show_result(const char *title, const char *answer, bool error)
{
    s_result_returns_history = false;
    s_view = VIEW_RESULT;
    new_screen(COLOR_BG);
    title_create(title);
    s_scroll = lv_obj_create(s_screen);
    lv_obj_set_pos(s_scroll, 7, 43);
    lv_obj_set_size(s_scroll, 226, 240);
    lv_obj_set_style_radius(s_scroll, 10, 0);
    lv_obj_set_style_bg_color(s_scroll, lv_color_hex(COLOR_CARD), 0);
    lv_obj_set_style_border_color(s_scroll, lv_color_hex(error ? COLOR_BAD : COLOR_SELECTED), 0);
    lv_obj_set_style_border_width(s_scroll, 2, 0);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
    lv_obj_t *body = label_create(s_scroll, answer, error ? COLOR_BAD : COLOR_TEXT);
    lv_obj_set_width(body, 198);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_align(body, LV_ALIGN_TOP_LEFT, 0, 0);
    footer_create("↑↓ 滚动 · 确定返回首页");
}

static void show_history_result(const char *title, const char *answer)
{
    show_result(title, answer, false);
    s_result_returns_history = true;
    lv_label_set_text(s_footer, "↑↓ 滚动 · 确定返回历史");
}

static void show_daily_page(const stariver_daily_sign_t *sign, const char *title,
                            const char *footer, bool returns_history)
{
    s_daily_returns_history = returns_history;
    s_view = VIEW_DAILY;
    new_screen(0x3A1760);
    title_create(title);
    lv_obj_t *card = card_create(8, 42, 224, 241);
    lv_obj_add_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(card, LV_DIR_VER);
    s_scroll = card;
    lv_obj_set_style_bg_color(card, lv_color_hex(0xF8F2E4), 0);
    lv_obj_set_style_border_color(card, lv_color_hex(COLOR_ACCENT), 0);

    lv_obj_t *keyword = label_create(card, sign->keyword, 0x5B217A);
    lv_obj_set_width(keyword, 194);
    lv_obj_set_style_text_align(keyword, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(keyword, LV_ALIGN_TOP_MID, 0, 3);

    char score[48];
    snprintf(score, sizeof(score), "今日能量 %d · 幸运数字 %d", sign->score, sign->lucky_number);
    lv_obj_t *score_label = label_create(card, score, 0x9A5B00);
    lv_obj_align(score_label, LV_ALIGN_TOP_MID, 0, 29);

    char content[1536];
    snprintf(content, sizeof(content),
             "%s\n\n宜：%s\n忌：%s\n幸运色：%s\n\n%s",
             sign->main_star, sign->dos, sign->donts, sign->lucky_color, sign->advice);
    lv_obj_t *body = label_create(card, content, 0x2F2340);
    lv_obj_set_width(body, 194);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 56);
    footer_create(footer);
}

static void queue_daily(const char *report_id)
{
    app_command_t command = {.type = COMMAND_DAILY};
    strlcpy(command.report_id, report_id, sizeof(command.report_id));
    xQueueSend(s_commands, &command, 0);
    show_loading("正在检查今天是否已有日签");
}

static size_t count_cjk_characters(const char *text)
{
    size_t count = 0;
    const unsigned char *p = (const unsigned char *)text;
    while(*p) {
        uint32_t codepoint = 0;
        size_t bytes = 1;
        if((*p & 0x80) == 0) codepoint = *p;
        else if((*p & 0xE0) == 0xC0 && p[1]) {
            codepoint = ((uint32_t)(p[0] & 0x1F) << 6) | (p[1] & 0x3F);
            bytes = 2;
        }
        else if((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
            codepoint = ((uint32_t)(p[0] & 0x0F) << 12) |
                        ((uint32_t)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            bytes = 3;
        }
        else if((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) {
            codepoint = ((uint32_t)(p[0] & 0x07) << 18) |
                        ((uint32_t)(p[1] & 0x3F) << 12) |
                        ((uint32_t)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            bytes = 4;
        }
        if((codepoint >= 0x3400 && codepoint <= 0x9FFF) ||
           (codepoint >= 0xF900 && codepoint <= 0xFAFF) ||
           (codepoint >= 0x20000 && codepoint <= 0x323AF)) count++;
        p += bytes;
    }
    return count;
}

static void submit_question_text(const char *question)
{
    if(!question || !question[0]) return;
    if(s_input_kind == STARIVER_QUERY_LUOGUA) {
        size_t count = count_cjk_characters(question);
        if(count < 20) {
            snprintf(s_voice_error, sizeof(s_voice_error),
                     "星河落卦需要更完整的处境描述\n\n至少 20 个中文字\n本次识别到 %u 个\n\n请按确定重新说",
                     (unsigned)count);
            s_voice_state = VOICE_ERROR;
            voice_refresh();
            return;
        }
    }
    app_command_t command = {.type = COMMAND_ASK, .kind = s_input_kind};
    strlcpy(command.question, question, sizeof(command.question));
    strlcpy(command.report_id, s_mirror_report_id, sizeof(command.report_id));
    if(xQueueSend(s_commands, &command, 0) == pdTRUE) show_loading("正在接收渡星河的回答");
}

static void handle_home(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event == BSP_BTN_LONG && button == BSP_BTN_DOWN) {
        show_status("重新配网", "正在清除旧 Wi-Fi 并重启…", COLOR_ACCENT);
        passport_wifi_reset_credentials();
        return;
    }
    if(event != BSP_BTN_CLICK) return;
    if(button == BSP_BTN_UP) s_selected = (s_selected + 3) % 4;
    else if(button == BSP_BTN_DOWN) s_selected = (s_selected + 1) % 4;
    else if(button == BSP_BTN_OK) {
        if((feature_t)s_selected == FEATURE_MIRROR) show_reports(true);
        else show_feature_menu((feature_t)s_selected);
        return;
    }
    home_refresh();
}

static void handle_feature_menu(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event == BSP_BTN_LONG && button == BSP_BTN_OK) { show_home(); return; }
    if(event != BSP_BTN_CLICK) return;
    if(button == BSP_BTN_UP || button == BSP_BTN_DOWN) s_selected = 1 - s_selected;
    else if(button == BSP_BTN_OK) {
        if(s_selected == 0) queue_history_list(s_feature);
        else if(s_feature == FEATURE_DAILY) show_reports(false);
        else if(s_feature == FEATURE_MEIHUA) show_input(STARIVER_QUERY_MEIHUA);
        else if(s_feature == FEATURE_LUOGUA) show_input(STARIVER_QUERY_LUOGUA);
        return;
    }
    feature_menu_refresh();
}

static void handle_history_list(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event == BSP_BTN_LONG && button == BSP_BTN_OK) { show_feature_menu(s_feature); return; }
    if(event != BSP_BTN_CLICK || !s_history_count) return;
    if(button == BSP_BTN_UP) s_selected = (s_selected + (int)s_history_count - 1) % (int)s_history_count;
    else if(button == BSP_BTN_DOWN) s_selected = (s_selected + 1) % (int)s_history_count;
    else if(button == BSP_BTN_OK) {
        if(s_feature == FEATURE_DAILY) {
            show_daily_page(s_history_items[s_selected].daily_sign, "历史星河日签",
                            "↑↓ 滚动 · 确定返回历史", true);
        }
        else {
            app_command_t command = {
                .type = COMMAND_HISTORY_SHOW,
                .feature = s_feature,
                .history_index = s_selected,
            };
            if(xQueueSend(s_commands, &command, 0) == pdTRUE) show_loading("正在打开历史记录");
        }
        return;
    }
    history_refresh();
}

static void handle_reports(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event == BSP_BTN_LONG && button == BSP_BTN_OK) { show_home(); return; }
    if(event != BSP_BTN_CLICK) return;
    if(button == BSP_BTN_UP) s_selected = (s_selected + (int)s_report_count - 1) % (int)s_report_count;
    else if(button == BSP_BTN_DOWN) s_selected = (s_selected + 1) % (int)s_report_count;
    else if(button == BSP_BTN_OK) {
        if(s_view == VIEW_REPORTS_DAILY) queue_daily(s_reports[s_selected].id);
        else {
            strlcpy(s_mirror_report_id, s_reports[s_selected].id, sizeof(s_mirror_report_id));
            show_mirror_type();
        }
        return;
    }
    reports_refresh();
}

static void handle_mirror_type(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event == BSP_BTN_LONG && button == BSP_BTN_OK) { show_home(); return; }
    if(event != BSP_BTN_CLICK) return;
    if(button == BSP_BTN_UP || button == BSP_BTN_DOWN) s_selected = 1 - s_selected;
    else if(button == BSP_BTN_OK) {
        show_input(s_selected ? STARIVER_QUERY_MIRROR_FUTURE : STARIVER_QUERY_MIRROR_PAST);
        return;
    }
    mirror_type_refresh();
}

static void handle_input(bsp_btn_t button, bsp_btn_ev_t event)
{
    if(event != BSP_BTN_CLICK) return;
    if(s_voice_state == VOICE_READY || s_voice_state == VOICE_ERROR) {
        if(button == BSP_BTN_OK) voice_start();
        else if(button == BSP_BTN_DOWN) show_home();
    }
    else if(s_voice_state == VOICE_CONNECTING || s_voice_state == VOICE_RECOGNIZING) {
        if(button == BSP_BTN_DOWN) {
            s_voice_cancel = true;
            s_voice_state = VOICE_CANCELING;
            voice_refresh();
        }
    }
    else if(s_voice_state == VOICE_RECORDING) {
        if(button == BSP_BTN_OK) s_voice_stop = true;
        else if(button == BSP_BTN_DOWN) {
            s_voice_cancel = true;
            s_voice_state = VOICE_CANCELING;
            voice_refresh();
        }
    }
    else if(s_voice_state == VOICE_PREVIEW) {
        if(button == BSP_BTN_OK) submit_question_text(s_voice_text);
        else if(button == BSP_BTN_UP) voice_start();
        else if(button == BSP_BTN_DOWN) show_home();
    }
}

static void on_button(bsp_btn_t button, bsp_btn_ev_t event, void *user)
{
    (void)user;
    if(!bsp_lvgl_lock(300)) return;
    if(s_view == VIEW_HOME) handle_home(button, event);
    else if(s_view == VIEW_FEATURE_MENU) handle_feature_menu(button, event);
    else if(s_view == VIEW_HISTORY_LIST) handle_history_list(button, event);
    else if(s_view == VIEW_REPORTS_DAILY || s_view == VIEW_REPORTS_MIRROR) handle_reports(button, event);
    else if(s_view == VIEW_MIRROR_TYPE) handle_mirror_type(button, event);
    else if(s_view == VIEW_INPUT) handle_input(button, event);
    else if(s_view == VIEW_RESULT && event == BSP_BTN_CLICK) {
        if(button == BSP_BTN_UP && s_scroll) lv_obj_scroll_by(s_scroll, 0, 55, LV_ANIM_ON);
        else if(button == BSP_BTN_DOWN && s_scroll) lv_obj_scroll_by(s_scroll, 0, -55, LV_ANIM_ON);
        else if(button == BSP_BTN_OK) {
            if(s_result_returns_history) show_history_list();
            else show_home();
        }
    }
    else if(s_view == VIEW_DAILY && event == BSP_BTN_CLICK) {
        if(button == BSP_BTN_UP && s_scroll) lv_obj_scroll_by(s_scroll, 0, 55, LV_ANIM_ON);
        else if(button == BSP_BTN_DOWN && s_scroll) lv_obj_scroll_by(s_scroll, 0, -55, LV_ANIM_ON);
        else if(button == BSP_BTN_OK) {
            if(s_daily_returns_history) show_history_list();
            else show_home();
        }
    }
    else if(s_view == VIEW_STATUS && event == BSP_BTN_CLICK && button == BSP_BTN_OK) {
        show_home();
    }
    bsp_lvgl_unlock();
}

static void wifi_status(passport_wifi_state_t state, void *user)
{
    (void)user;
    if(!bsp_lvgl_lock(1000)) return;
    if(state == PASSPORT_WIFI_CONNECTING) show_status("连接网络", "正在连接已保存的 2.4GHz Wi-Fi…", COLOR_ACCENT);
    else if(state == PASSPORT_WIFI_ONLINE) show_status("网络已连接", "正在同步紫微本命报告列表…", COLOR_GOOD);
    else if(state == PASSPORT_WIFI_FAILED) show_status("Wi-Fi 连接失败", "即将开启工牌配网热点。", COLOR_BAD);
    else if(state == PASSPORT_WIFI_SETUP) {
        s_view = VIEW_SETUP;
        show_status("首次配网", "1. 手机连接开放热点\nAI-Passport-Setup\n\n2. 配网页会自动弹出\n\n3. 填写 Wi-Fi、Token\n和语音 API Key", COLOR_TEXT);
        s_view = VIEW_SETUP;
    }
    bsp_lvgl_unlock();
}

static void sync_china_time(void)
{
    setenv("TZ", "CST-8", 1);
    tzset();
    time_t now = time(NULL);
    if(now > 1700000000) ESP_LOGI(TAG, "China Standard Time synchronized");
    else ESP_LOGW(TAG, "Time sync unavailable; daily history will remain the source of truth");
}

static stariver_history_kind_t server_history_kind(feature_t feature)
{
    if(feature == FEATURE_DAILY) return STARIVER_HISTORY_DAILY;
    if(feature == FEATURE_MEIHUA) return STARIVER_HISTORY_MEIHUA;
    return STARIVER_HISTORY_LUOGUA;
}

static void worker_task(void *arg)
{
    (void)arg;
    esp_err_t err = passport_wifi_connect(wifi_status, NULL);
    if(err != ESP_OK || !passport_wifi_is_online()) {
        ESP_LOGW(TAG, "Waiting in setup mode");
        vTaskDelete(NULL);
        return;
    }
    sync_china_time();
    const char *token = passport_wifi_stariver_token();
    if(!token || !token[0]) {
        if(bsp_lvgl_lock(1000)) {
            show_result("缺少凭据", "请长按下键重新配网，并在配置页填写 Stariver Token。", true);
            bsp_lvgl_unlock();
        }
        vTaskDelete(NULL);
        return;
    }
    err = stariver_list_ziwei_reports(token, s_reports, STARIVER_MAX_REPORTS, &s_report_count);
    if(bsp_lvgl_lock(1000)) {
        if(err == ESP_OK) show_home();
        else show_result("报告同步失败", esp_err_to_name(err), true);
        bsp_lvgl_unlock();
    }

    app_command_t command;
    while(xQueueReceive(s_commands, &command, portMAX_DELAY) == pdTRUE) {
        if(command.type == COMMAND_DAILY) {
            stariver_daily_sign_t sign;
            bool reused = false;
            err = stariver_daily_sign_today(token, command.report_id, &sign, &reused);
            if(bsp_lvgl_lock(1000)) {
                if(err == ESP_OK) show_daily_page(
                    &sign, "今日星河日签",
                    reused ? "今天已抽过 · 已直接打开 · 确定返回" : "↑↓ 滚动 · 确定返回首页",
                    false);
                else show_result("日签生成失败", esp_err_to_name(err), true);
                bsp_lvgl_unlock();
            }
        }
        else if(command.type == COMMAND_HISTORY_LIST) {
            release_history();
            s_feature = command.feature;
            s_history_items = calloc(STARIVER_MAX_HISTORY, sizeof(*s_history_items));
            err = s_history_items ?
                  stariver_history_list(token, server_history_kind(command.feature),
                                        s_history_items, STARIVER_MAX_HISTORY,
                                        &s_history_count) : ESP_ERR_NO_MEM;
            if(bsp_lvgl_lock(1000)) {
                if(err == ESP_OK && s_history_count) show_history_list();
                else if(err == ESP_ERR_NOT_FOUND || (err == ESP_OK && !s_history_count)) {
                    show_result("暂无历史记录", "还没有保存的记录。\n\n请返回后选择重新开始。", false);
                }
                else show_result("历史读取失败", esp_err_to_name(err), true);
                bsp_lvgl_unlock();
            }
        }
        else if(command.type == COMMAND_HISTORY_SHOW) {
            char *answer = calloc(1, 16384);
            if(!answer) err = ESP_ERR_NO_MEM;
            else if(!s_history_items || command.history_index < 0 ||
                    command.history_index >= (int)s_history_count) err = ESP_ERR_INVALID_ARG;
            else err = stariver_history_detail(token, server_history_kind(command.feature),
                                               s_history_items[command.history_index].id,
                                               answer, 16384);
            if(bsp_lvgl_lock(1000)) {
                if(err == ESP_OK) show_history_result(feature_name(command.feature), answer);
                else show_result("历史读取失败", esp_err_to_name(err), true);
                bsp_lvgl_unlock();
            }
            free(answer);
        }
        else {
            char *answer = calloc(1, 16384);
            if(!answer) err = ESP_ERR_NO_MEM;
            else err = stariver_ask(token, command.kind, command.report_id,
                                    command.question, answer, 16384);
            if(bsp_lvgl_lock(1000)) {
                const char *title = command.kind == STARIVER_QUERY_MEIHUA ? "梅花易数" :
                                    command.kind == STARIVER_QUERY_LUOGUA ? "星河落卦" : "镜像星河";
                if(err == ESP_OK) show_result(title, answer, false);
                else show_result("请求失败", esp_err_to_name(err), true);
                bsp_lvgl_unlock();
            }
            free(answer);
        }
    }
}

esp_err_t passport_app_start(void)
{
    s_commands = xQueueCreate(2, sizeof(app_command_t));
    if(!s_commands) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_ERROR(bsp_button_init(on_button, NULL), TAG, "button init failed");
    if(bsp_lvgl_lock(1000)) {
        show_status("渡星河", "AI 工牌正在启动…", COLOR_ACCENT);
        bsp_lvgl_unlock();
    }
    if(xTaskCreate(worker_task, "stariver_worker", 10240, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    if(xTaskCreate(battery_task, "battery", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Battery task could not start");
    }
    return ESP_OK;
}

#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STARIVER_MAX_REPORTS 12
#define STARIVER_MAX_HISTORY 12

typedef struct {
    char id[48];
    char label[72];
} stariver_report_t;

typedef struct {
    char keyword[32];
    char main_star[512];
    char advice[512];
    char lucky_color[32];
    char dos[96];
    char donts[96];
    int score;
    int lucky_number;
} stariver_daily_sign_t;

typedef enum {
    STARIVER_QUERY_MEIHUA,
    STARIVER_QUERY_LUOGUA,
    STARIVER_QUERY_MIRROR_PAST,
    STARIVER_QUERY_MIRROR_FUTURE,
} stariver_query_kind_t;

typedef enum {
    STARIVER_HISTORY_DAILY,
    STARIVER_HISTORY_MEIHUA,
    STARIVER_HISTORY_LUOGUA,
} stariver_history_kind_t;

typedef struct {
    char id[64];
    char question[144];
    char created_at[32];
    char report_id[48];
    stariver_daily_sign_t *daily_sign;
} stariver_history_item_t;

esp_err_t stariver_list_ziwei_reports(const char *token,
                                     stariver_report_t *reports,
                                     size_t capacity,
                                     size_t *count);
esp_err_t stariver_daily_sign(const char *token, const char *report_id,
                              stariver_daily_sign_t *sign);
esp_err_t stariver_daily_sign_today(const char *token, const char *report_id,
                                    stariver_daily_sign_t *sign, bool *reused);
esp_err_t stariver_history_list(const char *token, stariver_history_kind_t kind,
                                stariver_history_item_t *items, size_t capacity,
                                size_t *count);
void stariver_history_items_clear(stariver_history_item_t *items, size_t count);
esp_err_t stariver_history_detail(const char *token, stariver_history_kind_t kind,
                                  const char *history_id, char *answer,
                                  size_t answer_capacity);
esp_err_t stariver_ask(const char *token, stariver_query_kind_t kind,
                       const char *report_id, const char *question,
                       char *answer, size_t answer_capacity);

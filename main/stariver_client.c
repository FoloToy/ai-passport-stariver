#include "stariver_client.h"
#include "stariver_result.h"

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STARIVER_API "https://api.stariver.me"

static const char *TAG = "stariver";

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
    bool truncated;
} body_buffer_t;

typedef struct {
    char *line;
    size_t line_capacity;
    size_t line_length;
    char event[24];
    char *answer;
    size_t answer_capacity;
    size_t answer_length;
    bool truncated;
    bool completed;
    bool ignore_chunks;
    char last_event_id[32];
} sse_buffer_t;

static void append_text(char *dst, size_t capacity, size_t *length, const char *text, bool *truncated)
{
    if(!text || !text[0] || capacity == 0) return;
    size_t available = capacity - 1 - *length;
    size_t wanted = strlen(text);
    size_t copy = wanted < available ? wanted : available;
    if(copy) memcpy(dst + *length, text, copy);
    *length += copy;
    dst[*length] = '\0';
    if(copy < wanted && truncated) *truncated = true;
}

static esp_err_t body_event(esp_http_client_event_t *event)
{
    body_buffer_t *buffer = (body_buffer_t *)event->user_data;
    if(event->event_id == HTTP_EVENT_ON_DATA && buffer && event->data_len > 0) {
        size_t available = buffer->capacity - 1 - buffer->length;
        size_t copy = (size_t)event->data_len < available ? (size_t)event->data_len : available;
        if(copy) memcpy(buffer->data + buffer->length, event->data, copy);
        buffer->length += copy;
        buffer->data[buffer->length] = '\0';
        if(copy < (size_t)event->data_len) buffer->truncated = true;
    }
    return ESP_OK;
}

static void sse_process_data(sse_buffer_t *sse, const char *data)
{
    if(!strcmp(data, "[DONE]")) {
        sse->completed = true;
        return;
    }
    if(!strcmp(sse->event, "result") && sse->answer_length == 0) {
        char *formatted = calloc(1, sse->answer_capacity);
        if(formatted && stariver_result_format_json(data, formatted, sse->answer_capacity)) {
            append_text(sse->answer, sse->answer_capacity, &sse->answer_length,
                        formatted, &sse->truncated);
            free(formatted);
            return;
        }
        free(formatted);
    }
    cJSON *json = cJSON_Parse(data);
    if(!json) {
        append_text(sse->answer, sse->answer_capacity, &sse->answer_length, data, &sse->truncated);
        return;
    }
    const cJSON *chunk = cJSON_GetObjectItemCaseSensitive(json, "chunk");
    if(cJSON_IsString(chunk) && !sse->ignore_chunks) {
        append_text(sse->answer, sse->answer_capacity, &sse->answer_length,
                    chunk->valuestring, &sse->truncated);
    }
    cJSON_Delete(json);
}

static void sse_process_line(sse_buffer_t *sse)
{
    sse->line[sse->line_length] = '\0';
    if(sse->line_length == 0) {
        sse->event[0] = '\0';
    }
    else if(!strncmp(sse->line, "event:", 6)) {
        const char *value = sse->line + 6;
        while(*value == ' ') value++;
        strlcpy(sse->event, value, sizeof(sse->event));
    }
    else if(!strncmp(sse->line, "id:", 3)) {
        const char *value = sse->line + 3;
        while(*value == ' ') value++;
        strlcpy(sse->last_event_id, value, sizeof(sse->last_event_id));
    }
    else if(!strncmp(sse->line, "data:", 5)) {
        const char *value = sse->line + 5;
        while(*value == ' ') value++;
        sse_process_data(sse, value);
    }
    sse->line_length = 0;
}

static esp_err_t sse_event(esp_http_client_event_t *event)
{
    sse_buffer_t *sse = (sse_buffer_t *)event->user_data;
    if(event->event_id != HTTP_EVENT_ON_DATA || !sse) return ESP_OK;
    const char *data = (const char *)event->data;
    for(int i = 0; i < event->data_len; i++) {
        char ch = data[i];
        if(ch == '\n') sse_process_line(sse);
        else if(ch != '\r') {
            if(sse->line_length + 1 < sse->line_capacity) sse->line[sse->line_length++] = ch;
            else sse->truncated = true;
        }
    }
    return ESP_OK;
}

static esp_err_t perform(const char *token, const char *path, esp_http_client_method_t method,
                         const char *post_body,
                         esp_err_t (*event_handler)(esp_http_client_event_t *event),
                         void *user_data, bool sse, const char *last_event_id)
{
    if(!token || !token[0]) return ESP_ERR_INVALID_STATE;
    char url[192];
    snprintf(url, sizeof(url), STARIVER_API "%s", path);
    esp_http_client_config_t config = {
        .url = url,
        .event_handler = event_handler,
        .user_data = user_data,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = sse ? 120000 : 30000,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .disable_auto_redirect = false,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if(!client) return ESP_ERR_NO_MEM;
    esp_http_client_set_method(client, method);
    char auth[544];
    snprintf(auth, sizeof(auth), "Bearer %s", token);
    esp_http_client_set_header(client, "Authorization", auth);
    esp_http_client_set_header(client, "User-Agent", "stariver-cli/0.2.8 ai-passport/1.0");
    esp_http_client_set_header(client, "Referer", "https://stariver.me/");
    if(sse) esp_http_client_set_header(client, "Accept", "text/event-stream");
    if(last_event_id && last_event_id[0]) {
        esp_http_client_set_header(client, "Last-Event-ID", last_event_id);
    }
    if(post_body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, post_body, (int)strlen(post_body));
    }
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    memset(auth, 0, sizeof(auth));
    esp_http_client_cleanup(client);
    if(err != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", path, esp_err_to_name(err));
        return err;
    }
    if(status < 200 || status >= 300) {
        ESP_LOGE(TAG, "%s returned HTTP %d", path, status);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t request_json(const char *token, const char *path, esp_http_client_method_t method,
                              const char *post_body, char *response, size_t capacity)
{
    body_buffer_t buffer = {.data = response, .capacity = capacity};
    response[0] = '\0';
    esp_err_t err = perform(token, path, method, post_body, body_event, &buffer, false, NULL);
    if(err == ESP_OK && buffer.truncated) {
        ESP_LOGE(TAG, "%s response exceeded %u bytes", path, (unsigned)capacity);
        return ESP_ERR_NO_MEM;
    }
    return err;
}

static const char *json_string(const cJSON *object, const char *name)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(item) ? item->valuestring : "";
}

static const char *daily_report_id(const cJSON *record)
{
    static const char *fields[] = {
        "report_id", "reportId", "ziwei_report_id", "ziweiReportId", "source_report_id"
    };
    for(size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        const char *value = json_string(record, fields[i]);
        if(value[0]) return value;
    }
    const cJSON *report = cJSON_GetObjectItemCaseSensitive(record, "report");
    if(cJSON_IsObject(report)) {
        const char *value = json_string(report, "task_id");
        if(!value[0]) value = json_string(report, "id");
        if(!value[0]) value = json_string(report, "_id");
        return value;
    }
    return "";
}

static void make_uuid(char output[37])
{
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    snprintf(output, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
             bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
}

esp_err_t stariver_list_ziwei_reports(const char *token, stariver_report_t *reports,
                                     size_t capacity, size_t *count)
{
    if(!reports || !count || capacity == 0) return ESP_ERR_INVALID_ARG;
    *count = 0;
    const size_t response_capacity = 16384;
    char *response = calloc(1, response_capacity);
    if(!response) return ESP_ERR_NO_MEM;
    esp_err_t err = request_json(token, "/api/report/query", HTTP_METHOD_GET,
                                 NULL, response, response_capacity);
    if(err != ESP_OK) { free(response); return err; }
    cJSON *root = cJSON_Parse(response);
    free(response);
    if(!root) return ESP_ERR_INVALID_RESPONSE;
    cJSON *rows = cJSON_IsArray(root) ? root : cJSON_GetObjectItemCaseSensitive(root, "reports");
    if(!cJSON_IsArray(rows)) rows = cJSON_GetObjectItemCaseSensitive(root, "data");
    if(!cJSON_IsArray(rows)) { cJSON_Delete(root); return ESP_ERR_INVALID_RESPONSE; }

    cJSON *row;
    cJSON_ArrayForEach(row, rows) {
        if(*count >= capacity) break;
        if(strcmp(json_string(row, "report_type"), "ziwei") ||
           strcmp(json_string(row, "sub_report_type"), "main") ||
           strcmp(json_string(row, "status"), "completed")) continue;
        const char *id = json_string(row, "report_id");
        if(!id[0]) id = json_string(row, "task_id");
        if(!id[0]) continue;
        stariver_report_t *report = &reports[(*count)++];
        strlcpy(report->id, id, sizeof(report->id));
        const char *name = json_string(row, "name");
        if(!name[0]) name = json_string(row, "comment");
        const char *birthday = json_string(row, "birthday");
        const char *sex = json_string(row, "sex");
        if(name[0]) snprintf(report->label, sizeof(report->label), "%s · %s", name, birthday);
        else snprintf(report->label, sizeof(report->label), "%s · %s", birthday, sex);
    }
    cJSON_Delete(root);
    return *count ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static void join_string_array(const cJSON *array, char *output, size_t capacity)
{
    output[0] = '\0';
    size_t length = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, array) {
        if(!cJSON_IsString(item)) continue;
        if(length) append_text(output, capacity, &length, " · ", NULL);
        append_text(output, capacity, &length, item->valuestring, NULL);
    }
}

static bool parse_daily_result(const cJSON *result, stariver_daily_sign_t *sign)
{
    if(!cJSON_IsObject(result) || !sign) return false;
    memset(sign, 0, sizeof(*sign));
    strlcpy(sign->keyword, json_string(result, "keyword"), sizeof(sign->keyword));
    strlcpy(sign->main_star, json_string(result, "main_star"), sizeof(sign->main_star));
    strlcpy(sign->advice, json_string(result, "advice"), sizeof(sign->advice));
    const cJSON *score = cJSON_GetObjectItemCaseSensitive(result, "score");
    const cJSON *number = cJSON_GetObjectItemCaseSensitive(result, "lucky_number");
    sign->score = cJSON_IsNumber(score) ? score->valueint : 0;
    sign->lucky_number = cJSON_IsNumber(number) ? number->valueint : 0;
    const cJSON *color = cJSON_GetObjectItemCaseSensitive(result, "lucky_color");
    if(cJSON_IsObject(color)) strlcpy(sign->lucky_color, json_string(color, "name"), sizeof(sign->lucky_color));
    else if(cJSON_IsString(color)) strlcpy(sign->lucky_color, color->valuestring, sizeof(sign->lucky_color));
    join_string_array(cJSON_GetObjectItemCaseSensitive(result, "dos"), sign->dos, sizeof(sign->dos));
    join_string_array(cJSON_GetObjectItemCaseSensitive(result, "donts"), sign->donts, sizeof(sign->donts));
    return sign->keyword[0] || sign->advice[0] || sign->main_star[0];
}

static bool parse_daily(const char *json_text, stariver_daily_sign_t *sign)
{
    cJSON *root = cJSON_Parse(json_text);
    if(!root) return false;
    const cJSON *result = cJSON_GetObjectItemCaseSensitive(root, "result");
    bool parsed = parse_daily_result(result, sign);
    cJSON_Delete(root);
    return parsed;
}

esp_err_t stariver_daily_sign(const char *token, const char *report_id, stariver_daily_sign_t *sign)
{
    if(!report_id || !report_id[0] || !sign) return ESP_ERR_INVALID_ARG;
    memset(sign, 0, sizeof(*sign));
    char task_id[37];
    make_uuid(task_id);
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "report_id", report_id);
    cJSON_AddStringToObject(body, "task_id", task_id);
    char *post = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if(!post) return ESP_ERR_NO_MEM;
    char response[4096];
    esp_err_t err = request_json(token, "/api/daily/sign", HTTP_METHOD_POST,
                                 post, response, sizeof(response));
    cJSON_free(post);
    if(err != ESP_OK) return err;
    if(parse_daily(response, sign)) return ESP_OK;

    for(int i = 0; i < 40; i++) {
        vTaskDelay(pdMS_TO_TICKS(3000));
        char path[128];
        snprintf(path, sizeof(path), "/api/daily/sign?task_id=%s", task_id);
        err = request_json(token, path, HTTP_METHOD_GET, NULL, response, sizeof(response));
        if(err != ESP_OK) return err;
        if(parse_daily(response, sign)) return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

typedef bool (*history_record_cb_t)(const cJSON *record, void *user);

#define HISTORY_RECORD_CAPACITY 16384

/* The list endpoints can exceed 170 KB. Keep only one JSON object in memory,
 * parse it, then immediately reuse the buffer for the next object. */
typedef struct {
    char *record;
    size_t length;
    size_t capacity;
    size_t data_key_match;
    int depth;
    bool data_key_seen;
    bool in_data_array;
    bool capturing;
    bool in_string;
    bool escaped;
    bool truncated;
    bool done;
    history_record_cb_t callback;
    void *callback_user;
} history_stream_t;

static void history_stream_char(history_stream_t *stream, char ch)
{
    static const char data_key[] = "\"data\"";
    if(stream->done) return;
    if(!stream->data_key_seen) {
        if(ch == data_key[stream->data_key_match]) stream->data_key_match++;
        else stream->data_key_match = ch == data_key[0] ? 1 : 0;
        if(stream->data_key_match == sizeof(data_key) - 1) stream->data_key_seen = true;
        return;
    }
    if(!stream->in_data_array) {
        if(ch == '[') stream->in_data_array = true;
        return;
    }
    if(!stream->capturing) {
        if(ch == ']') { stream->done = true; return; }
        if(ch != '{') return;
        stream->capturing = true;
        stream->length = 0;
        stream->depth = 0;
        stream->in_string = false;
        stream->escaped = false;
        stream->truncated = false;
    }
    if(stream->length + 1 < stream->capacity) stream->record[stream->length++] = ch;
    else stream->truncated = true;
    if(stream->in_string) {
        if(stream->escaped) stream->escaped = false;
        else if(ch == '\\') stream->escaped = true;
        else if(ch == '"') stream->in_string = false;
    }
    else if(ch == '"') stream->in_string = true;
    else if(ch == '{' || ch == '[') stream->depth++;
    else if(ch == '}' || ch == ']') stream->depth--;
    if(stream->capturing && stream->depth == 0) {
        stream->capturing = false;
        stream->record[stream->length] = '\0';
        if(!stream->truncated) {
            cJSON *record = cJSON_ParseWithLength(stream->record, stream->length);
            if(record) {
                bool keep_going = stream->callback(record, stream->callback_user);
                cJSON_Delete(record);
                if(!keep_going) stream->done = true;
            }
        }
        else ESP_LOGW(TAG, "A history record exceeded %u bytes and was skipped",
                      (unsigned)stream->capacity);
    }
}

static esp_err_t history_stream_event(esp_http_client_event_t *event)
{
    history_stream_t *stream = (history_stream_t *)event->user_data;
    if(event->event_id != HTTP_EVENT_ON_DATA || !stream) return ESP_OK;
    const char *data = (const char *)event->data;
    for(int i = 0; i < event->data_len; i++) history_stream_char(stream, data[i]);
    return ESP_OK;
}

static esp_err_t perform_history_stream(const char *token, const char *path,
                                        history_record_cb_t callback, void *user)
{
    history_stream_t stream = {
        .record = calloc(1, HISTORY_RECORD_CAPACITY),
        .capacity = HISTORY_RECORD_CAPACITY,
        .callback = callback,
        .callback_user = user,
    };
    if(!stream.record) return ESP_ERR_NO_MEM;
    esp_err_t err = perform(token, path, HTTP_METHOD_GET, NULL,
                            history_stream_event, &stream, false, NULL);
    free(stream.record);
    return err;
}

typedef struct {
    stariver_history_kind_t kind;
    stariver_history_item_t *items;
    size_t capacity;
    size_t count;
} history_parse_t;

static bool history_record(const cJSON *record, void *user)
{
    history_parse_t *parse = user;
    if(parse->count >= parse->capacity) return false;
    stariver_history_item_t *item = &parse->items[parse->count];
    memset(item, 0, sizeof(*item));
    const char *id = json_string(record, "_id");
    if(!id[0]) id = json_string(record, "history_id");
    if(!id[0]) id = json_string(record, "task_id");
    if(!id[0]) return true;
    strlcpy(item->id, id, sizeof(item->id));
    const char *date = json_string(record, "created_at");
    if(!date[0]) date = json_string(record, "date");
    strlcpy(item->created_at, date, sizeof(item->created_at));
    if(parse->kind == STARIVER_HISTORY_DAILY) {
        strlcpy(item->report_id, daily_report_id(record), sizeof(item->report_id));
        const cJSON *result = cJSON_GetObjectItemCaseSensitive(record, "result");
        item->daily_sign = calloc(1, sizeof(*item->daily_sign));
        if(!item->daily_sign) return false;
        if(!parse_daily_result(result, item->daily_sign)) {
            free(item->daily_sign);
            item->daily_sign = NULL;
            return true;
        }
        strlcpy(item->question, item->daily_sign->keyword, sizeof(item->question));
    }
    else strlcpy(item->question, json_string(record, "question"), sizeof(item->question));
    parse->count++;
    return parse->count < parse->capacity;
}

esp_err_t stariver_history_list(const char *token, stariver_history_kind_t kind,
                                stariver_history_item_t *items, size_t capacity,
                                size_t *count)
{
    if(!items || !count || capacity == 0) return ESP_ERR_INVALID_ARG;
    *count = 0;
    const char *path = kind == STARIVER_HISTORY_DAILY ? "/api/daily/sign/list" :
                       kind == STARIVER_HISTORY_MEIHUA ? "/api/meihua/review/history?status=all" :
                       "/api/chat/history?report_id=gui_gua";
    history_parse_t parse = {.kind = kind, .items = items, .capacity = capacity};
    esp_err_t err = perform_history_stream(token, path, history_record, &parse);
    *count = parse.count;
    if(err == ESP_OK && !*count) err = ESP_ERR_NOT_FOUND;
    ESP_LOGI(TAG, "History kind=%d loaded=%u", (int)kind, (unsigned)*count);
    return err;
}

void stariver_history_items_clear(stariver_history_item_t *items, size_t count)
{
    if(!items) return;
    for(size_t i = 0; i < count; i++) {
        free(items[i].daily_sign);
        items[i].daily_sign = NULL;
    }
}

typedef struct {
    const char *target_id;
    char question[144];
    char *raw;
    size_t raw_capacity;
    bool found;
} history_detail_parse_t;

static bool history_detail_record(const cJSON *record, void *user)
{
    history_detail_parse_t *detail = user;
    const char *id = json_string(record, "_id");
    if(!id[0]) id = json_string(record, "history_id");
    if(strcmp(id, detail->target_id)) return true;
    strlcpy(detail->question, json_string(record, "question"), sizeof(detail->question));
    const cJSON *structured = cJSON_GetObjectItemCaseSensitive(record, "structured");
    if((cJSON_IsObject(structured) || cJSON_IsArray(structured)) &&
       cJSON_PrintPreallocated((cJSON *)structured, detail->raw,
                               (int)detail->raw_capacity, false)) {
        detail->found = true;
        return false;
    }
    const char *answer = json_string(record, "answer");
    if(answer[0]) {
        strlcpy(detail->raw, answer, detail->raw_capacity);
        detail->found = true;
    }
    return false;
}

esp_err_t stariver_history_detail(const char *token, stariver_history_kind_t kind,
                                  const char *history_id, char *answer,
                                  size_t answer_capacity)
{
    if(kind == STARIVER_HISTORY_DAILY || !history_id || !history_id[0] ||
       !answer || answer_capacity < 2) return ESP_ERR_INVALID_ARG;
    answer[0] = '\0';
    const char *path = kind == STARIVER_HISTORY_MEIHUA ?
                       "/api/meihua/review/history?status=all" :
                       "/api/chat/history?report_id=gui_gua";
    history_detail_parse_t detail = {
        .target_id = history_id,
        .raw = answer,
        .raw_capacity = answer_capacity,
    };
    esp_err_t err = perform_history_stream(token, path, history_detail_record, &detail);
    if(err != ESP_OK) return err;
    if(!detail.found || !answer[0]) return ESP_ERR_NOT_FOUND;

    /* Formatting happens after HTTP/TLS buffers have been released. */
    char *formatted = calloc(1, answer_capacity);
    if(!formatted) return ESP_ERR_NO_MEM;
    if(!stariver_result_format_json(answer, formatted, answer_capacity)) {
        strlcpy(formatted, answer, answer_capacity);
        stariver_result_clean_text(formatted);
    }
    if(detail.question[0]) {
        snprintf(answer, answer_capacity, "所问：%s\n\n%s", detail.question, formatted);
    }
    else strlcpy(answer, formatted, answer_capacity);
    free(formatted);
    return answer[0] ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static bool current_china_date(char output[11])
{
    time_t now = time(NULL);
    if(now < 1700000000) return false;
    struct tm local;
    if(!localtime_r(&now, &local)) return false;
    return strftime(output, 11, "%Y-%m-%d", &local) == 10;
}

esp_err_t stariver_daily_sign_today(const char *token, const char *report_id,
                                    stariver_daily_sign_t *sign, bool *reused)
{
    if(reused) *reused = false;
    stariver_history_item_t *items = calloc(STARIVER_MAX_HISTORY, sizeof(*items));
    if(!items) return ESP_ERR_NO_MEM;
    size_t count = 0;
    esp_err_t list_err = stariver_history_list(token, STARIVER_HISTORY_DAILY,
                                               items, STARIVER_MAX_HISTORY, &count);
    char today[11];
    if((list_err == ESP_OK || list_err == ESP_ERR_NOT_FOUND) && current_china_date(today)) {
        for(size_t i = 0; i < count; i++) {
            if(items[i].daily_sign && !strcmp(items[i].report_id, report_id) &&
               !strncmp(items[i].created_at, today, sizeof(today) - 1)) {
                *sign = *items[i].daily_sign;
                if(reused) *reused = true;
                ESP_LOGI(TAG, "Reusing today's saved daily sign");
                stariver_history_items_clear(items, count);
                free(items);
                return ESP_OK;
            }
        }
    }
    stariver_history_items_clear(items, count);
    free(items);
    return stariver_daily_sign(token, report_id, sign);
}

static char *make_question_body(stariver_query_kind_t kind, const char *report_id, const char *question)
{
    cJSON *body = cJSON_CreateObject();
    if(!body) return NULL;
    cJSON_AddStringToObject(body, "question", question);
    if(kind == STARIVER_QUERY_MEIHUA) {
        cJSON_AddStringToObject(body, "mode", "standard");
        cJSON_AddStringToObject(body, "lang", "zh-CN");
        cJSON_AddStringToObject(body, "divination_method", "time");
    }
    else if(kind == STARIVER_QUERY_LUOGUA) {
        cJSON_AddBoolToObject(body, "save_history", true);
    }
    else {
        cJSON_AddStringToObject(body, "report_id", report_id ? report_id : "");
        cJSON_AddStringToObject(body, "report_type", "report_id");
        cJSON_AddStringToObject(body, "mirror_type",
                                kind == STARIVER_QUERY_MIRROR_FUTURE ? "future" : "past");
        cJSON_AddBoolToObject(body, "fast", false);
        cJSON *messages = cJSON_AddArrayToObject(body, "messages");
        cJSON *message = cJSON_CreateObject();
        cJSON_AddStringToObject(message, "role", "user");
        cJSON_AddStringToObject(message, "content", question);
        cJSON_AddItemToArray(messages, message);
    }
    char *encoded = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    return encoded;
}

esp_err_t stariver_ask(const char *token, stariver_query_kind_t kind,
                       const char *report_id, const char *question,
                       char *answer, size_t answer_capacity)
{
    if(!question || !question[0] || !answer || answer_capacity < 2) return ESP_ERR_INVALID_ARG;
    const char *path = kind == STARIVER_QUERY_MEIHUA ? "/api/ask/sse/v2" :
                       kind == STARIVER_QUERY_LUOGUA ? "/api/gui-gua/sse" : "/api/mirror/sse";
    char *post = make_question_body(kind, report_id, question);
    if(!post) return ESP_ERR_NO_MEM;
    char *line = calloc(1, 16384);
    if(!line) {
        cJSON_free(post);
        return ESP_ERR_NO_MEM;
    }
    answer[0] = '\0';
    sse_buffer_t sse = {
        .line = line,
        .line_capacity = 16384,
        .answer = answer,
        .answer_capacity = answer_capacity,
        .ignore_chunks = kind == STARIVER_QUERY_LUOGUA,
    };
    esp_err_t err = ESP_FAIL;
    for(int attempt = 0; attempt < 6; attempt++) {
        err = perform(token, path, HTTP_METHOD_POST, post, sse_event, &sse, true,
                      sse.last_event_id);
        if(err == ESP_OK && sse.completed) break;
        if(attempt < 5) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    cJSON_free(post);
    if(sse.line_length) sse_process_line(&sse);
    free(line);
    char *formatted = calloc(1, answer_capacity);
    if(formatted && stariver_result_format_json(answer, formatted, answer_capacity)) {
        strlcpy(answer, formatted, answer_capacity);
        sse.answer_length = strlen(answer);
        ESP_LOGI(TAG, "Structured Stariver response converted to display text");
    }
    else stariver_result_clean_text(answer);
    free(formatted);
    if(err == ESP_OK && !answer[0]) err = ESP_ERR_INVALID_RESPONSE;
    if(sse.truncated) {
        append_text(answer, answer_capacity, &sse.answer_length,
                    "\n\n[内容过长，已在工牌端截断]", NULL);
    }
    return err;
}

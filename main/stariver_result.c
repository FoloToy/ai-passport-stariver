#include "stariver_result.h"

#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t capacity;
    size_t length;
} text_buffer_t;

static void append(text_buffer_t *out, const char *text)
{
    if(!out || !text || !text[0] || out->capacity == 0) return;
    size_t available = out->capacity - 1 - out->length;
    size_t count = strlen(text);
    if(count > available) count = available;
    if(count) memcpy(out->data + out->length, text, count);
    out->length += count;
    out->data[out->length] = '\0';
}

static const char *label_for(const char *key)
{
    if(!key) return NULL;
    struct label_entry { const char *key; const char *label; };
    static const struct label_entry labels[] = {
        {"question", "所问"}, {"question_echo", "所问"},
        {"verdict", "卦断"}, {"one_liner", "一句话卦断"},
        {"core", "核心"}, {"core_pattern", "核心格局"},
        {"advice", "建议"}, {"suggestion", "建议"},
        {"reasoning", "推演"}, {"hexagram_reasoning", "卦理推演"},
        {"summary", "总览"}, {"stance", "判断"},
        {"confidence", "置信度"}, {"fact_boundary", "事实边界"},
        {"user_role", "你的位置"}, {"current_stage", "当前阶段"},
        {"stage", "阶段"}, {"yao_position", "爻位"},
        {"reason", "原因"}, {"dangerous_misread", "危险误判"},
        {"hexagram", "卦象"}, {"hexagrams", "卦象"},
        {"original_hexagram", "本卦"}, {"changed_hexagram", "变卦"},
        {"mutual_hexagram", "互卦"}, {"role", "定位"},
        {"name", "卦名"}, {"symbol", "卦符"}, {"basis", "依据"},
        {"translation", "现实对应"}, {"reality_structure", "现实结构"},
        {"surface_symptoms", "表层现象"}, {"deep_mechanism", "深层机制"},
        {"key_misread", "关键误判"}, {"information_boundary", "信息边界"},
        {"signals", "观察信号"}, {"indicator", "观察项"},
        {"improving", "向好"}, {"worsening", "转差"},
        {"false_calm", "虚假平静"}, {"branches", "可能分支"},
        {"condition", "如果"}, {"direction", "走向"},
        {"principle", "应对原则"}, {"actions", "行动建议"},
        {"action", "行动"}, {"next_7_days", "未来七天"},
        {"next_30_days", "未来三十天"}, {"why_matches_hexagram", "卦理依据"},
        {"boundary", "边界"}, {"role_scope", "角色边界"},
        {"professional_boundary", "专业边界"}, {"taboos", "忌讳"},
        {"title", "事项"}, {"analysis", "解读"},
        {"interpretation", "解读"}, {"timing", "时机"},
        {"warning", "提醒"}, {"risk", "风险"},
        {"opportunity", "机会"}, {"details", "详解"},
        {"keywords", "关键词"},
    };
    for(size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        if(!strcmp(key, labels[i].key)) return labels[i].label;
    }
    return NULL;
}

static bool is_metadata(const char *key)
{
    if(!key) return false;
    static const char *const keys[] = {
        "history_id", "session_id", "event_id", "report_id", "task_id",
        "success", "status", "version", "answer_type", "id", "weight",
        "lunar_dates",
    };
    for(size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if(!strcmp(key, keys[i])) return true;
    }
    return false;
}

static void format_value(text_buffer_t *out, const char *key, const cJSON *value, int depth);

static void format_object(text_buffer_t *out, const cJSON *object, int depth)
{
    const cJSON *child = NULL;
    cJSON_ArrayForEach(child, object) {
        if(is_metadata(child->string)) continue;
        format_value(out, child->string, child, depth);
    }
}

static void format_value(text_buffer_t *out, const char *key, const cJSON *value, int depth)
{
    if(!value || cJSON_IsNull(value) || depth > 7) return;
    const char *label = label_for(key);
    if(label) {
        append(out, label);
        append(out, "：");
    }

    if(cJSON_IsString(value)) {
        append(out, value->valuestring);
        append(out, "\n\n");
    }
    else if(cJSON_IsNumber(value)) {
        /* Unknown numeric fields are normally transport/model metadata. */
        if(label) {
            char number[40];
            snprintf(number, sizeof(number), "%g\n\n", value->valuedouble);
            append(out, number);
        }
    }
    else if(cJSON_IsBool(value)) {
        if(label) append(out, cJSON_IsTrue(value) ? "是\n\n" : "否\n\n");
    }
    else if(cJSON_IsObject(value)) {
        if(label) append(out, "\n");
        format_object(out, value, depth + 1);
    }
    else if(cJSON_IsArray(value)) {
        if(cJSON_GetArraySize(value) == 0) return;
        if(label) append(out, "\n");
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, value) {
            append(out, "• ");
            format_value(out, NULL, item, depth + 1);
        }
        append(out, "\n");
    }
}

static cJSON *parse_json_flexible(const char *input)
{
    if(!input) return NULL;
    while(isspace((unsigned char)*input)) input++;
    if(!strncmp(input, "```", 3)) {
        const char *line_end = strchr(input, '\n');
        if(line_end) input = line_end + 1;
    }
    const char *start = strpbrk(input, "{[");
    if(!start) return NULL;
    cJSON *json = cJSON_Parse(start);
    if(json) return json;

    /* A trailing Markdown fence or prose can make cJSON_Parse reject an
       otherwise complete object. Parse only through the last closing token. */
    const char *end_object = strrchr(start, '}');
    const char *end_array = strrchr(start, ']');
    const char *end = end_object;
    if(!end || (end_array && end_array > end)) end = end_array;
    if(!end) return NULL;
    return cJSON_ParseWithLength(start, (size_t)(end - start + 1));
}

static const cJSON *unwrap_root(const cJSON *root)
{
    for(int depth = 0; depth < 4 && cJSON_IsObject(root); depth++) {
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(root, "result");
        if(!next) next = cJSON_GetObjectItemCaseSensitive(root, "data");
        if(!next) break;
        root = next;
    }
    return root;
}

bool stariver_result_format_json(const char *input, char *output, size_t capacity)
{
    if(!output || capacity < 2) return false;
    output[0] = '\0';
    cJSON *json = parse_json_flexible(input);
    if(!json) return false;
    const cJSON *root = unwrap_root(json);

    /* Some responses put another serialized JSON document in content/answer. */
    if(cJSON_IsObject(root)) {
        const cJSON *nested = cJSON_GetObjectItemCaseSensitive(root, "answer");
        if(!nested) nested = cJSON_GetObjectItemCaseSensitive(root, "content");
        if(cJSON_IsString(nested)) {
            bool result = stariver_result_format_json(nested->valuestring, output, capacity);
            if(result) {
                cJSON_Delete(json);
                return true;
            }
            text_buffer_t plain = {.data = output, .capacity = capacity};
            append(&plain, nested->valuestring);
            cJSON_Delete(json);
            stariver_result_clean_text(output);
            return output[0] != '\0';
        }
    }

    text_buffer_t out = {.data = output, .capacity = capacity};
    if(cJSON_IsObject(root)) format_object(&out, root, 0);
    else if(cJSON_IsArray(root)) format_value(&out, NULL, root, 0);
    else if(cJSON_IsString(root)) append(&out, root->valuestring);
    cJSON_Delete(json);
    stariver_result_clean_text(output);
    return output[0] != '\0';
}

void stariver_result_clean_text(char *text)
{
    if(!text) return;
    char *read = text;
    char *write = text;
    bool line_start = true;
    while(*read) {
        if(!strncmp(read, "```json", 7)) { read += 7; continue; }
        if(!strncmp(read, "```", 3)) { read += 3; continue; }
        if(!strncmp(read, "**", 2) || !strncmp(read, "__", 2)) { read += 2; continue; }
        if(*read == '`') { read++; continue; }
        if(line_start && *read == '#') {
            while(*read == '#') read++;
            if(*read == ' ') read++;
            continue;
        }
        *write = *read;
        line_start = *read == '\n';
        write++;
        read++;
    }
    *write = '\0';
}

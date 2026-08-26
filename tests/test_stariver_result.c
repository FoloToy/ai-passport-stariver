#include "stariver_result.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
    char output[4096];
    if(argc == 2 && !strcmp(argv[1], "--stdin")) {
        char input[16384];
        size_t length = fread(input, 1, sizeof(input) - 1, stdin);
        input[length] = '\0';
        if(!stariver_result_format_json(input, output, sizeof(output))) return 2;
        assert(!strchr(output, '{'));
        assert(!strstr(output, "\"verdict\""));
        puts("real Stariver fixture: PASS");
        return 0;
    }
    const char *meihua =
        "{\"question_echo\":\"测试问题\",\"verdict\":\"先静后动\","
        "\"core\":\"暂缓推进\",\"advice\":\"先查隐患\",\"history_id\":\"hidden\"}";
    assert(stariver_result_format_json(meihua, output, sizeof(output)));
    assert(strstr(output, "卦断：先静后动"));
    assert(strstr(output, "核心：暂缓推进"));
    assert(!strstr(output, "verdict"));
    assert(!strstr(output, "hidden"));

    const char *luogua =
        "{\"result\":{\"one_liner\":\"先观察\",\"summary\":{"
        "\"stance\":\"信息不足\",\"core_pattern\":\"等待信号\"},"
        "\"actions\":{\"next_7_days\":[{\"action\":\"记录变化\","
        "\"boundary\":\"不要冲动\"}]},\"version\":2}}";
    assert(stariver_result_format_json(luogua, output, sizeof(output)));
    assert(strstr(output, "一句话卦断：先观察"));
    assert(strstr(output, "未来七天"));
    assert(strstr(output, "行动：记录变化"));
    assert(!strstr(output, "version"));

    const char *nested =
        "```json\n{\"content\":\"{\\\"verdict\\\":\\\"可行\\\"}\"}\n```";
    assert(stariver_result_format_json(nested, output, sizeof(output)));
    assert(strstr(output, "卦断：可行"));

    const char *mirror =
        "{\"data\":{\"answer\":\"## 来自未来的你\\n\\n先照顾好身体，"
        "再作决定。**不必着急。**\",\"session_id\":\"hidden\"}}";
    assert(stariver_result_format_json(mirror, output, sizeof(output)));
    assert(strstr(output, "来自未来的你"));
    assert(strstr(output, "不必着急"));
    assert(!strstr(output, "session_id"));
    assert(!strstr(output, "**"));
    assert(!strchr(output, '{'));

    strcpy(output, "## 回答\n这是**普通文字**，不是 `JSON`。");
    stariver_result_clean_text(output);
    assert(!strstr(output, "**"));
    assert(!strstr(output, "##"));
    assert(!strstr(output, "`"));
    puts("stariver result formatter: PASS");
    return 0;
}

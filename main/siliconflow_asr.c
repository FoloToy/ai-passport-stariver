#include "passport_asr.h"

#include "bsp_audio.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "passport_wifi.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASR_SAMPLE_RATE        16000
#define ASR_CHUNK_BYTES        3200
#define ASR_MAX_SECONDS        30
#define ASR_MIC_GAIN_PERCENT   70
#define ASR_PARTITION_SUBTYPE  0x40
#define WAV_HEADER_BYTES       44

static const char *TAG = "siliconflow_asr";
static const char *BOUNDARY = "----ai-passport-audio-boundary";

static void write_le16(uint8_t *output, uint16_t value)
{
    output[0] = (uint8_t)value;
    output[1] = (uint8_t)(value >> 8);
}

static void write_le32(uint8_t *output, uint32_t value)
{
    output[0] = (uint8_t)value;
    output[1] = (uint8_t)(value >> 8);
    output[2] = (uint8_t)(value >> 16);
    output[3] = (uint8_t)(value >> 24);
}

static void make_wav_header(uint8_t output[WAV_HEADER_BYTES], uint32_t pcm_bytes)
{
    memset(output, 0, WAV_HEADER_BYTES);
    memcpy(output, "RIFF", 4);
    write_le32(output + 4, 36 + pcm_bytes);
    memcpy(output + 8, "WAVEfmt ", 8);
    write_le32(output + 16, 16);
    write_le16(output + 20, 1);
    write_le16(output + 22, 1);
    write_le32(output + 24, ASR_SAMPLE_RATE);
    write_le32(output + 28, ASR_SAMPLE_RATE * 2);
    write_le16(output + 32, 2);
    write_le16(output + 34, 16);
    memcpy(output + 36, "data", 4);
    write_le32(output + 40, pcm_bytes);
}

static void set_message(char *output, size_t capacity, const char *message)
{
    if(output && capacity) strlcpy(output, message, capacity);
}

static esp_err_t write_all(esp_http_client_handle_t client, const void *data, size_t length)
{
    const char *bytes = data;
    size_t written = 0;
    while(written < length) {
        int count = esp_http_client_write(client, bytes + written, (int)(length - written));
        if(count <= 0) return ESP_FAIL;
        written += (size_t)count;
    }
    return ESP_OK;
}

static esp_err_t record_to_partition(const esp_partition_t *partition,
                                     volatile bool *stop_requested,
                                     volatile bool *cancel_requested,
                                     passport_asr_progress_cb_t progress_cb,
                                     void *progress_user,
                                     uint32_t *wav_bytes,
                                     char *error_message,
                                     size_t error_capacity)
{
    esp_err_t err = esp_partition_erase_range(partition, 0, partition->size);
    if(err != ESP_OK) {
        set_message(error_message, error_capacity, "无法准备录音存储空间");
        return err;
    }
    err = bsp_audio_init();
    if(err == ESP_OK) err = bsp_audio_set_format(ASR_SAMPLE_RATE, 16, 1);
    if(err == ESP_OK) bsp_audio_set_mic_gain(ASR_MIC_GAIN_PERCENT);
    if(err != ESP_OK) {
        set_message(error_message, error_capacity, "麦克风初始化失败");
        return err;
    }

    uint8_t *pcm = malloc(ASR_CHUNK_BYTES);
    if(!pcm) return ESP_ERR_NO_MEM;
    uint32_t pcm_bytes = 0;
    if(progress_cb) progress_cb(PASSPORT_ASR_RECORDING, progress_user);
    const int maximum_chunks = ASR_MAX_SECONDS * 10;
    for(int chunk = 0; chunk < maximum_chunks && !*stop_requested && !*cancel_requested; chunk++) {
        err = bsp_audio_read(pcm, ASR_CHUNK_BYTES);
        if(err != ESP_OK) break;
        if(WAV_HEADER_BYTES + pcm_bytes + ASR_CHUNK_BYTES > partition->size) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        err = esp_partition_write(partition, WAV_HEADER_BYTES + pcm_bytes,
                                  pcm, ASR_CHUNK_BYTES);
        if(err != ESP_OK) break;
        pcm_bytes += ASR_CHUNK_BYTES;
    }
    free(pcm);
    if(*cancel_requested) return ESP_ERR_INVALID_STATE;
    if(err != ESP_OK) {
        set_message(error_message, error_capacity, "录音失败，请重试");
        return err;
    }
    if(pcm_bytes < ASR_CHUNK_BYTES) {
        set_message(error_message, error_capacity, "录音太短，请重新说一遍");
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t header[WAV_HEADER_BYTES];
    make_wav_header(header, pcm_bytes);
    err = esp_partition_write(partition, 0, header, sizeof(header));
    if(err != ESP_OK) {
        set_message(error_message, error_capacity, "无法保存录音头信息");
        return err;
    }
    *wav_bytes = WAV_HEADER_BYTES + pcm_bytes;
    return ESP_OK;
}

static esp_err_t upload_and_transcribe(const esp_partition_t *partition,
                                       uint32_t wav_bytes,
                                       volatile bool *cancel_requested,
                                       char *text,
                                       size_t text_capacity,
                                       char *error_message,
                                       size_t error_capacity)
{
    char preamble[384];
    int preamble_length = snprintf(
        preamble, sizeof(preamble),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"model\"\r\n\r\n"
        "FunAudioLLM/SenseVoiceSmall\r\n"
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"question.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        BOUNDARY, BOUNDARY);
    char ending[96];
    int ending_length = snprintf(ending, sizeof(ending), "\r\n--%s--\r\n", BOUNDARY);
    if(preamble_length <= 0 || preamble_length >= (int)sizeof(preamble) ||
       ending_length <= 0 || ending_length >= (int)sizeof(ending)) return ESP_ERR_INVALID_SIZE;

    esp_http_client_config_t config = {
        .url = "https://api.siliconflow.cn/v1/audio/transcriptions",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 60000,
        .buffer_size = 2048,
        .buffer_size_tx = 4096,
        .keep_alive_enable = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if(!client) return ESP_ERR_NO_MEM;
    const char *api_key = passport_wifi_siliconflow_api_key();
    if(!api_key || !api_key[0]) {
        esp_http_client_cleanup(client);
        return ESP_ERR_INVALID_STATE;
    }
    char authorization[288];
    snprintf(authorization, sizeof(authorization), "Bearer %s", api_key);
    char content_type[96];
    snprintf(content_type, sizeof(content_type), "multipart/form-data; boundary=%s", BOUNDARY);
    esp_http_client_set_header(client, "Authorization", authorization);
    esp_http_client_set_header(client, "Content-Type", content_type);
    esp_http_client_set_header(client, "User-Agent", "ai-passport/1.0 esp32c3");

    int total_length = preamble_length + (int)wav_bytes + ending_length;
    esp_err_t err = esp_http_client_open(client, total_length);
    if(err == ESP_OK) err = write_all(client, preamble, (size_t)preamble_length);

    uint8_t *chunk = NULL;
    if(err == ESP_OK) {
        chunk = malloc(4096);
        if(!chunk) err = ESP_ERR_NO_MEM;
    }
    uint32_t offset = 0;
    while(err == ESP_OK && offset < wav_bytes && !*cancel_requested) {
        size_t count = wav_bytes - offset;
        if(count > 4096) count = 4096;
        err = esp_partition_read(partition, offset, chunk, count);
        if(err == ESP_OK) err = write_all(client, chunk, count);
        offset += (uint32_t)count;
    }
    free(chunk);
    if(err == ESP_OK && !*cancel_requested) err = write_all(client, ending, (size_t)ending_length);
    if(err == ESP_OK && !*cancel_requested && esp_http_client_fetch_headers(client) < 0) err = ESP_FAIL;

    int status = esp_http_client_get_status_code(client);
    char response[4096] = {0};
    if(err == ESP_OK && !*cancel_requested) {
        int received = esp_http_client_read_response(client, response, sizeof(response) - 1);
        if(received < 0) err = ESP_FAIL;
        else response[received] = '\0';
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    memset(authorization, 0, sizeof(authorization));

    if(*cancel_requested) return ESP_ERR_INVALID_STATE;
    if(err != ESP_OK) {
        set_message(error_message, error_capacity, "上传录音失败，请检查网络后重试");
        return err;
    }
    if(status != 200) {
        const char *message = (status == 401 || status == 403) ? "硅基流动 API Key 无效" :
                              status == 429 ? "语音额度或请求频率已达上限" :
                              status == 503 || status == 504 ? "语音服务繁忙，请稍后重试" :
                              "语音服务请求失败，请稍后重试";
        set_message(error_message, error_capacity, message);
        return ESP_FAIL;
    }
    cJSON *root = cJSON_Parse(response);
    const cJSON *result = root ? cJSON_GetObjectItemCaseSensitive(root, "text") : NULL;
    if(!cJSON_IsString(result) || !result->valuestring[0]) {
        if(root) cJSON_Delete(root);
        set_message(error_message, error_capacity, "没有识别到语音，请靠近麦克风重试");
        return ESP_ERR_NOT_FOUND;
    }
    strlcpy(text, result->valuestring, text_capacity);
    cJSON_Delete(root);
    return ESP_OK;
}

bool passport_asr_is_configured(void)
{
    const char *api_key = passport_wifi_siliconflow_api_key();
    return api_key && api_key[0] != '\0';
}

esp_err_t passport_asr_transcribe(volatile bool *stop_requested,
                                  volatile bool *cancel_requested,
                                  passport_asr_progress_cb_t progress_cb,
                                  void *progress_user,
                                  char *text,
                                  size_t text_capacity,
                                  char *error_message,
                                  size_t error_capacity)
{
    if(!stop_requested || !cancel_requested || !text || text_capacity < 2 ||
       !error_message || error_capacity < 2) return ESP_ERR_INVALID_ARG;
    text[0] = error_message[0] = '\0';
    if(!passport_asr_is_configured()) {
        set_message(error_message, error_capacity, "请重新配网并填写硅基流动 API Key");
        return ESP_ERR_INVALID_STATE;
    }
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ASR_PARTITION_SUBTYPE, "audio_tmp");
    if(!partition) {
        set_message(error_message, error_capacity, "固件缺少录音临时分区");
        return ESP_ERR_NOT_FOUND;
    }

    uint32_t wav_bytes = 0;
    esp_err_t err = record_to_partition(partition, stop_requested, cancel_requested,
                                        progress_cb, progress_user, &wav_bytes,
                                        error_message, error_capacity);
    if(err == ESP_OK && !*cancel_requested) {
        if(progress_cb) progress_cb(PASSPORT_ASR_RECOGNIZING, progress_user);
        err = upload_and_transcribe(partition, wav_bytes, cancel_requested,
                                    text, text_capacity, error_message, error_capacity);
    }
    esp_err_t erase_err = esp_partition_erase_range(partition, 0, partition->size);
    if(erase_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to clear temporary recording: %s", esp_err_to_name(erase_err));
    }
    if(err == ESP_ERR_NO_MEM && !error_message[0]) {
        set_message(error_message, error_capacity, "设备内存不足，请重试");
    }
    ESP_LOGI(TAG, "ASR session finished: %s, wav=%lu bytes",
             err == ESP_OK ? "ok" : "not completed", (unsigned long)wav_bytes);
    return err;
}

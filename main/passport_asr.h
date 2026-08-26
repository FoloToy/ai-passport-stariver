#pragma once

#include "esp_err.h"

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    PASSPORT_ASR_CONNECTING,
    PASSPORT_ASR_RECORDING,
    PASSPORT_ASR_RECOGNIZING,
} passport_asr_progress_t;

typedef void (*passport_asr_progress_cb_t)(passport_asr_progress_t progress, void *user);

bool passport_asr_is_configured(void);

esp_err_t passport_asr_transcribe(volatile bool *stop_requested,
                                  volatile bool *cancel_requested,
                                  passport_asr_progress_cb_t progress_cb,
                                  void *progress_user,
                                  char *text,
                                  size_t text_capacity,
                                  char *error_message,
                                  size_t error_capacity);

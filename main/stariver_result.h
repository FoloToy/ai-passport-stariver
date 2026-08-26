#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Convert a Stariver JSON response (including nested/stringified JSON and
   Markdown code fences) into compact display text. Returns false for plain
   text, which the caller should keep as-is. */
bool stariver_result_format_json(const char *input, char *output, size_t capacity);

/* Remove Markdown-only decoration that LVGL cannot render. */
void stariver_result_clean_text(char *text);

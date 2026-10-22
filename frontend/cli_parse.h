#ifndef FAAC_CLI_PARSE_H
#define FAAC_CLI_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool cli_parse_uint(const char *text, unsigned long long max, unsigned long long *out);
bool cli_parse_fps(const char *text, uint32_t *num, uint32_t *den);
bool cli_parse_chapter_line(const char *line, uint64_t *start_ms, char *title, size_t title_size);

#ifdef __cplusplus
}
#endif

#endif

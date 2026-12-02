#ifndef UTILS
#define UTILS

#include <stdio.h>    // FILE, size_t
#include "third_party/cJSON/cJSON.h"    // cJSON

#define CBIN_DATA_DIR "C:\\CBIN-C_data\\"

// 编译期拼接：DATA_FILE("watch_history.json") → "C:\\CBIN_data\\watch_history.json"
#define DATA_FILE(name) CBIN_DATA_DIR name


typedef struct stream {
    char *buf;
    size_t len, cap; // len：当前长度。cap：总大小
} stream;



long get_size(FILE *file);
cJSON *get_json_root(char *path);
cJSON *get_jsonl_root(char *path);
void safe_write_json(char *json_path, char *json_path_tmp, cJSON *root);
int imin(int a, int b);
void get_time_str(char *buf, size_t buf_size);
void appendf(char **buf_p, size_t *buf_cap_p, size_t *buf_len_p, const char *str_p, ...);
char *copy_string(const char *text);
char *copy_string_n(const char *text, size_t len);

#endif
#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit
#include <string.h>  // strlen, strcmp, memcpy
#include <time.h>
#include <stdarg.h>   /* va_start / va_end */

#include "utils.h"      // 让编译器校验声明和实现一致
#include "third_party/cJSON/cJSON.h"    // get_json_root 用到 cJSON

/*
一些结构体的结构示例：
typedef struct cJSON {
       struct cJSON*next,*prev;           遍历数组或对象链的前向或后向链表指针
       struct cJSON *child;               数组或对象的孩子节点
       int type;                          键的类型
       char *valuestring;                 字符串值
       int valueint;                      整数值
       double valuedouble;                浮点数值
       char *string;                      键的名字
} cJSON;

struct mg_str {
    const char *buf;  // 首位所在地址
    size_t len;       // 长度
};

struct mg_http_message {
  struct mg_str method;  // 请求方法，如 "POST"
  struct mg_str uri;     // 请求路径，如 "/save"
  struct mg_str body;    // 请求体，**JSON数据就在这里**
  // ... 其他成员如 headers, query 等
};

*/

int imin(int a, int b) { return a < b ? a : b; }



// 返回文件大小，副作用：文件指针会被复位到开头！
long get_size(FILE *file){
    fseek(file, 0, SEEK_END); // 指到结尾
    long size = ftell(file);
    fseek(file, 0, SEEK_SET); // 指到开头（复位）
    return size;
}

// 将 char 从临时缓冲区复制到比较永久的缓冲区
char *copy_string(const char *text) {
    size_t len = strlen(text);
    char *copy = (char *)calloc(1, len + 1);
    if (copy == NULL) return NULL;
    memcpy(copy, text, len + 1);
    return copy;
}

char *copy_string_n(const char *text, size_t len) {
    char *copy = calloc(1, len + 1);
    memcpy(copy, text, len);
    copy[len] = '\0';
    return copy;
}


// 获得 root
cJSON *get_json_root(char *path){
    FILE *jsfile = fopen(path, "rb"); // 这里的机制是读path直到\0，合格的字符串默认都以\0结束，所以这里只给初始位置的指针即可。rb = 二进制r
    cJSON *root = NULL;
    if (jsfile) {
        long size = get_size(jsfile);
        if (size > 0) {
            char *buf = malloc(size + 1); // 堆内存
            fread(buf, 1, size, jsfile); // 必须用fread从磁盘转到内存，memcpy不能来自磁盘
            buf[size] = '\0'; // 读完把\0补进去
            root = cJSON_Parse(buf); // 其中含有malloc，分配在堆上，可以安全返回指针，不悬空
            free(buf);
        }
        fclose(jsfile);
    }
    return root;
}


cJSON *get_jsonl_root(char *path) { // 目标：在内存上新建一块 {jsonl...} ，以此获取整体的 root
    FILE *f = fopen(path, "rb");
    cJSON *arr = cJSON_CreateArray(); // 建为数组根或对象根都可以
    char line[65536]; // 一行容量
    while(fgets(line, sizeof line, f) != NULL) { // fgets 读到行尾截至。整体判 NULL 意思是逐行读到空为止
        cJSON *parsed = cJSON_Parse(line);
        cJSON_AddItemToArray(arr, parsed);
    }
    fclose(f);
    return arr;
}



// 序列化 + 写回
void safe_write_json(char *json_path, char *json_path_tmp, cJSON *root){
    char *json_str = cJSON_Print(root); // 用 cJSON_PrintUnformatted 可生成紧凑格式版
    FILE *out = fopen(json_path_tmp, "w");
    if (out) {
        fwrite(json_str, 1, strlen(json_str), out);
        fclose(out);
        remove(json_path);
        rename(json_path_tmp, json_path);
    }
    free(json_str);
}


// 获取当前时间字符串，格式为 "YYYY-MM-DD HH:MM:SS"
void get_time_str(char *buf, size_t buf_size) {
    time_t now = time(NULL); // 1970-01-01 起的秒数
    struct tm *tm_info = localtime(&now); // 将秒数转换为本地时间结构体
    strftime(buf, buf_size, "%Y-%m-%d %H:%M:%S", tm_info);
}


void appendf(char **buf_p, size_t *buf_cap_p, size_t *buf_len_p, const char *str_p, ...){ // 缓冲区内存的取址、缓冲区容量、缓冲区当前写到哪个位置
    va_list arg_ptr;
    va_start(arg_ptr, str_p); // 可变参数
    int putlen = vsnprintf(*buf_p + *buf_len_p, *buf_cap_p - *buf_len_p, str_p, arg_ptr); // 这片内存的起始地址，这片内存的剩余容量，待写入...
    va_end(arg_ptr);

    while(putlen + 1 > *buf_cap_p - *buf_len_p){ // +1 给终止符留空间
        *buf_cap_p *= 2;
        char *new_buf_p = realloc(*buf_p, *buf_cap_p); // realloc 可能会原地扩容，也可能会寻找并给出一个新的地址，需要new_buf_p接一下
        if(new_buf_p != NULL)*buf_p = new_buf_p; // 如果搬到新的地址

        va_start(arg_ptr, str_p); // 需要重新整可变参数 arg
        putlen = vsnprintf(*buf_p + *buf_len_p, *buf_cap_p - *buf_len_p, str_p, arg_ptr);
        va_end(arg_ptr);
    }
    *buf_len_p += putlen; // 缓冲区上指针后移
}
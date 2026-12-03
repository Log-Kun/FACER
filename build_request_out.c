#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit

#include "utils.h"
#include "build_request_out.h"


char *build_request_out_freetalk_free(const char *msg, const char *img) {

    ///////////////// 用户输入历史落盘
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) return NULL;
    char time[32];
    get_time_str(time, sizeof time);
    cJSON_AddStringToObject(root, "time", time);

    if(msg != NULL) cJSON_AddStringToObject(root, "user_msg", msg);
    if(img != NULL) cJSON_AddStringToObject(root, "user_img", img);

    FILE *f = fopen(DATA_FILE("freetalk.jsonl"), "ab");
    fprintf(f, "%s\n", cJSON_PrintUnformatted(root));
    fclose(f);
    cJSON_Delete(root);
    ///////////////// 落盘结束

    
    ///////////////// 组装发送
    cJSON *request_js = cJSON_CreateObject();
    if (request_js == NULL) return NULL;
    cJSON *inputs = cJSON_AddObjectToObject(request_js, "inputs");
    cJSON *img_array = cJSON_CreateArray();
    cJSON_AddStringToObject(inputs, "query", msg == NULL ? "" : msg);
    cJSON_AddItemToObject(inputs, "img", img_array);

    if (img != NULL && img[0] != '\0') {
        cJSON *img_url = cJSON_CreateString(img);
        cJSON_AddItemToArray(img_array, img_url);
    }

    char *out = cJSON_PrintUnformatted(request_js);
    cJSON_Delete(request_js);
    printf("\n\n\n【日志】 build_request_out_freetalk_free 返回：%s\n\n\n", out);
    return out;
}

/* 本文件只作为 CBIN.exe 的功能库使用，程序入口在 app.c 的 main */
#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit

#include "utils.h"
#include "build_request_out.h"


char *build_request_out_freetalk_free(const char *say) {

    ///////////////// 把你的回答写进历史
    cJSON *root = cJSON_CreateObject();
    char time[32];
    get_time_str(time, sizeof time);
    cJSON_AddStringToObject(root, "time", time);
    cJSON_AddStringToObject(root, "content_user", say);
    FILE *f = fopen(DATA_FILE("freetalk.jsonl"), "ab");
    fprintf(f, "%s\n", cJSON_PrintUnformatted(root));
    printf("\n\n\n【日志】 build_request_out_freetalk_free 落盘：%s\n\n\n", cJSON_PrintUnformatted(root));
    fclose(f);
    free(root);

    
    cJSON *request_js = cJSON_CreateObject();
    cJSON *inputs = cJSON_AddObjectToObject(request_js, "inputs");
    cJSON_AddStringToObject(inputs, "query", say);

    char *out = cJSON_PrintUnformatted(request_js);
    cJSON_Delete(request_js);
    printf("\n\n\n【日志】 build_request_out_freetalk_free 返回：%s\n\n\n", out);
    return out;
}
/* 本文件只作为 CBIN.exe 的功能库使用，程序入口在 app.c 的 main */
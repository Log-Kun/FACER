#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit
#include <string.h>  // strlen, strcmp, memcpy

#include "third_party/mongoose/mongoose.h"
#include "third_party/cJSON/cJSON.h"

#include "utils.h"

static void set_string_from_latest(cJSON *item, const char *name, const cJSON *value) {
    if(!cJSON_IsString(value) || value->valuestring == NULL || value->valuestring[0] == '\0')return;

    cJSON *current = cJSON_GetObjectItemCaseSensitive(item, name);
    if(cJSON_IsString(current) && current->valuestring != NULL && strcmp(current->valuestring, value->valuestring) == 0)return;
    if(current != NULL)cJSON_ReplaceItemInObject(item, name, cJSON_CreateString(value->valuestring));
    else cJSON_AddStringToObject(item, name, value->valuestring);
}

static void set_number_from_latest(cJSON *item, const char *name, const cJSON *value) {
    if(!cJSON_IsNumber(value) || value->valuedouble <= 0)return;

    cJSON *current = cJSON_GetObjectItemCaseSensitive(item, name);
    if(cJSON_IsNumber(current) && current->valuedouble == value->valuedouble)return;
    if(current != NULL)cJSON_ReplaceItemInObject(item, name, cJSON_CreateNumber(value->valuedouble));
    else cJSON_AddNumberToObject(item, name, value->valuedouble);
}

void collector_bilibili(struct mg_connection *c, int ev, void *ev_data) { // 在 mg_http_listen 里用，对接 mongoose 库
    if(ev == MG_EV_HTTP_MSG){

        struct mg_http_message *hm = ev_data;
        size_t news_len = hm->body.len;
        if(news_len == 0){
            mg_http_reply(c, 400, "Content-Type: application/json\r\n", "{\"error\":\"empty body\"}");
            return;
        }

        char *news_buf = malloc(news_len + 1);
        if(news_buf == NULL){
            mg_http_reply(c, 500, "Content-Type: application/json\r\n", "{\"error\":\"out of memory\"}");
            return;
        }
        memcpy(news_buf, hm->body.buf, news_len);
        news_buf[news_len] = '\0';
        cJSON *news_root = cJSON_Parse(news_buf);
        free(news_buf);
        if(news_root == NULL || !cJSON_IsObject(news_root)){
            cJSON_Delete(news_root);
            mg_http_reply(c, 400, "Content-Type: application/json\r\n", "{\"error\":\"invalid JSON object\"}");
            return;
        }

        cJSON *news_bvid = cJSON_GetObjectItemCaseSensitive(news_root, "bvid"); // 从中解析bvid字段
        cJSON *news_total_duration_seconds = cJSON_GetObjectItemCaseSensitive(news_root, "duration");
        cJSON *news_title = cJSON_GetObjectItemCaseSensitive(news_root, "title");
        cJSON *news_tags = cJSON_GetObjectItemCaseSensitive(news_root, "tags");
        cJSON *news_video_duration_seconds = cJSON_GetObjectItemCaseSensitive(news_root, "video_duration_seconds");
        if(!cJSON_IsString(news_bvid) || news_bvid->valuestring == NULL || news_bvid->valuestring[0] == '\0' ||
           !cJSON_IsNumber(news_total_duration_seconds) || news_total_duration_seconds->valuedouble <= 0){
            cJSON_Delete(news_root);
            mg_http_reply(c, 400, "Content-Type: application/json\r\n", "{\"error\":\"invalid Bilibili payload\"}");
            return;
        }

        cJSON *root = get_json_root(DATA_FILE("watch_history.json")); // 原历史记录
        if(root == NULL)root = cJSON_CreateArray(); // 若没有文件，创建临时缓冲区，最后一步连着写入文件一起新建
        if(!cJSON_IsArray(root)){
            cJSON_Delete(root);
            cJSON_Delete(news_root);
            mg_http_reply(c, 500, "Content-Type: application/json\r\n", "{\"error\":\"invalid watch history\"}");
            return;
        }
        
        int json_array_num = cJSON_GetArraySize(root); // 获取数组长度
        cJSON *last_item = cJSON_GetArrayItem(root, json_array_num - 1); // 获取数组最后一项
        cJSON *last_bvid = last_item != NULL ? cJSON_GetObjectItemCaseSensitive(last_item, "bvid") : NULL; // 获取最后一项的 bvid 字段

        if(!cJSON_IsString(last_bvid) || last_bvid->valuestring == NULL ||
           strcmp(news_bvid->valuestring, last_bvid->valuestring) != 0){
            // bvid不同，新建一项
            cJSON *item = cJSON_CreateObject();

            cJSON_AddStringToObject(item, "bvid", news_bvid->valuestring);
            cJSON_AddStringToObject(item, "tags", ""); // 元数据暂缺时留空，后续上报补齐
            set_string_from_latest(item, "title", news_title);
            set_string_from_latest(item, "tags", news_tags);
            set_number_from_latest(item, "video_duration_seconds", news_video_duration_seconds);

            cJSON_AddNumberToObject(item, "total_duration_seconds", 0); // 后续再累加

            char time_str[32]; // 输出字符串，调用方提供缓冲区
            get_time_str(time_str, sizeof(time_str));
            cJSON_AddStringToObject(item, "first_seen", time_str);
            cJSON_AddStringToObject(item, "last_seen", time_str); // 后续再累加

            cJSON *news_liked = cJSON_GetObjectItemCaseSensitive(news_root, "liked"); // 后续更新
            if(news_liked != NULL)cJSON_AddBoolToObject(item, "liked", cJSON_IsTrue(news_liked));

            cJSON *news_coin = cJSON_GetObjectItemCaseSensitive(news_root, "coin"); // 后续更新
            if(news_coin != NULL)cJSON_AddBoolToObject(item, "coin", cJSON_IsTrue(news_coin));

            cJSON *news_fav = cJSON_GetObjectItemCaseSensitive(news_root, "fav"); // 后续更新
            if(news_fav != NULL)cJSON_AddBoolToObject(item, "fav", cJSON_IsTrue(news_fav));

            cJSON *news_disliked = cJSON_GetObjectItemCaseSensitive(news_root, "disliked");
            if(news_disliked != NULL)cJSON_AddBoolToObject(item, "disliked", cJSON_IsTrue(news_disliked));

            cJSON *news_attention = cJSON_GetObjectItemCaseSensitive(news_root, "attention"); // 后续更新
            if(news_attention != NULL)cJSON_AddBoolToObject(item, "attention", cJSON_IsTrue(news_attention));

            cJSON_AddItemToArray(root, item);
        }else{
            // bvid相同，处理合并与累加

            set_string_from_latest(last_item, "title", news_title);
            set_string_from_latest(last_item, "tags", news_tags);
            set_number_from_latest(last_item, "video_duration_seconds", news_video_duration_seconds);

            // 累加时间
            cJSON *last_total_duration_seconds = cJSON_GetObjectItemCaseSensitive(last_item, "total_duration_seconds"); // 获取最后一项的 duration 字段
            if(!cJSON_IsNumber(last_total_duration_seconds)){
                cJSON_Delete(root);
                cJSON_Delete(news_root);
                mg_http_reply(c, 500, "Content-Type: application/json\r\n", "{\"error\":\"invalid watch history duration\"}");
                return;
            }
            cJSON_ReplaceItemInObject(last_item, "total_duration_seconds", cJSON_CreateNumber(last_total_duration_seconds->valuedouble + news_total_duration_seconds->valuedouble)); // 替换最后一项的 duration 字段

            // 更新最后观看时间戳
            char time_str[32];
            get_time_str(time_str, sizeof(time_str));
            cJSON_ReplaceItemInObject(last_item, "last_seen", cJSON_CreateString(time_str)); // 替换 last_seen 字段

            // 累加互动
            cJSON *news_liked = cJSON_GetObjectItemCaseSensitive(news_root, "liked");
            cJSON_ReplaceItemInObject(last_item, "liked", cJSON_CreateBool(cJSON_IsTrue(news_liked)));

            cJSON *news_coin = cJSON_GetObjectItemCaseSensitive(news_root, "coin");
            cJSON_ReplaceItemInObject(last_item, "coin", cJSON_CreateBool(cJSON_IsTrue(news_coin)));

            cJSON *news_fav = cJSON_GetObjectItemCaseSensitive(news_root, "fav");
            cJSON_ReplaceItemInObject(last_item, "fav", cJSON_CreateBool(cJSON_IsTrue(news_fav)));

            cJSON *news_disliked = cJSON_GetObjectItemCaseSensitive(news_root, "disliked");
            cJSON_ReplaceItemInObject(last_item, "disliked", cJSON_CreateBool(cJSON_IsTrue(news_disliked)));

            cJSON *news_attention = cJSON_GetObjectItemCaseSensitive(news_root, "attention");
            cJSON_ReplaceItemInObject(last_item, "attention", cJSON_CreateBool(cJSON_IsTrue(news_attention)));
        }

        safe_write_json(DATA_FILE("watch_history.json"), DATA_FILE("watch_history.json.tmp"), root);

        // 释放整棵树
        cJSON_Delete(root);
        cJSON_Delete(news_root);

        mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"ok\":true}"); // 回复油猴脚本
    }
}



void collector_zhihu(struct mg_connection *c, int ev, void *ev_data) {
    if(ev == MG_EV_HTTP_MSG){
        struct mg_http_message *hm = ev_data;
        size_t news_len = hm->body.len;
        char *news_buf = malloc(news_len + 1);
        memcpy(news_buf, hm->body.buf, news_len);
        news_buf[news_len] = '\0';
        cJSON *news_root = cJSON_Parse(news_buf);
        free(news_buf);

        cJSON *news_zhihu_id = cJSON_GetObjectItemCaseSensitive(news_root, "zhihu_id");
        if(news_zhihu_id == NULL)return;

        cJSON *root = get_json_root(DATA_FILE("watch_history.json"));
        if(root == NULL)root = cJSON_CreateArray(); // 若没有文件，创建临时缓冲区，最后一步连着写入文件一起新建

        int json_array_num = cJSON_GetArraySize(root);
        cJSON *last_item = cJSON_GetArrayItem(root, json_array_num - 1);
        cJSON *last_zhihu_id = cJSON_GetObjectItemCaseSensitive(last_item, "zhihu_id");

        if(last_zhihu_id == NULL || strcmp(news_zhihu_id->valuestring, last_zhihu_id->valuestring) != 0){
            cJSON *item = cJSON_CreateObject();

            cJSON_AddStringToObject(item, "zhihu_id", news_zhihu_id->valuestring); // 可接受裸字符串

            cJSON *news_title = cJSON_GetObjectItemCaseSensitive(news_root, "title");
            if(news_title != NULL)cJSON_AddStringToObject(item, "title", news_title->valuestring);

            cJSON *news_topic = cJSON_GetObjectItemCaseSensitive(news_root, "topic");
            if(news_topic != NULL)cJSON_AddStringToObject(item, "topic", news_topic->valuestring);

            cJSON_AddNumberToObject(item, "total_duration_seconds", 0);

            char time_str[20];
            get_time_str(time_str, sizeof(time_str));
            cJSON_AddStringToObject(item, "first_seen", time_str);
            cJSON_AddStringToObject(item, "last_seen", time_str);

            cJSON_AddItemToArray(root, item);
        }else{
            cJSON *last_total_duration_seconds = cJSON_GetObjectItemCaseSensitive(last_item, "total_duration_seconds");
            cJSON *news_total_duration_seconds = cJSON_GetObjectItemCaseSensitive(news_root, "duration");
            cJSON_ReplaceItemInObject(last_item, "total_duration_seconds", cJSON_CreateNumber(last_total_duration_seconds->valuedouble + news_total_duration_seconds->valuedouble));

            char time_str[20];
            get_time_str(time_str, sizeof(time_str));
            cJSON_ReplaceItemInObject(last_item, "last_seen", cJSON_CreateString(time_str));
        }

        safe_write_json(DATA_FILE("watch_history.json"), DATA_FILE("watch_history.json.tmp"), root);

        // 释放整棵树
        cJSON_Delete(root);

        mg_http_reply(c, 200, "Content-Type: application/json\r\n", "{\"ok\":true}"); // 回复油猴脚本
    }
}

/* collector_init 由 app.c 的 main 调用，本文件不含程序入口 */
#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit
#include <pthread.h>
#include <string.h>


#include "utils.h"
#include "build_request_out.h"


static void write_inbuf_history_bilibili(char **buf_p, size_t *buf_cap_p, size_t *buf_len_p, const cJSON *item_p) {
    cJSON *title_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "title");
    char *title_p = cJSON_IsString(title_raw_p) ? title_raw_p->valuestring : "";
            
    cJSON *tags_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "tags");
    char *tags_p = cJSON_IsString(tags_raw_p) ? tags_raw_p->valuestring : "";
            
    cJSON *video_duration_seconds_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "video_duration_seconds");
    int video_duration_seconds = cJSON_IsNumber(video_duration_seconds_raw_p) ? video_duration_seconds_raw_p->valueint : 0;
            
    cJSON *total_duration_seconds_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "total_duration_seconds");
    double total_duration_seconds = cJSON_IsNumber(total_duration_seconds_raw_p) ? total_duration_seconds_raw_p->valuedouble : 0.0;
            
    cJSON *last_seen_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "last_seen");
    char *last_seen_p = cJSON_IsString(last_seen_raw_p) ? last_seen_raw_p->valuestring : "";

    cJSON *liked_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "liked");
    int liked = cJSON_IsBool(liked_raw_p) ? liked_raw_p->valueint : 0;

    cJSON *coin_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "coin");
    int coin = cJSON_IsBool(coin_raw_p) ? coin_raw_p->valueint : 0;

    cJSON *fav_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "fav");
    int fav = cJSON_IsBool(fav_raw_p) ? fav_raw_p->valueint : 0;

    cJSON *attention_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "attention");
    int attention = cJSON_IsBool(attention_raw_p) ? attention_raw_p->valueint : 0;

    appendf(buf_p, buf_cap_p, buf_len_p, "#标题：%s\n-标签：%s\n-视频总时长：%i\n-观看时长：%.2f\n-最后观看时间：%s", title_p, tags_p, video_duration_seconds, total_duration_seconds, last_seen_p); // buf_p可能会变，传双重指针
    if(liked)appendf(buf_p, buf_cap_p, buf_len_p, "\n-已点赞 ");
    if(coin)appendf(buf_p, buf_cap_p, buf_len_p, "-已投币 ");
    if(fav)appendf(buf_p, buf_cap_p, buf_len_p, "-已收藏 ");
    if(attention)appendf(buf_p, buf_cap_p, buf_len_p, "-已关注up主");
    appendf(buf_p, buf_cap_p, buf_len_p, "\n");
}


static void write_inbuf_history_zhihu(char **buf_p, size_t *buf_cap_p, size_t *buf_len_p, const cJSON *item_p) {
    cJSON *title_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "title");
    char *title_p = cJSON_IsString(title_raw_p) ? title_raw_p->valuestring : "";
            
    cJSON *total_duration_seconds_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "total_duration_seconds");
    double total_duration_seconds = cJSON_IsNumber(total_duration_seconds_raw_p) ? total_duration_seconds_raw_p->valuedouble : 0.0;
            
    cJSON *last_seen_raw_p = cJSON_GetObjectItemCaseSensitive(item_p, "last_seen");
    char *last_seen_p = cJSON_IsString(last_seen_raw_p) ? last_seen_raw_p->valuestring : "";

    appendf(buf_p, buf_cap_p, buf_len_p, "#标题：%s\n-观看时长：%.2f\n-最后观看时间：%s\n", title_p, total_duration_seconds, last_seen_p);
}


static void write_inbuf_profile_history(char **buf_p, size_t *buf_cap_p, size_t *buf_len_p, const cJSON *item_p) {
    cJSON *time_raw = cJSON_GetObjectItemCaseSensitive(item_p, "time");
    char *time = cJSON_IsString(time_raw) ? time_raw->valuestring : "";
    
    cJSON *content_raw = cJSON_GetObjectItemCaseSensitive(item_p, "content");
    char *content = cJSON_IsString(content_raw) ? content_raw->valuestring : "";

    appendf(buf_p, buf_cap_p, buf_len_p, "%s的历史画像：%s\n", time, content);
}


static char *get_all_monthly_user_history(void) {
    size_t profile_history_buf_cap = 64 * 1024;
    size_t profile_history_buf_len = 0;
    char *profile_history_buf = calloc(1, profile_history_buf_cap);
    if (profile_history_buf == NULL) return NULL;

    FILE *f = fopen(DATA_FILE("user.jsonl"), "rb");
    if (f == NULL) return profile_history_buf;
    fclose(f);

    char *last_time = "";
    cJSON *month_profile_history = get_jsonl_root(DATA_FILE("user.jsonl"));
    size_t month_profile_history_size = (month_profile_history != NULL)
        ? cJSON_GetArraySize(month_profile_history)
        : 0;

    for (int n = (int)month_profile_history_size; n > 0; n--) { // 从最后往前遍历全部
        cJSON *month_profile_history_item = cJSON_GetArrayItem(month_profile_history, n - 1);
        if (month_profile_history_item == NULL) continue;
        cJSON *time_raw = cJSON_GetObjectItemCaseSensitive(month_profile_history_item, "time");
        if (!cJSON_IsString(time_raw)) continue;

        char *month_profile_history_item_time = time_raw->valuestring;
        if (strncmp(last_time, month_profile_history_item_time, 7) == 0) continue; // 如果和上一个月份一样，则不再取用
        last_time = month_profile_history_item_time;
        write_inbuf_profile_history(&profile_history_buf, &profile_history_buf_cap, &profile_history_buf_len, month_profile_history_item); // 在函数内会把 json 解析出 "text"
    }

    cJSON_Delete(month_profile_history);
    return profile_history_buf;
}

static char *get_500_watch_history(void) {
    size_t history_buf_cap = 64 * 1024;
    size_t history_buf_len = 0;
    char *history_buf = calloc(1, history_buf_cap);
    if (history_buf == NULL) return NULL;

    cJSON *history_root = get_json_root(DATA_FILE("watch_history.json"));
    size_t total = (history_root != NULL) ? cJSON_GetArraySize(history_root) : 0;

    for (int n = 0; n < imin(total, 500); n++) { // 最多给出 500 条
        cJSON *item_p = cJSON_GetArrayItem(history_root, total - n - 1);
        if (item_p == NULL) break;

        if (cJSON_GetObjectItemCaseSensitive(item_p, "bvid") != NULL) {
            write_inbuf_history_bilibili(&history_buf, &history_buf_cap, &history_buf_len, item_p);
        }
        if (cJSON_GetObjectItemCaseSensitive(item_p, "zhihu_id") != NULL) {
            write_inbuf_history_zhihu(&history_buf, &history_buf_cap, &history_buf_len, item_p);
        }
    }

    cJSON_Delete(history_root);
    return history_buf;
}


#if 0
char *build_request_out_recommend(double lam, double dep, int ques) {
    cJSON *request_js = cJSON_CreateObject();
    cJSON *request_js_inputs = cJSON_AddObjectToObject(request_js, "inputs");
    cJSON_AddNumberToObject(request_js_inputs, "lam", lam);
    cJSON_AddNumberToObject(request_js_inputs, "dep", dep);
    cJSON_AddBoolToObject(request_js_inputs, "ques", ques);

    char *history_buf = get_500_watch_history();
    if (history_buf == NULL) {
        cJSON_Delete(request_js);
        return NULL;
    }
    cJSON_AddStringToObject(request_js_inputs, "query", history_buf);
    free(history_buf);


    char *profile_history_buf = get_all_monthly_user_history();
    if (profile_history_buf == NULL) {
        cJSON_Delete(request_js);
        return NULL;
    }
    cJSON_AddStringToObject(request_js_inputs, "user", profile_history_buf);

    free(profile_history_buf);

    char *out = cJSON_PrintUnformatted(request_js);
    cJSON_Delete(request_js);
    printf("\n\n\n【日志】 build_request_out_recommend 返回：%s\n\n\n", out);
    return out;
}



char *build_request_out_recommend_answer(const char *answer) {

    ///////////////// 把你的回答写进历史
    cJSON *root = cJSON_CreateObject();
    char time[32];
    get_time_str(time, sizeof time);
    cJSON_AddStringToObject(root, "time", time);
    cJSON_AddStringToObject(root, "content_user", answer);
    FILE *f = fopen(DATA_FILE("analyze_history.jsonl"), "ab");
    fprintf(f, "%s\n", cJSON_PrintUnformatted(root));
    fclose(f);
    cJSON_Delete(root);


    ///////////////// 拼接为json准备传给 agent
    cJSON *request_js = cJSON_CreateObject();
    cJSON *request_js_inputs = cJSON_AddObjectToObject(request_js, "inputs");
    cJSON_AddStringToObject(request_js_inputs, "query", answer);

    char *out = cJSON_PrintUnformatted(request_js);
    cJSON_Delete(request_js);
    printf("\n\n\n【日志】 build_request_out_recommend_answer 返回：%s\n\n\n", out);
    return out;
}
#endif



char *build_request_out_profile(const char *month_str) {

    int has_hit = 0; // 是否达到过相应月份的历史记录区，以次进行安全早退

    size_t query_buf_cap = 64 * 1024;
    size_t query_buf_len = 0;
    char *query_buf = malloc(query_buf_cap);

    cJSON *month_history = get_json_root(DATA_FILE("watch_history.json"));
    size_t month_history_size = (month_history != NULL) ? cJSON_GetArraySize(month_history) : 0;

    for(int n = month_history_size; n > 0; n--) { // 从最后往前遍历
        cJSON *month_history_item = cJSON_GetArrayItem(month_history, n - 1);
        if(month_history_item == NULL) break;

        char *month_history_item_last_seen = cJSON_GetObjectItemCaseSensitive(month_history_item, "last_seen")->valuestring;
        if(strncmp(month_str, month_history_item_last_seen, 7) == 0) { // 找到当月
            has_hit = 1;
            if(cJSON_GetObjectItemCaseSensitive(month_history_item, "bvid") != NULL) {
                write_inbuf_history_bilibili(&query_buf, &query_buf_cap, &query_buf_len, month_history_item);
            }
            if(cJSON_GetObjectItemCaseSensitive(month_history_item, "zhihuid") != NULL) {
                write_inbuf_history_zhihu(&query_buf, &query_buf_cap, &query_buf_len, month_history_item);
            }
        }else if(has_hit) {
            break;
        }
    }
    free(month_history);

    cJSON *root = cJSON_CreateObject();
    cJSON *input = cJSON_AddObjectToObject(root, "inputs");
    cJSON_AddStringToObject(input, "query", query_buf);

    free(query_buf);


    has_hit = 0;

    // 只找最近一个月的画像并更新
    cJSON *month_profile_history = get_jsonl_root(DATA_FILE("user.jsonl"));
    size_t month_profile_history_size = (month_profile_history != NULL) ? cJSON_GetArraySize(month_profile_history) : 0;
    for(int n = month_profile_history_size; n > 0; n--) { // 从最后往前遍历
        cJSON *month_profile_history_item = cJSON_GetArrayItem(month_profile_history, n - 1);
        if(month_profile_history_item == NULL) break;

        char *month_profile_history_item_time = cJSON_GetObjectItemCaseSensitive(month_profile_history_item, "time")->valuestring;
        if(strncmp(month_str, month_profile_history_item_time, 7) == 0) { // 找到当月最新一版画像
            has_hit = 1;
            cJSON_AddStringToObject(input, "prev_profile", cJSON_PrintUnformatted(month_profile_history_item));
            break;
        }
    }
    free(month_profile_history);

    if(has_hit == 0) { // 如果没有当月曾经的画像，则初始化一份 json 发过去
        cJSON *new_profile = cJSON_CreateObject();
        cJSON_AddStringToObject(new_profile, "time", month_str);
        cJSON *profile = cJSON_AddObjectToObject(new_profile, "profile");
        cJSON_AddObjectToObject(profile, "兴趣权重");
        cJSON_AddObjectToObject(profile, "平台偏好");
        cJSON_AddStringToObject(profile, "摘要", "");
        cJSON_AddStringToObject(input, "prev_profile", cJSON_PrintUnformatted(new_profile));
        free(new_profile);
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    printf("\n\n\n【日志】 build_request_out_profile 返回：%s\n\n\n", out);
    return out;
}


char *build_request_out_user_line(void) {
    char *history = get_all_monthly_user_history();
    if (history == NULL) return NULL;
    

    cJSON *root = cJSON_CreateObject();
    cJSON *input = cJSON_AddObjectToObject(root, "inputs");
    cJSON_AddStringToObject(input, "query", history);

    free(history);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    printf("\n\n\n【日志】 build_request_out_user_line 返回：%s\n\n\n", out);
    return out;
}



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
/*
 * app.c —— 双击即用的 Web 入口（mongoose，127.0.0.1:5002）
 *
 * 流程：
 *   浏览器 GET /                → 返回 web/index.html
 *   其他页面通过本地接口读取数据，画像和聊天工作流通过 SSE 返回
 *
 * 编译：build_app.bat（定义 BUILD_SERVER，让 proxy.c 的 CLI main 不参与链接）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#ifdef _WIN32
    #include <windows.h>
#endif

#include "third_party/curl/include/curl/curl.h"
#include "third_party/mongoose/mongoose.h"

#include "utils.h"
#include "huawei.h"
#include "build_request_out.h"



// 随便聊聊工作流配置
#define WORKFLOW_FREETALK_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_FREETALK_PATH "/runtimes/agent-arts-74d693272f074826a68b31146f2a51cc/invocations/"




////////// 子线程：主线程不阻塞，子线程阻塞，防止等待工作流返回时前端完全卡住

typedef struct job {
    struct mg_connection *c;
    volatile int finished; // 子线程是否结束，方便主线程统一回收资源
    pthread_t tid; // 存储子线程的 ID
} job;


static job *pg_job_info = NULL; // 后续请始终保证：给工作流发送打包数据时，让这个指针始终指向打包数据的结构体的首项，以便 free


static void *worker_freetalk(void *arg) {
    char *req = (char *)arg;
    upload_and_sse(req, WORKFLOW_FREETALK_HOST, WORKFLOW_FREETALK_PATH, DATA_FILE("freetalk.jsonl"));
    free(req);
    pg_job_info->finished = 1;
}



///////// 主线程：循环，见main最后，每隔20ms把内存中新增内容发给浏览器

static void flush_job(void) {
    if (pg_job_info == NULL) return;

    stream chunk = move_push_stream(); // 取走子线程已攒的流式事件
    if (chunk.buf != NULL) {
        if (chunk.len > 0 && pg_job_info->c != NULL && !pg_job_info->c->is_closing) mg_http_write_chunk(pg_job_info->c, chunk.buf, chunk.len);
        free(chunk.buf);
    }

    // 子线程跑完，主线程统一收尾
    if (pg_job_info->finished) {
        pthread_join(pg_job_info->tid, NULL); // 等待 tid 直到返回 NULL，即线程彻底结束

        printf("【日志：子线程结束】");

        chunk = move_push_stream(); // 最后再取走子线程已攒的流式事件
        if (chunk.buf != NULL) {
            if (chunk.len > 0 && pg_job_info->c != NULL && !pg_job_info->c->is_closing) mg_http_write_chunk(pg_job_info->c, chunk.buf, chunk.len);
            free(chunk.buf);
        }

        if (pg_job_info->c != NULL) {
            mg_http_write_chunk(pg_job_info->c, "", 0); // 给前端 http 发结束
            pg_job_info->c->fn_data = NULL;
            pg_job_info->c->is_draining = 1; // 给 mongoose 发结束
        }

        free(pg_job_info);
        pg_job_info = NULL;
    }
}



////////////////////********** 👇点击按钮时触发，只跑一次👇 **********////////////////////

static void freetalk(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"busy\"}");
        return;
    }

    cJSON *body = cJSON_ParseWithLength(hm->body.buf, hm->body.len);

    cJSON *type_item = cJSON_GetObjectItemCaseSensitive(body, "type");
    const char *type = cJSON_IsString(type_item) ? type_item->valuestring : NULL;
    cJSON *cj_msg = cJSON_GetObjectItemCaseSensitive(body, "message");
    const char *say = cJSON_IsString(cj_msg) ? cj_msg->valuestring : NULL;
    if (type == NULL || strcmp(type, "free_free") != 0 || say == NULL) {
        cJSON_Delete(body);
        mg_http_reply(c, 400, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"invalid request\"}");
        return;
    }

    char *msg = build_request_out_freetalk_free(say);
    cJSON_Delete(body);
    if (msg == NULL) {
        mg_http_reply(c, 500, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"could not build request\"}");
        return;
    }

    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    pg_job_info = calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_freetalk, msg);
}



///////// 其它非主流业务逻辑👇

static void serve_file(struct mg_connection *c, const char *path, const char *type) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) { mg_http_reply(c, 404, "", "not found\n"); return; }

    long n = get_size(f);

    char *b = (char *)malloc((size_t)n + 1);
    if (b == NULL) { fclose(f); mg_http_reply(c, 500, "", "oom\n"); return; }
    fread(b, 1, (size_t)n, f);
    fclose(f);

    char hdr[128];
    snprintf(hdr, sizeof hdr, "Content-Type: %s\r\nCache-Control: no-store\r\n", type);
    mg_http_reply(c, 200, hdr, "%.*s", (int)n, b);   // %.*s 用长度输出，即输出长度 n 的字符串 b。可以防止内容中包含 \0 导致 char 被中断
    free(b);
}



static void read_jsonl(struct mg_connection *c, char *file) {
    FILE *f = fopen(file, "rb");
    if (f == NULL) {
        mg_http_reply(c, 200, "Content-Type: application/x-ndjson\r\n", "");
        return;
    }

    size_t n = get_size(f);

    char *s = (char *)malloc(n);
    if (s == NULL) { fclose(f); mg_http_reply(c, 500, "", "oom\n"); return; }
    fread(s, 1, n, f);

    fclose(f);

    mg_http_reply(c, 200, "Content-Type: application/x-ndjson; charset=utf-8\r\n" "Cache-Control: no-store\r\n", "%.*s", (int)n, s); // 整个文件一起发，前端循环
    free(s);
}





////////////////////********** 👇HTTP 路由👇 **********////////////////////

static int uri_is(struct mg_http_message *hm, const char *u) {
    return mg_strcmp(hm->uri, mg_str(u)) == 0;
}

static int method_is(struct mg_http_message *hm, const char *m) {
    return mg_strcmp(hm->method, mg_str(m)) == 0;
}

static void fn_http(struct mg_connection *c, int ev, void *ev_data) {
    if (ev == MG_EV_HTTP_MSG) {
        struct mg_http_message *hm = (struct mg_http_message *)ev_data;

        if (uri_is(hm, "/")) { // 页面本体
            serve_file(c, "web/index.html", "text/html; charset=utf-8");
        } else if (uri_is(hm, "/icon.ico")) { // 图标
            serve_file(c, "icon.ico", "image/x-icon");
        } else if (uri_is(hm, "/lib/marked.min.js")) { // Markdown 渲染库
            serve_file(c, "web/lib/marked.min.js", "application/javascript");
        } else if (uri_is(hm, "/freetalk")) { // 随便聊聊
            freetalk(c, hm);
        } else if (uri_is(hm, "/freetalk_history")) { // 随便聊聊历史聊天
            read_jsonl(c, DATA_FILE("freetalk.jsonl"));
        } else {
            mg_http_reply(c, 404, "Content-Type: text/plain\r\n", "not found\n");
        }
    } else if (ev == MG_EV_CLOSE && pg_job_info != NULL && c == pg_job_info->c) { // 某一条连接断开
        pg_job_info->c = NULL;
    }
}




int main(void) {
    #ifdef _WIN32
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
    #endif

    _mkdir(CBIN_DATA_DIR);

    if (!load_or_create_session_id(DATA_FILE("SID.txt"))) {
        fprintf(stderr, "启动失败：无法初始化工作流会话 ID\n");
        return 1;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    struct mg_mgr mgr;
    mg_mgr_init(&mgr);

    mg_http_listen(&mgr, "http://127.0.0.1:5002", fn_http, NULL); // 监听到有变化（前端主界面加载或按钮被点击）则回到这里，根据 URL 走 fn_http 路由

    /* 用 Edge 的 app 模式打开：独立窗口、无地址栏、不占浏览器标签页 */
    if ((INT_PTR)ShellExecuteA(NULL, "open", "msedge.exe", "--app=http://127.0.0.1:5002 --window-size=1260,750 --user-data-dir=C:/CBIN-C_data/edge-profile", NULL, SW_SHOWNORMAL) <= 32) {
        ShellExecuteA(NULL, "open", "http://127.0.0.1:5002", NULL, NULL, SW_SHOWNORMAL);/* 没装 Edge 就退回默认浏览器 */
    }

    for (;;) { // 主循环，20ms 循环一次
        mg_mgr_poll(&mgr, 20);
        flush_job(); // 将这 20ms 积攒的流式输出发送出去
    }
}
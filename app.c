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
#include <errno.h>
#include <pthread.h>

#ifdef _WIN32
    #include <windows.h>
#endif

#include "third_party/curl/include/curl/curl.h"
#include "third_party/mongoose/mongoose.h"

#include "utils.h"
#include "collector.h"
#include "huawei.h"
#include "build_request_out.h"


// 暂停推荐工作流
#if 0
#define WORKFLOW_RECOMMEND_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_RECOMMEND_PATH "/runtimes/agent-arts-4740621237ed409b9f1f94e536b840cf/invocations/"
#endif

// 画像工作流配置
#define WORKFLOW_USER_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_USER_PATH "/runtimes/agent-arts-f271c02d9cc3446a9d0c4ef3cce86877/invocations/"

// 画像折线图工作流配置
#define WORKFLOW_USER_LINE_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_USER_LINE_PATH "/runtimes/agent-arts-f68e0779df9e4ee3850df486cc0786dc/invocations/"

// 随便聊聊工作流配置
#define WORKFLOW_FREETALK_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_FREETALK_PATH "/runtimes/agent-arts-74d693272f074826a68b31146f2a51cc/invocations/"

#define EDGE_USERSCRIPT_SETTINGS_URL "edge://extensions/?id=iikmkjmpaadaobahmlepeloendndfphd"




////////// 子线程：主线程不阻塞，子线程阻塞，防止等待工作流返回时前端完全卡住

typedef struct job {
    struct mg_connection *c;
    volatile int finished; // 子线程是否结束，方便主线程统一回收资源
    pthread_t tid; // 存储子线程的 ID
} job;


static job *pg_job_info = NULL; // 后续请始终保证：给工作流发送打包数据时，让这个指针始终指向打包数据的结构体的首项，以便 free



#if 0
static void *worker_recommend(void *arg) {
    char *req = (char *)arg;
    if (req != NULL) upload_and_sse(req, WORKFLOW_RECOMMEND_HOST, WORKFLOW_RECOMMEND_PATH, DATA_FILE("analyze_history.jsonl")); // 阻塞子线程。跑的过程中，子线程一直在这里向 g_stream_info 里写东西，主循环会用 move_push_stream 从地址里掏
    free(req);
    pg_job_info->finished = 1; // 在外面由 pg_job_info 置回 0
}

static void *worker_recommend_answer(void *arg) {
    char *answer = (char *)arg;
    upload_and_sse(answer, WORKFLOW_RECOMMEND_HOST, WORKFLOW_RECOMMEND_PATH, DATA_FILE("analyze_history.jsonl"));
    free(answer);
    pg_job_info->finished = 1;
}
#endif

static void *worker_profile(void *arg) {
    char *month_str = (char *)arg;
    upload_and_sse(month_str, WORKFLOW_USER_HOST, WORKFLOW_USER_PATH, DATA_FILE("user.jsonl"));
    free(month_str);
    pg_job_info->finished = 1;
}

static void *worker_user_line(void *) {
    char *req = build_request_out_user_line();
    upload_and_sse(req, WORKFLOW_USER_LINE_HOST, WORKFLOW_USER_LINE_PATH, DATA_FILE("user_line.jsonl"));
    free(req);
    pg_job_info->finished = 1;
}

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

#if 0
static void start_recommend(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json\r\n", "{\"error\":\"busy\"}");
        return;
    }

    // 先发响应头
    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    cJSON *body = cJSON_ParseWithLength(hm->body.buf, hm->body.len);

    cJSON *lam_item = cJSON_GetObjectItemCaseSensitive(body, "lam");
    cJSON *dep_item = cJSON_GetObjectItemCaseSensitive(body, "dep");
    cJSON *ques_item = cJSON_GetObjectItemCaseSensitive(body, "ques");

    double lam = cJSON_IsNumber(lam_item) ? lam_item->valuedouble : 0.5;
    double dep = cJSON_IsNumber(dep_item) ? dep = dep_item->valuedouble : 0.5;
    int ques = cJSON_IsBool(ques_item) ? ques = ques_item->valueint : 0;

    char *req = build_request_out_recommend(lam, dep, ques);

    cJSON_Delete(body); // req 之后 delete，否则 lam, dep, ques 会悬空

    pg_job_info = (job *)calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_recommend, req); // 不阻塞主线程
}



static void start_recommend_answer(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json\r\n", "{\"error\":\"busy\"}");
        return;
    }
    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    char *answer = copy_string_n(hm->body.buf, hm->body.len);

    pg_job_info = calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_recommend_answer, answer);
}
#endif



static void start_profile(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json\r\n", "{\"error\":\"busy\"}");
        return;
    }
    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    char *month_str = copy_string_n(hm->body.buf, hm->body.len);

    pg_job_info = (job *)calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_profile, month_str);
}



static void start_user_line_update(struct mg_connection *c) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json\r\n", "{\"error\":\"busy\"}");
        return;
    }
    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    pg_job_info = calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_user_line, NULL);
}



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


static int open_url_edge(const char *url) {
    if (url == NULL || url[0] == '\0') return 0;
    int opened = 0;
    const char *local = getenv("LOCALAPPDATA");

    if (local != NULL) {
        char user_data[1024];
        int path_len = snprintf(user_data, sizeof user_data,
                                "%s\\Microsoft\\Edge\\User Data", local);
        if (path_len > 0 && (size_t)path_len < sizeof user_data) {
            DWORD attributes = GetFileAttributesA(user_data);
            if (attributes != INVALID_FILE_ATTRIBUTES &&
                (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                char params[3072];
                int params_len = snprintf(params, sizeof params,
                                          "--user-data-dir=\"%s\" \"%s\"",
                                          user_data, url);
                if (params_len > 0 && (size_t)params_len < sizeof params) {
                    opened = (INT_PTR)ShellExecuteA(
                        NULL, "open", "msedge.exe", params, NULL, SW_SHOWNORMAL) > 32;
                }
            }
        }
    }

    if (!opened) { // 没装 Edge / 目录不存在 / 启动失败：退回系统默认浏览器
        opened = (INT_PTR)ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL) > 32;
    }

    return opened;
}


static void handle_status(struct mg_connection *c) {
    cJSON *root = get_json_root(DATA_FILE("watch_history.json"));
    int total = (root != NULL) ? cJSON_GetArraySize(root) : 0;

    cJSON *out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "count", total);

    const char *title = "";
    cJSON *actions = cJSON_AddArrayToObject(out, "actions");

    cJSON *last = (root != NULL && total > 0) ? cJSON_GetArrayItem(root, total - 1) : NULL;
    if (last != NULL) {
        cJSON *t = cJSON_GetObjectItemCaseSensitive(last, "title");
        if (cJSON_IsString(t)) title = t->valuestring;

        static const struct { const char *key, *label; } acts[] = {
            {"liked",     "已点赞"},
            {"coin",      "已投币"},
            {"fav",       "已收藏"},
            {"attention", "已关注up主"}
        };
        for (size_t i = 0; i < sizeof acts / sizeof acts[0]; i++) {
            cJSON *v = cJSON_GetObjectItemCaseSensitive(last, acts[i].key);
            if (cJSON_IsBool(v) && v->valueint)
                cJSON_AddItemToArray(actions, cJSON_CreateString(acts[i].label));
        }
    }
    cJSON_AddStringToObject(out, "last_title", title);   /* title 指向 root 内部，要在 Delete 前用 */

    char *s = cJSON_PrintUnformatted(out);
    if (s != NULL) {
        mg_http_reply(c, 200, "Content-Type: application/json; charset=utf-8\r\n", "%s", s);
        free(s);
    } else {
        mg_http_reply(c, 500, "", "oom\n");
    }

    cJSON_Delete(out);
    cJSON_Delete(root);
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


///////// 引导三步👇
static void do_step1(struct mg_connection *c) {
    const char *url = "https://microsoftedge.microsoft.com/addons/detail/%E7%AF%A1%E6%94%B9%E7%8C%B4/iikmkjmpaadaobahmlepeloendndfphd";
    if (!open_url_edge(url)) {
        mg_http_reply(c, 500, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"无法启动浏览器\"}");
        return;
    }

    mg_http_reply(c, 204, "Cache-Control: no-store\r\n", "");   // 204 无响应体，前端 fetch 不跳转
}

static void do_step2(struct mg_connection *c) {
    FILE *script = fopen("web/cbin_collector.user.js", "rb");
    if (script == NULL) {
        mg_http_reply(c, 404, "Content-Type: application/json; charset=utf-8\r\n",
                      "{\"error\":\"找不到采集脚本\"}");
        return;
    }
    fclose(script);

    const char *url = "http://127.0.0.1:5002/open_step2/cbin_collector.user.js";
    if (!open_url_edge(url)) {
        mg_http_reply(c, 500, "Content-Type: application/json; charset=utf-8\r\n",
                      "{\"error\":\"无法打开采集脚本页面\"}");
        return;
    }

    mg_http_reply(c, 202, "Cache-Control: no-store\r\n", "");
}

static int is_edge_window(HWND window) {
    DWORD process_id = 0;
    GetWindowThreadProcessId(window, &process_id);
    if (process_id == 0) return 0;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
    if (process == NULL) return 0;

    char path[MAX_PATH];
    DWORD path_len = sizeof path;
    int is_edge = 0;
    if (QueryFullProcessImageNameA(process, 0, path, &path_len)) {
        const char *name = strrchr(path, '\\');
        is_edge = _stricmp(name != NULL ? name + 1 : path, "msedge.exe") == 0;
    }

    CloseHandle(process);
    return is_edge;
}

#define MAX_TRACKED_EDGE_WINDOWS 128

typedef struct edge_window_snapshot {
    HWND windows[MAX_TRACKED_EDGE_WINDOWS];
    size_t count;
    int overflow;
} edge_window_snapshot;

typedef struct new_edge_window_search {
    const edge_window_snapshot *before_launch;
    HWND found;
} new_edge_window_search;

static BOOL CALLBACK snapshot_edge_windows(HWND window, LPARAM data) {
    edge_window_snapshot *snapshot = (edge_window_snapshot *)data;
    if (!is_edge_window(window)) return TRUE;

    if (snapshot->count == MAX_TRACKED_EDGE_WINDOWS) {
        snapshot->overflow = 1;
        return FALSE;
    }

    snapshot->windows[snapshot->count++] = window;
    return TRUE;
}

static int edge_window_was_present(HWND window, const edge_window_snapshot *snapshot) {
    for (size_t i = 0; i < snapshot->count; i++) {
        if (snapshot->windows[i] == window) return 1;
    }
    return 0;
}

static BOOL CALLBACK find_new_edge_window(HWND window, LPARAM data) {
    new_edge_window_search *search = (new_edge_window_search *)data;
    if (IsWindowVisible(window) && is_edge_window(window) &&
        !edge_window_was_present(window, search->before_launch)) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}

static int copy_text_to_clipboard(const char *text) {
    SIZE_T size = strlen(text) + 1;
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
    if (memory == NULL) return 0;

    char *copy = (char *)GlobalLock(memory);
    if (copy == NULL) {
        GlobalFree(memory);
        return 0;
    }
    memcpy(copy, text, size);
    GlobalUnlock(memory);

    for (int attempt = 0; attempt < 20; attempt++) {
        if (OpenClipboard(NULL)) {
            EmptyClipboard();
            HANDLE result = SetClipboardData(CF_TEXT, memory);
            CloseClipboard();
            if (result != NULL) return 1;
            GlobalFree(memory);
            return 0;
        }
        Sleep(50);
    }

    GlobalFree(memory);
    return 0;
}

static void *worker_open_userscript_settings(void *arg) {
    (void)arg;
    const char *local = getenv("LOCALAPPDATA");
    if (local == NULL) {
        fprintf(stderr, "【设置】无法读取 LOCALAPPDATA，未打开 Edge 设置页\n");
        return NULL;
    }

    char user_data[1024], params[2048];
    snprintf(user_data, sizeof user_data, "%s\\Microsoft\\Edge\\User Data", local);
    snprintf(params, sizeof params, "--user-data-dir=\"%s\" --new-window about:blank", user_data);

    edge_window_snapshot before_launch = {0};
    EnumWindows(snapshot_edge_windows, (LPARAM)&before_launch);
    if (before_launch.overflow) {
        fprintf(stderr, "【设置】Edge 窗口过多，无法可靠识别新窗口\n");
        return NULL;
    }

    if ((INT_PTR)ShellExecuteA(NULL, "open", "msedge.exe", params, NULL, SW_SHOWNORMAL) <= 32) {
        fprintf(stderr, "【设置】无法启动 Edge\n");
        return NULL;
    }

    HWND edge_window = NULL;
    for (int attempt = 0; attempt < 100 && edge_window == NULL; attempt++) {
        new_edge_window_search search = {&before_launch, NULL};
        EnumWindows(find_new_edge_window, (LPARAM)&search);
        edge_window = search.found;
        if (edge_window == NULL) Sleep(100);
    }
    if (edge_window == NULL) {
        fprintf(stderr, "【设置】未找到 Edge 窗口，未模拟键盘输入\n");
        return NULL;
    }

    ShowWindow(edge_window, SW_RESTORE);
    BringWindowToTop(edge_window);
    SetForegroundWindow(edge_window);
    for (int attempt = 0; attempt < 20 && GetForegroundWindow() != edge_window; attempt++) Sleep(50);
    if (GetForegroundWindow() != edge_window) {
        fprintf(stderr, "【设置】Edge 未取得前台焦点，未模拟键盘输入\n");
        return NULL;
    }

    if (!copy_text_to_clipboard(EDGE_USERSCRIPT_SETTINGS_URL)) {
        fprintf(stderr, "【设置】无法复制扩展设置地址，未模拟键盘输入\n");
        return NULL;
    }

    Sleep(250);
    INPUT keys[10] = {0};
    const WORD virtual_keys[] = {
        VK_CONTROL, 'L', 'L', VK_CONTROL,
        VK_CONTROL, 'V', 'V', VK_CONTROL,
        VK_RETURN, VK_RETURN
    };
    const DWORD key_flags[] = {
        0, 0, KEYEVENTF_KEYUP, KEYEVENTF_KEYUP,
        0, 0, KEYEVENTF_KEYUP, KEYEVENTF_KEYUP,
        0, KEYEVENTF_KEYUP
    };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        keys[i].type = INPUT_KEYBOARD;
        keys[i].ki.wVk = virtual_keys[i];
        keys[i].ki.dwFlags = key_flags[i];
    }

    if (SendInput((UINT)(sizeof keys / sizeof keys[0]), keys, sizeof keys[0]) !=
        sizeof keys / sizeof keys[0]) {
        fprintf(stderr, "【设置】向 Edge 发送粘贴按键失败\n");
        return NULL;
    }

    printf("【设置】已在 Edge 中粘贴并打开 Tampermonkey 扩展设置\n");
    return NULL;
}

static void do_step3(struct mg_connection *c) {
    pthread_t tid;
    pthread_create(&tid, NULL, worker_open_userscript_settings, NULL);
    pthread_detach(tid);
    mg_http_reply(c, 202, "Cache-Control: no-store\r\n", "");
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
        } else if (uri_is(hm, "/do_step1")) { // 配置引导 1，安装油猴
            do_step1(c);
        } else if (uri_is(hm, "/do_step2")) { // 配置引导 2，导入脚本
            do_step2(c);
        } else if (uri_is(hm, "/open_step2/cbin_collector.user.js")) { // 油猴采集脚本，需要 do_step2 后再推送一次
            serve_file(c, "web/cbin_collector.user.js", "application/javascript; charset=utf-8");
        } else if (uri_is(hm, "/do_step3")) { // 配置引导 3，开启权限
            do_step3(c);
        } else if (uri_is(hm, "/status")) { // 刷新前端最近观看界面
            handle_status(c);
#if 0
        } else if (uri_is(hm, "/recommend") && method_is(hm, "POST")) { // 点击“开始推荐”
            start_recommend(c, hm);
        } else if (uri_is(hm, "/recommend/answer")) { // 提交用户回答追问的输入
            start_recommend_answer(c, hm);
#endif
        } else if (uri_is(hm, "/recommendations")) { // 历史推荐列表
            read_jsonl(c, DATA_FILE("analyze_history.jsonl"));
        } else if (uri_is(hm, "/update_profile")) { // 点击更新画像
            start_profile(c, hm);
        } else if (uri_is(hm, "/freetalk")) { // 随便聊聊
            freetalk(c, hm);
        } else if (uri_is(hm, "/freetalk_history")) { // 随便聊聊历史聊天
            read_jsonl(c, DATA_FILE("freetalk.jsonl"));
        } else if (uri_is(hm, "/doctors")) { // 心理咨询信息
            serve_file(c, DATA_FILE("doctor.jsonl"), "application/x-ndjson; charset=utf-8");
        } else if (uri_is(hm, "/update_user_line") && method_is(hm, "POST")) { // 用户画像变化线更新
            start_user_line_update(c);
        } else if (uri_is(hm, "/profiles")) { // 历史画像侧边栏
            read_jsonl(c, DATA_FILE("user.jsonl"));
        } else if (uri_is(hm, "/user_line")) { // 兴趣强度趋势
            serve_file(c, DATA_FILE("user_line.jsonl"), "application/x-ndjson; charset=utf-8");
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

    mg_http_listen(&mgr, "http://127.0.0.1:5000", collector_bilibili, NULL); // 监听到有变化（油猴脚本每秒回传）则回到这里
    mg_http_listen(&mgr, "http://127.0.0.1:5001", collector_zhihu, NULL); // 监听到有变化（油猴脚本每秒回传）则回到这里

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
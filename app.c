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
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
#endif

#include "third_party/curl/include/curl/curl.h"
#include "third_party/mongoose/mongoose.h"
#include "third_party/cJSON/cJSON.h"

#include "utils.h"
#include "huawei.h"
#include "build_request_out.h"



// 随便聊聊工作流配置
#define WORKFLOW_FREETALK_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define WORKFLOW_FREETALK_PATH "/runtimes/agent-arts-c62f6d63feaf4154a13c1a08fdf96dd9/invocations/"




////////// 子线程：主线程不阻塞，子线程阻塞，防止等待工作流返回时前端完全卡死

typedef struct job {
    struct mg_connection *c;
    volatile int finished; // 子线程是否结束，方便主线程统一回收资源
    pthread_t tid; // 存储子线程的 ID
} job;

typedef struct msg_img {
    char *msg;
    char *img;
} msg_img;

typedef struct image_upload_job {
    struct mg_connection *c;
    volatile int finished;
    pthread_t tid;
    char *data_url;
    char *url;
    char *error;
    int success;
} image_upload_job;

static job *pg_job_info = NULL; // 后续请始终保证：给工作流发送打包数据时，让这个指针始终指向打包数据的结构体的首项，以便 free
static image_upload_job *pg_image_upload_job = NULL;


static void *worker_freetalk(void *arg) {
    msg_img *task = (msg_img *)arg;
    char *req = build_request_out_freetalk_free(task->msg, task->img);
    if (req == NULL) {
        push_stream_error("无法构造工作流请求");
    } else {
        upload_and_sse(req, WORKFLOW_FREETALK_HOST, WORKFLOW_FREETALK_PATH, DATA_FILE("freetalk.jsonl"));
    }
    free(req);
    free(task->img);
    free(task->msg);
    free(task);
    pg_job_info->finished = 1;
    return NULL;
}

static void *worker_image(void *arg) {
    image_upload_job *upload = (image_upload_job *)arg;
    upload->success = upload_agentarts_image(upload->data_url, &upload->url, &upload->error);
    free(upload->data_url);
    upload->data_url = NULL;
    upload->finished = 1;
    return NULL;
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
            pg_job_info->c->is_draining = 1; // 让 mongoose 发结束
        }

        free(pg_job_info);
        pg_job_info = NULL;
    }
}




static void flush_image_upload_job(void) {
    if (pg_image_upload_job == NULL || !pg_image_upload_job->finished) return;

    image_upload_job *upload = pg_image_upload_job;
    pthread_join(upload->tid, NULL);
    if (upload->c != NULL && !upload->c->is_closing) {
        cJSON *response = cJSON_CreateObject();
        int upload_success = upload->success && upload->url != NULL;
        cJSON *field = upload_success
            ? cJSON_AddStringToObject(response, "url", upload->url)
            : cJSON_AddStringToObject(response, "error", upload->error == NULL ? "图片上传失败" : upload->error);
        char *json = field == NULL ? NULL : cJSON_PrintUnformatted(response);
        if (json == NULL) {
            mg_http_reply(upload->c, 500, "Content-Type: text/plain; charset=utf-8\r\n", "无法构造上传响应");
        } else {
            mg_http_reply(upload->c, upload_success ? 200 : 502, "Content-Type: application/json; charset=utf-8\r\n", "%s", json);
            free(json);
        }
        cJSON_Delete(response);
    }

    free(upload->data_url);
    free(upload->url);
    free(upload->error);
    free(upload);
    pg_image_upload_job = NULL;
}





////////////////////********** 👇 点击按钮时触发，只跑一次 **********////////////////////

static void freetalk(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_job_info != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"busy\"}");
        return;
    }
    mg_printf(c, "HTTP/1.1 200 OK\r\n" "Content-Type: text/event-stream\r\n" "Cache-Control: no-cache\r\n" "Connection: close\r\n" "Transfer-Encoding: chunked\r\n\r\n");

    cJSON *body = cJSON_ParseWithLength(hm->body.buf, hm->body.len);
    cJSON *msg_item = cJSON_GetObjectItemCaseSensitive(body, "msg");
    cJSON *img_item = cJSON_GetObjectItemCaseSensitive(body, "img");
    const char *msg = cJSON_IsString(msg_item) ? msg_item->valuestring : NULL;
    const char *img = cJSON_IsString(img_item) ? img_item->valuestring : NULL;

    msg_img *task = calloc(1, sizeof *task);
    task->msg = (msg == NULL) ? NULL : copy_string(msg);
    task->img = (img == NULL) ? NULL : copy_string(img);
    cJSON_Delete(body);

    pg_job_info = calloc(1, sizeof *pg_job_info);
    pg_job_info->c = c;
    pthread_create(&pg_job_info->tid, NULL, worker_freetalk, task);
}




static void upload_image(struct mg_connection *c, struct mg_http_message *hm) {
    if (pg_image_upload_job != NULL) {
        mg_http_reply(c, 409, "Content-Type: application/json; charset=utf-8\r\n", "{\"error\":\"busy\"}");
        return;
    }

    cJSON *body = cJSON_ParseWithLength(hm->body.buf, hm->body.len);
    cJSON *image_item = body == NULL ? NULL : cJSON_GetObjectItemCaseSensitive(body, "img");

    image_upload_job *upload = calloc(1, sizeof *upload);
    upload->data_url = copy_string(image_item->valuestring);
    cJSON_Delete(body);
    upload->c = c;
    pg_image_upload_job = upload;

    pthread_create(&upload->tid, NULL, worker_image, upload);
}



///////// 其它非主流业务逻辑👇

static int face_probe(const char *host, int port); // 前置声明：本机 5003 探活
static void serve_file(struct mg_connection *c, const char *path, const char *type) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) { mg_http_reply(c, 404, "", "not found\n"); return; }

    long n = get_size(f);

    char *b = (char *)malloc((size_t)n + 1);
    if (b == NULL) { fclose(f); mg_http_reply(c, 500, "", "oom\n"); return; }
    fread(b, 1, (size_t)n, f);
    fclose(f);

    char hdr[160];
    snprintf(hdr, sizeof hdr,
             "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\n"
             "Connection: close\r\nCache-Control: no-store\r\n\r\n",
             type, n);
    /* 二进制安全：图片里含 \0，不能走 %.*s 的字符串输出 */
    mg_send(c, hdr, strlen(hdr));
        mg_send(c, b, (size_t)n);   // %.*s 用长度输出，即输出长度为 n 的字符串 b。可以防止内容中包含 \0 导致 char 被截断
    c->is_draining = 1;   /* 手工发的原始响应，发完即关，避免 keep-alive 错乱 */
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

    mg_http_reply(c, 200, "Content-Type: application/x-ndjson; charset=utf-8\r\n" "Cache-Control: no-store\r\n", "%.*s", (int)n, s); // 整个文件一起发，前端循环读取
    free(s);
}





////////////////////********** 👇HTTP 路由👇 **********////////////////////

static int uri_is(struct mg_http_message *hm, const char *u) {
    return mg_strcmp(hm->uri, mg_str(u)) == 0;
}

static int method_is(struct mg_http_message *hm, const char *m) {
    return mg_strcmp(hm->method, mg_str(m)) == 0;
}

/* 3D 服务地址（face_server.txt 下发）：空 = 本机 127.0.0.1:5003 */
static char g_face_server[256] = "";
static char g_face_token[128] = "";

static void fn_http(struct mg_connection *c, int ev, void *ev_data) {
    if (ev == MG_EV_HTTP_MSG) {
        struct mg_http_message *hm = (struct mg_http_message *)ev_data;

        if (uri_is(hm, "/")) { // 页面本体
            serve_file(c, "web/index.html", "text/html; charset=utf-8");
        } else if (uri_is(hm, "/icon.ico")) { // 图标
            serve_file(c, "icon.ico", "image/x-icon");
        } else if (uri_is(hm, "/lib/marked.min.js")) { // Markdown 渲染库
            serve_file(c, "web/lib/marked.min.js", "application/javascript");
        } else if (uri_is(hm, "/lib/three.min.js")) { // 3D 渲染库
            serve_file(c, "web/lib/three.min.js", "application/javascript");
        } else if (uri_is(hm, "/lib/OrbitControls.js")) { // 3D 轨道控制
            serve_file(c, "web/lib/OrbitControls.js", "application/javascript");
        } else if (uri_is(hm, "/api/faceserver")) { // 3D 服务地址
            char body[640];
            // 一律用 face_server.json 配的地址：本机也走公网，方便模拟远程客户端
            snprintf(body, sizeof body, "{\"server\":\"%s\",\"token\":\"%s\"}", g_face_server, g_face_token);
            mg_http_reply(c, 200, "Content-Type: application/json\r\nCache-Control: no-store\r\n", "%s", body);
        } else if (uri_is(hm, "/demo.jpg")) { // 演示用示例图（3D 面板自检）
            serve_file(c, "web/demo.jpg", "image/jpeg");
        } else if (uri_is(hm, "/freetalk")) { // 随便聊聊
            freetalk(c, hm);
        } else if (uri_is(hm, "/upload_image")) {
            upload_image(c, hm);
        } else if (uri_is(hm, "/freetalk_history")) { // 随便聊聊历史聊天
            read_jsonl(c, DATA_FILE("freetalk.jsonl"));
        } else {
            mg_http_reply(c, 404, "Content-Type: text/plain\r\n", "not found\n");
        }
    } else if (ev == MG_EV_CLOSE) {
        if (pg_job_info != NULL && c == pg_job_info->c) pg_job_info->c = NULL;
        if (pg_image_upload_job != NULL && c == pg_image_upload_job->c) pg_image_upload_job->c = NULL;
    }
}




/* 3D 服务地址：由 exe 同目录下发的配置文件决定，优先 face_server.json：
    { "server": "https://xxx.cpolar.top", "token": "可选口令" }
   兼容旧的 face_server.txt（首行地址，token=xxx 一行）。
   都没有则用本机 127.0.0.1:5003。*/
static void load_face_server_cfg(void) {
    /* 取 exe 同目录的绝对路径，避免依赖启动时的当前工作目录 */
    char exe[512] = "";
    char dir[512] = ".";
    DWORD nl = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (nl > 0 && nl < sizeof exe) {
        char *slash = strrchr(exe, '\\');
        if (slash != NULL) {
            *slash = '\0';
            snprintf(dir, sizeof dir, "%s", exe);
        }
    }

    const char *names[] = { "face_server.json", "face_server.txt" };
    char path[512];
    char buf[4096];
    size_t got = 0;
    FILE *f = NULL;
    for (int i = 0; i < 2 && f == NULL; i++) {
        snprintf(path, sizeof path, "%s\\%s", dir, names[i]);
        f = fopen(path, "rb");
        if (f == NULL) { /* exe 在 dist\ 时再看上一级 */
            snprintf(path, sizeof path, "%s\\..\\%s", dir, names[i]);
            f = fopen(path, "rb");
        }
    }
    if (f == NULL) return;
    got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[got] = '\0';

    char *q = buf;
    if ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBB && (unsigned char)q[2] == 0xBF)
        q += 3; /* 跳过 UTF-8 BOM */
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;

    if (q[0] == '{') { /* JSON 格式 */
        cJSON *j = cJSON_Parse(q);
        if (j != NULL) {
            cJSON *s = cJSON_GetObjectItemCaseSensitive(j, "server");
            cJSON *t = cJSON_GetObjectItemCaseSensitive(j, "token");
            if (cJSON_IsString(s) && s->valuestring) snprintf(g_face_server, sizeof g_face_server, "%s", s->valuestring);
            if (cJSON_IsString(t) && t->valuestring) snprintf(g_face_token, sizeof g_face_token, "%s", t->valuestring);
            cJSON_Delete(j);
        }
        return;
    }

    /* 兼容旧 txt：首行为地址，token=xxx 为口令，# 开头为注释 */
    char *save = NULL;
    for (char *line = strtok_s(q, "\r\n", &save); line != NULL; line = strtok_s(NULL, "\r\n", &save)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        size_t len = strlen(p);
        while (len > 0 && p[len - 1] == ' ') p[--len] = '\0';
        if (len == 0 || p[0] == '#') continue;
        if (strncmp(p, "token=", 6) == 0) {
            snprintf(g_face_token, sizeof g_face_token, "%s", p + 6);
            continue;
        }
        if (g_face_server[0] == '\0') snprintf(g_face_server, sizeof g_face_server, "%s", p);
    }
}

static int face_server_is_remote(void) {
    if (g_face_server[0] == '\0') return 0;
    if (strstr(g_face_server, "127.0.0.1") != NULL) return 0;
    if (strstr(g_face_server, "localhost") != NULL) return 0;
    return 1;
}

/* 探活 host:port（host 可以是域名或 IPv4 字面量，支持 cpolar 之类的外网域名） */
static int face_probe(const char *host, int port) {
    struct addrinfo hints, *res = NULL;
    ZeroMemory(&hints, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char svc[16];
    snprintf(svc, sizeof svc, "%d", port);
    if (getaddrinfo(host, svc, &hints, &res) != 0 || res == NULL) return 0;

    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        freeaddrinfo(res);
        return 0;
    }

    int ok = 0;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb); /* 非阻塞，最多等 800ms，避免远端不可达时卡启动 */
    if (connect(s, res->ai_addr, (int)res->ai_addrlen) == 0) {
        ok = 1;
    } else {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(s, &wf);
            struct timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 800 * 1000;
            if (select(0, NULL, &wf, NULL, &tv) > 0) {
                int soerr = 0, optlen = (int)sizeof soerr;
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&soerr, &optlen);
                ok = (soerr == 0);
            }
        }
    }
    closesocket(s);
    freeaddrinfo(res);
    return ok;
}

/* "http://1.2.3.4:5003" / "https://xxx.cpolar.top" / "1.2.3.4:5003"
   如 host="1.2.3.4", port=5003（https 无端口时取 443）。*/
static void parse_face_server(char *host, size_t hn, int *port) {
    const char *q = g_face_server;
    int https = 0;
    if (strncmp(q, "http://", 7) == 0) {
        q += 7;
    } else if (strncmp(q, "https://", 8) == 0) {
        q += 8;
        https = 1;
    }
    size_t n = strlen(q);
    const char *slash = strchr(q, '/');
    if (slash != NULL) n = (size_t)(slash - q); /* 去掉路径 */
    if (port) *port = https ? 443 : 5003;

    const char *colon = NULL;
    for (size_t i = 0; i < n; i++)
        if (q[i] == ':') colon = q + i;
    if (colon != NULL) {
        int pn = atoi(colon + 1);
        if (pn > 0 && pn < 65536) {
            if (port) *port = pn;
            n = (size_t)(colon - q);
        }
    }
    if (n > hn - 1) n = hn - 1;
    memcpy(host, q, n);
    host[n] = '\0';
}

/* 启动本地 3D 重建服务（facer_bridge.py）；已在监听或已配置远端则跳过。
   路径可用环境变量 FACER_BRIDGE_PY / FACER_BRIDGE_SCRIPT 覆盖。*/
static void ensure_face_bridge(void) {
    if (face_server_is_remote()) {
        char host[128];
        int port = 5003;
        parse_face_server(host, sizeof host, &port);
        if (face_probe(host, port)) {
            printf("[3D] 远端服务 %s:%d 可用，本机不启动 Python\n", host, port);
            return;
        }
        printf("[3D] 远端 %s:%d 连不上，尝试本机兜底\n", host, port);
    }

    SOCKET probe = socket(AF_INET, SOCK_STREAM, 0);
    if (probe != INVALID_SOCKET) {
        struct sockaddr_in addr = {0};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(5003);
        addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        int alive = (connect(probe, (struct sockaddr *)&addr, sizeof addr) == 0);
        closesocket(probe);
        if (alive) {
            printf("[3D] 重建服务已在运行\n");
            return;
        }
    }

    const char *py = getenv("FACER_BRIDGE_PY");
    const char *script = getenv("FACER_BRIDGE_SCRIPT");
    if (py == NULL || py[0] == '\0') py = "D:\\Desktop\\3DDFA-V3\\.venv\\Scripts\\python.exe";
    if (script == NULL || script[0] == '\0') script = "D:\\Desktop\\3DDFA-V3\\facer_bridge.py";

    char cmd[1024];
    if (g_face_token[0] != '\0') {
        snprintf(cmd, sizeof cmd, "\"%s\" \"%s\" --host 0.0.0.0 --port 5003 --token %s", py, script, g_face_token);
    } else {
        snprintf(cmd, sizeof cmd, "\"%s\" \"%s\" --host 0.0.0.0 --port 5003", py, script);
    }

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    ZeroMemory(&pi, sizeof pi);

    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL,
                       "D:\\Desktop\\3DDFA-V3", &si, &pi)) {
        printf("[3D] 已启动重建服务 pid=%lu（首次加载模型约 20 秒）\n", (unsigned long)pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        fprintf(stderr, "[3D] 重建服务启动失败 error=%lu，可手动运行 facer_bridge.py\n",
                (unsigned long)GetLastError());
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

    load_face_server_cfg(); // 读 face_server.txt（有远端就直连，没有就本机）
    ensure_face_bridge(); // 拉起 3D 重建服务（异步加载模型，前端会显示“启动中”）

    /* 用 Edge 的 app 模式打开：独立窗口、无地址栏、不占浏览器标签。*/
    if ((INT_PTR)ShellExecuteA(NULL, "open", "msedge.exe", "--app=http://127.0.0.1:5002 --window-size=1520,900 --user-data-dir=C:/CBIN-C_data/edge-profile", NULL, SW_SHOWNORMAL) <= 32) {
        ShellExecuteA(NULL, "open", "http://127.0.0.1:5002", NULL, NULL, SW_SHOWNORMAL);/* 没装 Edge 就退回默认浏览器 */
    }

    for (;;) { // 主循环，20ms 循环一次
        mg_mgr_poll(&mgr, 20);
        flush_job(); // 将这 20ms 积攒的流式输出发送出去
        flush_image_upload_job();
    }
}

#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit
#include <string.h>  // strlen, strcmp, memcpy
#include <pthread.h>
#include <time.h>
#include <share.h>
#include <errno.h>

#include <openssl/hmac.h> // 算签名用
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <winsock2.h>
#include <windows.h>

#include "third_party/cJSON/cJSON.h"
#include "third_party/curl/include/curl/curl.h"

#include "utils.h"
#include "huawei.h"


#define AK "HPUA4D352H35XLAUWGBS"
#define SK "V4k3NBfS5roKcIC5z8OstqcBVM92zfBLIFkFwc9F"


// 算签名用
static void to_hex(const unsigned char *in, int n, char *out){
    for (int i = 0; i < n; i++) sprintf(out + i*2, "%02x", in[i]);
    out[n*2] = '\0';
}

static void hkdf_hex(const char *scope, char out[65]){
    unsigned char prk[32], t[32], buf[256];
    HMAC(EVP_sha256(), AK, strlen(AK), (unsigned char*)SK, strlen(SK), prk, NULL);
    int n = strlen(scope);
    memcpy(buf, scope, n);
    buf[n] = 1;                                        // HKDF-Expand 的计数器
    HMAC(EVP_sha256(), prk, 32, buf, n + 1, t, NULL);
    to_hex(t, 32, out);                                // 64 个 hex 字符，作为最终 key
}





static cJSON *item = NULL; // 用于存放落盘最终历史的json

static void init_item(void) {
    item = cJSON_CreateObject();
    char time[32];
    get_time_str(time, sizeof time);
    cJSON_AddStringToObject(item, "time", time);
}


static void add_item_in_jsonl(const void *raw_history_file) {
    char *history_file = (char *)raw_history_file;
    char *chared_item = cJSON_PrintUnformatted(item);
    if(chared_item != NULL){
        FILE *f = _fsopen(history_file, "ab", _SH_DENYNO); // 二进制追加
        if(f != NULL){
            fprintf(f, "%s\n", chared_item);
            fclose(f);
        }
        free(chared_item);
    }
}




static pthread_mutex_t g_stream_mu = PTHREAD_MUTEX_INITIALIZER; // 锁，下面两段被锁包围的区域不能并行
static stream g_stream_info = {NULL, 0, 64 * 1024};

static void push_stream(const char *type, const char *text) {
    if (text == NULL || text[0] == '\0') return;

    cJSON *ev = cJSON_CreateObject(); // 把一个一个字都包装成这样，data: {"type"{...},"text"{...}} ，前端分流与累加
    cJSON_AddStringToObject(ev, "type", type);
    cJSON_AddStringToObject(ev, "text", text);

    pthread_mutex_lock(&g_stream_mu);

    if(g_stream_info.buf == NULL) g_stream_info.buf = malloc(g_stream_info.cap);
    char *line = cJSON_PrintUnformatted(ev);
    if(line != NULL) appendf(&g_stream_info.buf, &g_stream_info.cap, &g_stream_info.len, "data: %s\n\n", line);
    free(line);

    pthread_mutex_unlock(&g_stream_mu);

    cJSON_Delete(ev);
}

stream move_push_stream() { // 主线程来掏东西了
    stream out;
    pthread_mutex_lock(&g_stream_mu);
    out = g_stream_info;
    g_stream_info.buf = NULL;
    g_stream_info.len = 0;
    g_stream_info.cap = 64 * 1024;
    pthread_mutex_unlock(&g_stream_mu);
    return out;
}


static char g_line[65536]; // 行缓冲容量
static size_t g_line_len = 0;


static void write_data(const char* history_file) { // 流式输出攒够一整行后，进行初步解析与再包装。这一行包含零星几个流式输出的词，需要再次包装成更容易分拣的形式发给前端，前端累加
    if(strncmp(g_line, "data: ", 6) != 0) return; // 剔除不含data的行
    cJSON *data = cJSON_Parse(g_line + 6);
    if(data == NULL) return;

    if(item == NULL) init_item();

    cJSON *data_data = cJSON_GetObjectItemCaseSensitive(data, "data");
    if(data_data != NULL) {

        cJSON *data_data_nodetype = cJSON_GetObjectItemCaseSensitive(data_data, "node_type");
        if(data_data_nodetype != NULL) {
            char *node_type = data_data_nodetype->valuestring;
            if(strcmp(node_type, "LLM") == 0) { // 思考

                cJSON *data_data_reasoning = cJSON_GetObjectItemCaseSensitive(data_data, "reasoning_content");
                if(data_data_reasoning != NULL) {
                    char *data_data_reasoning_string = data_data_reasoning->valuestring;
                    size_t data_data_text_reasoning_len = strlen(data_data_reasoning_string);
                    if(data_data_text_reasoning_len != 0) { // 非空块
                        if(data_data_text_reasoning_len < 256) { // 思考流式：推给前端
                            push_stream("reasoning", data_data_reasoning_string); // 只发其中的有效内容字符串
                        } else { // 思考最终：并进待落盘记录，不推流式前端
                            cJSON_AddStringToObject(item, "reasoning", data_data_reasoning_string);
                        }
                    }
                }

            } else { // if(strcmp(node_type, "End") == 0) 正文 有些中间节点返回的 SSE 的 node_type 貌似并不是 End

                cJSON *data_data_text = cJSON_GetObjectItemCaseSensitive(data_data, "text");
                if(cJSON_IsString(data_data_text) && data_data_text->valuestring[0] != '\0') { // 正文流式：推给前端
                    push_stream("content", data_data_text->valuestring);
                }
                cJSON *data_data_summary = cJSON_GetObjectItemCaseSensitive(data_data, "summary");
                if(cJSON_IsString(data_data_summary) && data_data_summary->valuestring[0] != '\0') { // 正文最终：并进待落盘记录，不推前端
                    cJSON_AddStringToObject(item, "content", data_data_summary->valuestring);
                    if(history_file != NULL) add_item_in_jsonl(history_file); // 写入历史记录文件
                    cJSON_Delete(item);
                    item = NULL;
                }

            }

        }
    }
    cJSON_Delete(data);
}



// 指定数据返回后的处理方式
static size_t onsse(char *p, size_t s, size_t n, void *history_file){ // 数据块起始地址，每个元素大小(一般为1)，总共多少元素，CURLOPT_WRITEDATA接入的指针，最后是落盘文件名称（必须void *
    size_t real = s * n; // 字节数

    for(size_t i = 0; i < real; i++){
        char ch = p[i];
        if(ch == '\n'){ // 攒够一行
            g_line[g_line_len] = '\0'; // 补0，构成完整一行json
            g_line_len = 0; // 清空缓冲

            write_data(history_file);

        }else{ // 没攒够，继续攒
            g_line[g_line_len] = ch;
            g_line_len ++;
        }
    }
    return real;
}



static char g_session_id[33];

static int is_valid_session_id(const char *session_id) {
    if (strlen(session_id) != 32) return 0;
    for (size_t i = 0; i < 32; i++) {
        if (!((session_id[i] >= '0' && session_id[i] <= '9') ||
              (session_id[i] >= 'a' && session_id[i] <= 'f') ||
              (session_id[i] >= 'A' && session_id[i] <= 'F'))) {
            return 0;
        }
    }
    return 1;
}

static int read_session_id_file(const char *path, char session_id[33]) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) return errno == ENOENT ? 0 : -1;

    char contents[64];
    size_t length = fread(contents, 1, sizeof contents - 1, file);
    int extra_data = fgetc(file);
    int read_failed = ferror(file);
    int close_failed = fclose(file) != 0;
    if (read_failed || close_failed) return -1;
    if (extra_data != EOF) return 0;

    while (length > 0 && (contents[length - 1] == '\r' || contents[length - 1] == '\n')) {
        length--;
    }
    contents[length] = '\0';
    if (!is_valid_session_id(contents)) return 0;

    memcpy(session_id, contents, sizeof g_session_id);
    return 1;
}

static int create_session_id(char session_id[33]) {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof bytes) != 1) return 0;

    bytes[6] = (unsigned char)((bytes[6] & 0x0f) | 0x40);
    bytes[8] = (unsigned char)((bytes[8] & 0x3f) | 0x80);
    int written = snprintf(
        session_id, 33,
        "%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
        bytes[0], bytes[1], bytes[2], bytes[3],
        bytes[4], bytes[5], bytes[6], bytes[7],
        bytes[8], bytes[9], bytes[10], bytes[11],
        bytes[12], bytes[13], bytes[14], bytes[15]
    );
    return written == 32;
}

static int write_session_id_file(const char *path, const char session_id[33]) {
    char temp_path[MAX_PATH];
    int path_length = snprintf(temp_path, sizeof temp_path, "%s.tmp", path);
    if (path_length <= 0 || (size_t)path_length >= sizeof temp_path) return 0;

    FILE *file = fopen(temp_path, "wb");
    if (file == NULL) return 0;
    int write_ok = fwrite(session_id, 1, 32, file) == 32 &&
        fwrite("\n", 1, 1, file) == 1 &&
        fflush(file) == 0;
    if (fclose(file) != 0) write_ok = 0;

    if (!write_ok ||
        !MoveFileExA(temp_path, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileA(temp_path);
        return 0;
    }
    return 1;
}

int load_or_create_session_id(const char *path) {
    HANDLE mutex = CreateMutexA(NULL, FALSE, "Local\\CBIN-C-SID-init");
    if (mutex == NULL) {
        fprintf(stderr, "【SID】无法创建初始化互斥锁\n");
        return 0;
    }

    DWORD wait_result = WaitForSingleObject(mutex, INFINITE);
    if (wait_result != WAIT_OBJECT_0 && wait_result != WAIT_ABANDONED) {
        fprintf(stderr, "【SID】等待初始化互斥锁失败\n");
        CloseHandle(mutex);
        return 0;
    }

    char session_id[33];
    int read_result = read_session_id_file(path, session_id);
    int success = 0;
    if (read_result < 0) {
        fprintf(stderr, "【SID】读取 SID 文件失败\n");
    } else if (read_result > 0) {
        memcpy(g_session_id, session_id, sizeof g_session_id);
        success = 1;
        printf("【SID】已读取本地会话 ID\n");
    } else if (!create_session_id(session_id)) {
        fprintf(stderr, "【SID】生成 UUID 失败\n");
    } else if (!write_session_id_file(path, session_id)) {
        fprintf(stderr, "【SID】保存 SID 文件失败\n");
    } else {
        memcpy(g_session_id, session_id, sizeof g_session_id);
        success = 1;
        printf("【SID】已生成并保存本地会话 ID\n");
    }

    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return success;
}



// 按华为云规则拼接请求，按回调函数进行操作
void upload_and_sse(const char *request_out, const char *WORKFLOW_HOST, const char *WORKFLOW_PATH, const char *history_file) {
    if (g_session_id[0] == '\0') {
        fprintf(stderr, "【SID】会话 ID 尚未初始化，取消工作流请求\n");
        return;
    }

    // 时间：签名只认 UTC，必须 gmtime，不能用 localtime
    char date[32];
    time_t now = time(NULL);
    strftime(date, sizeof date, "%Y%m%dT%H%M%SZ", gmtime(&now));

    size_t cap = 4096;
    size_t pos = 0;
    char *canon = malloc(cap);
    appendf(&canon, &cap, &pos, "POST\n");
    appendf(&canon, &cap, &pos, "%s\n", WORKFLOW_PATH);
    appendf(&canon, &cap, &pos, "\n");
    appendf(&canon, &cap, &pos, "content-type:application/json\n");
    appendf(&canon, &cap, &pos, "host:%s\n", WORKFLOW_HOST);
    appendf(&canon, &cap, &pos, "x-hw-agentarts-session-id:%s\n", g_session_id);
    appendf(&canon, &cap, &pos, "x-sdk-content-sha256:UNSIGNED-PAYLOAD\n");
    appendf(&canon, &cap, &pos, "x-sdk-date:%s\n", date);
    appendf(&canon, &cap, &pos, "\n");
    appendf(&canon, &cap, &pos, "content-type;host;x-hw-agentarts-session-id;x-sdk-content-sha256;x-sdk-date\n");
    appendf(&canon, &cap, &pos, "UNSIGNED-PAYLOAD");

    ///////////////// 加 hash
    char canon_hash[65];
    unsigned char canon_md[32];
    SHA256((const unsigned char *)canon, strlen(canon), canon_md);
    free(canon);
    to_hex(canon_md, 32, canon_hash);

    char scope[128], real_key[65], sts[1024], sig_hex[65];
    snprintf(scope, sizeof scope, "%.8s/cn-southwest-2/apic", date); // 取 date 前 8 位 = YYYYMMDD
    hkdf_hex(scope, real_key); // 派生出的 64 字符 hex 才是 HMAC 的 key

    snprintf(sts, sizeof sts, "V11-HMAC-SHA256\n%s\n%s\n%s", date, scope, canon_hash);

    unsigned char sig[32];
    HMAC(EVP_sha256(), real_key, strlen(real_key), (unsigned char *)sts, strlen(sts), sig, NULL);

    to_hex(sig, 32, sig_hex);   // 32 字节二进制 → 64 个 hex 字符

    char auth[1024];
    snprintf(auth, sizeof auth,
        "V11-HMAC-SHA256 Credential=%s/%s, "
        "SignedHeaders=content-type;host;x-hw-agentarts-session-id;x-sdk-content-sha256;x-sdk-date, "
        "Signature=%s",
        AK, scope, sig_hex);
    

    ///////////////// 发送请求
    struct curl_slist *hs = NULL;
    char h1[128], h2[64], h3[1200];

    hs = curl_slist_append(hs, "Content-Type: application/json");
    snprintf(h1, sizeof h1, "x-hw-agentarts-session-id: %s", g_session_id);
    hs = curl_slist_append(hs, h1);
    hs = curl_slist_append(hs, "X-Sdk-Content-Sha256: UNSIGNED-PAYLOAD");
    snprintf(h2, sizeof h2, "X-Sdk-Date: %s", date);
    hs = curl_slist_append(hs, h2);
    snprintf(h3, sizeof h3, "Authorization: %s", auth);
    hs = curl_slist_append(hs, h3);

    char url[512];
    snprintf(url, sizeof url, "https://%s%s", WORKFLOW_HOST, WORKFLOW_PATH);

    CURL *h = curl_easy_init();
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hs);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, request_out);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(request_out));
    curl_easy_setopt(h, CURLOPT_CAINFO, "cacert.pem");
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, history_file); // 设置给 onsse 的传参
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, onsse);   // 传 onsse 函数，指定数据返回后的处理方式
    CURLcode rc = curl_easy_perform(h);
    (void)rc;

    curl_slist_free_all(hs);
    curl_easy_cleanup(h);
}
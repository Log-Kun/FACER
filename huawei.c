#include <stdio.h>   // printf, fopen, fread, fwrite
#include <stdlib.h>  // malloc, free, exit
#include <string.h>  // strlen, strcmp, memcpy
#include <stdint.h>
#include <limits.h>
#include <stdarg.h>
#include <pthread.h>
#include <time.h>
#include <share.h>
#include <errno.h>

#include <openssl/hmac.h> // 算签名用
#include <openssl/evp.h>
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

#define AGENTARTS_PROJECT_ID "01a0e657596c7ce4a37d5f350d1d263c"
#define AGENTARTS_RUNTIME_HOST "defaultgw-gbqtaolega.cn-southwest-2.huaweicloud-agentarts.com"
#define MAX_IMAGE_BYTES (10U * 1024U * 1024U)

typedef struct response_buffer {
    char *data;
    size_t len;
    size_t cap;
} response_buffer;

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

static void set_error(char **error_out, const char *format, ...) {
    if (error_out == NULL) return;
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    *error_out = copy_string(message);
}

static int append_header(struct curl_slist **headers, const char *value) {
    struct curl_slist *next = curl_slist_append(*headers, value);
    if (next == NULL) return 0;
    *headers = next;
    return 1;
}

static struct curl_slist *create_signed_headers(
    const char *method,
    const char *host,
    const char *path,
    const char *content_type,
    const char *session_id
) {
    char date[32];
    time_t now = time(NULL);
    struct tm *utc = gmtime(&now);
    if (utc == NULL || strftime(date, sizeof date, "%Y%m%dT%H%M%SZ", utc) == 0) return NULL;

    size_t cap = 4096;
    size_t len = 0;
    char *canonical = malloc(cap);
    if (canonical == NULL) return NULL;
    appendf(&canonical, &cap, &len, "%s\n%s\n\n", method, path);
    appendf(&canonical, &cap, &len, "content-type:%s\n", content_type);
    appendf(&canonical, &cap, &len, "host:%s\n", host);
    if (session_id != NULL) {
        appendf(&canonical, &cap, &len, "x-hw-agentarts-session-id:%s\n", session_id);
    }
    appendf(&canonical, &cap, &len, "x-sdk-content-sha256:UNSIGNED-PAYLOAD\n");
    appendf(&canonical, &cap, &len, "x-sdk-date:%s\n\n", date);
    appendf(&canonical, &cap, &len, "content-type;host;");
    if (session_id != NULL) appendf(&canonical, &cap, &len, "x-hw-agentarts-session-id;");
    appendf(&canonical, &cap, &len, "x-sdk-content-sha256;x-sdk-date\nUNSIGNED-PAYLOAD");

    char canonical_hash[65];
    unsigned char hash[32];
    SHA256((const unsigned char *)canonical, strlen(canonical), hash);
    free(canonical);
    to_hex(hash, sizeof hash, canonical_hash);

    char scope[128], real_key[65], string_to_sign[1024], signature[65];
    snprintf(scope, sizeof scope, "%.8s/cn-southwest-2/apic", date);
    hkdf_hex(scope, real_key);
    snprintf(string_to_sign, sizeof string_to_sign, "V11-HMAC-SHA256\n%s\n%s\n%s", date, scope, canonical_hash);

    unsigned char signature_bytes[32];
    HMAC(EVP_sha256(), real_key, strlen(real_key), (unsigned char *)string_to_sign, strlen(string_to_sign), signature_bytes, NULL);
    to_hex(signature_bytes, sizeof signature_bytes, signature);

    char authorization[1200];
    snprintf(
        authorization,
        sizeof authorization,
        "V11-HMAC-SHA256 Credential=%s/%s, SignedHeaders=content-type;host;%s"
        "x-sdk-content-sha256;x-sdk-date, Signature=%s",
        AK,
        scope,
        session_id == NULL ? "" : "x-hw-agentarts-session-id;",
        signature
    );

    char content_type_header[512];
    char date_header[64];
    char session_header[128];
    snprintf(content_type_header, sizeof content_type_header, "Content-Type: %s", content_type);
    snprintf(date_header, sizeof date_header, "X-Sdk-Date: %s", date);

    struct curl_slist *headers = NULL;
    if (!append_header(&headers, content_type_header) ||
        !append_header(&headers, "X-Sdk-Content-Sha256: UNSIGNED-PAYLOAD") ||
        !append_header(&headers, date_header)) {
        curl_slist_free_all(headers);
        return NULL;
    }
    if (session_id != NULL) {
        snprintf(session_header, sizeof session_header, "x-hw-agentarts-session-id: %s", session_id);
        if (!append_header(&headers, session_header)) {
            curl_slist_free_all(headers);
            return NULL;
        }
    }
    char authorization_header[1300];
    snprintf(authorization_header, sizeof authorization_header, "Authorization: %s", authorization);
    if (!append_header(&headers, authorization_header)) {
        curl_slist_free_all(headers);
        return NULL;
    }
    return headers;
}

static size_t write_response(char *data, size_t size, size_t count, void *user_data) {
    response_buffer *buffer = (response_buffer *)user_data;
    if (size != 0 && count > SIZE_MAX / size) return 0;
    size_t bytes = size * count;
    if (bytes > SIZE_MAX - buffer->len - 1) return 0;

    size_t required = buffer->len + bytes + 1;
    if (required > buffer->cap) {
        size_t new_cap = buffer->cap == 0 ? 1024 : buffer->cap;
        while (new_cap < required) {
            if (new_cap > SIZE_MAX / 2) {
                new_cap = required;
                break;
            }
            new_cap *= 2;
        }
        char *new_data = realloc(buffer->data, new_cap);
        if (new_data == NULL) return 0;
        buffer->data = new_data;
        buffer->cap = new_cap;
    }
    memcpy(buffer->data + buffer->len, data, bytes);
    buffer->len += bytes;
    buffer->data[buffer->len] = '\0';
    return bytes;
}

static int perform_agentarts_request(
    const char *method,
    const char *host,
    const char *path,
    const char *content_type,
    const void *request_body,
    size_t request_body_len,
    long timeout_seconds,
    response_buffer *response,
    long *status_out,
    char **error_out
) {
    char url[1024];
    snprintf(url, sizeof url, "https://%s%s", host, path);
    struct curl_slist *headers = create_signed_headers(method, host, path, content_type, NULL);
    if (headers == NULL) {
        set_error(error_out, "无法创建华为 API 签名");
        return 0;
    }

    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        curl_slist_free_all(headers);
        set_error(error_out, "无法初始化华为 API 请求");
        return 0;
    }

    char curl_error[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_CAINFO, "cacert.pem");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
    if (request_body != NULL) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)request_body_len);
    }

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, status_out);
    int success = 0;
    if (result != CURLE_OK) {
        set_error(
            error_out,
            "华为 API 请求失败：%s https://%s%s：%s",
            method,
            host,
            path,
            curl_error[0] == '\0' ? curl_easy_strerror(result) : curl_error
        );
    } else if (*status_out < 200 || *status_out >= 300) {
        set_error(error_out, "华为 API 返回 HTTP %ld：%s https://%s%s", *status_out, method, host, path);
    } else {
        success = 1;
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return success;
}

static int append_bytes(char **buffer, size_t *length, size_t *capacity, const void *data, size_t data_len) {
    if (data_len > SIZE_MAX - *length - 1) return 0;
    size_t required = *length + data_len + 1;
    if (required > *capacity) {
        size_t new_capacity = *capacity == 0 ? 1024 : *capacity;
        while (new_capacity < required) {
            if (new_capacity > SIZE_MAX / 2) {
                new_capacity = required;
                break;
            }
            new_capacity *= 2;
        }
        char *new_buffer = realloc(*buffer, new_capacity);
        if (new_buffer == NULL) return 0;
        *buffer = new_buffer;
        *capacity = new_capacity;
    }
    memcpy(*buffer + *length, data, data_len);
    *length += data_len;
    (*buffer)[*length] = '\0';
    return 1;
}

static int append_text(char **buffer, size_t *length, size_t *capacity, const char *text) {
    return append_bytes(buffer, length, capacity, text, strlen(text));
}

static int decode_image_data_url(
    const char *data_url,
    unsigned char **image_out,
    size_t *image_len_out,
    char **mime_out,
    char **error_out
) {
    *image_out = NULL;
    *image_len_out = 0;
    *mime_out = NULL;
    if (data_url == NULL || strncmp(data_url, "data:image/", 11) != 0) {
        set_error(error_out, "img 必须是 image/* 类型的 base64 data URL");
        return 0;
    }

    const char *comma = strchr(data_url, ',');
    const char *semicolon = comma == NULL ? NULL : memchr(data_url, ';', (size_t)(comma - data_url));
    if (comma == NULL || semicolon == NULL || (size_t)(comma - semicolon) != 7 ||
        memcmp(semicolon, ";base64", 7) != 0) {
        set_error(error_out, "img data URL 格式无效");
        return 0;
    }

    size_t mime_len = (size_t)(semicolon - (data_url + 5));
    if (mime_len <= 6 || mime_len >= 128) {
        set_error(error_out, "img data URL 的图片类型无效");
        return 0;
    }
    char *mime = copy_string_n(data_url + 5, mime_len);
    if (mime == NULL) {
        set_error(error_out, "内存不足");
        return 0;
    }
    for (size_t i = 0; i < mime_len; i++) {
        unsigned char ch = (unsigned char)mime[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '/' || ch == '+' ||
              ch == '-' || ch == '.' || ch == '_')) {
            free(mime);
            set_error(error_out, "img data URL 的图片类型无效");
            return 0;
        }
    }

    const char *encoded = comma + 1;
    size_t encoded_len = strlen(encoded);
    size_t max_encoded_len = ((MAX_IMAGE_BYTES + 2U) / 3U) * 4U;
    if (encoded_len == 0 || encoded_len > max_encoded_len || encoded_len % 4 != 0 || encoded_len > INT_MAX) {
        free(mime);
        set_error(error_out, "图片内容为空、过大或 base64 长度无效（上限 10 MiB）");
        return 0;
    }

    size_t decoded_cap = (encoded_len / 4) * 3;
    unsigned char *decoded = malloc(decoded_cap == 0 ? 1 : decoded_cap);
    if (decoded == NULL) {
        free(mime);
        set_error(error_out, "内存不足");
        return 0;
    }
    int decoded_len = EVP_DecodeBlock(decoded, (const unsigned char *)encoded, (int)encoded_len);
    if (decoded_len < 0) {
        free(decoded);
        free(mime);
        set_error(error_out, "图片 base64 解码失败");
        return 0;
    }
    if (encoded_len > 0 && encoded[encoded_len - 1] == '=') decoded_len--;
    if (encoded_len > 1 && encoded[encoded_len - 2] == '=') decoded_len--;
    if (decoded_len <= 0 || (size_t)decoded_len > MAX_IMAGE_BYTES) {
        free(decoded);
        free(mime);
        set_error(error_out, "图片为空或超过 10 MiB");
        return 0;
    }

    *image_out = decoded;
    *image_len_out = (size_t)decoded_len;
    *mime_out = mime;
    return 1;
}

/* ---------------- OBS 直传 + 预签名 URL ---------------- */
#define OBS_BUCKET "agent-arts-01a0d6e89f757ae38d54cea35ab09e8b"
#define OBS_REGION "cn-southwest-2"
#define OBS_HOST OBS_BUCKET ".obs." OBS_REGION ".myhuaweicloud.com"
#define OBS_URL_TTL_SECONDS 86400L

static void sha256_hex(const void *data, size_t data_len, char out[65]) {
    unsigned char hash[32];
    SHA256((const unsigned char *)data, data_len, hash);
    to_hex(hash, 32, out);
}

static void hmac_sha256_bin(const unsigned char *key, size_t key_len,
                            const char *text, unsigned char out[32]) {
    unsigned int len = 0;
    HMAC(EVP_sha256(), key, (int)key_len,
         (const unsigned char *)text, strlen(text), out, &len);
}

/* AWS4 签名密钥链：kDate → kRegion → kService → kSigning */
static void obs_signing_key(const char *date_stamp, unsigned char out[32]) {
    unsigned char k_date[32], k_region[32], k_service[32];
    char k0[160];
    snprintf(k0, sizeof k0, "AWS4%s", SK);
    hmac_sha256_bin((const unsigned char *)k0, strlen(k0), date_stamp, k_date);
    hmac_sha256_bin(k_date, 32, OBS_REGION, k_region);
    hmac_sha256_bin(k_region, 32, "s3", k_service);
    hmac_sha256_bin(k_service, 32, "aws4_request", out);
}

/* 只保留 unreserved 字符，其余按 %XX 编码（用于预签名里的 Signature） */
static void url_encode_component(const char *in, char *out, size_t cap) {
    static const char *hex = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0' && o + 4 < cap; i++) {
        unsigned char ch = (unsigned char)in[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out[o++] = (char)ch;
        } else {
            out[o++] = '%';
            out[o++] = hex[ch >> 4];
            out[o++] = hex[ch & 0x0F];
        }
    }
    out[o] = '\0';
}

/* PUT 对象到 OBS（AWS4-HMAC-SHA256，payload 参与签名） */
static int obs_put_object(const char *key, const char *mime,
                          const unsigned char *data, size_t data_len,
                          char **error_out) {
    char payload_sha[65];
    sha256_hex(data, data_len, payload_sha);

    time_t now = time(NULL);
    struct tm *utc = gmtime(&now);
    if (utc == NULL) {
        set_error(error_out, "获取系统时间失败");
        return 0;
    }
    char amz_date[32], date_stamp[16];
    strftime(amz_date, sizeof amz_date, "%Y%m%dT%H%M%SZ", utc);
    strftime(date_stamp, sizeof date_stamp, "%Y%m%d", utc);

    char canonical_uri[256];
    snprintf(canonical_uri, sizeof canonical_uri, "/%s", key);

    char canonical_headers[512];
    snprintf(canonical_headers, sizeof canonical_headers,
             "content-type:%s\nhost:%s\nx-amz-content-sha256:%s\nx-amz-date:%s\n",
             mime, OBS_HOST, payload_sha, amz_date);
    const char *signed_headers = "content-type;host;x-amz-content-sha256;x-amz-date";

    char canonical_request[1024];
    snprintf(canonical_request, sizeof canonical_request, "PUT\n%s\n\n%s\n%s\n%s",
             canonical_uri, canonical_headers, signed_headers, payload_sha);

    char canonical_hash[65];
    sha256_hex(canonical_request, strlen(canonical_request), canonical_hash);

    char scope[128];
    snprintf(scope, sizeof scope, "%s/%s/s3/aws4_request", date_stamp, OBS_REGION);
    char string_to_sign[512];
    snprintf(string_to_sign, sizeof string_to_sign,
             "AWS4-HMAC-SHA256\n%s\n%s\n%s", amz_date, scope, canonical_hash);

    unsigned char signing_key[32], signature[32];
    obs_signing_key(date_stamp, signing_key);
    unsigned int sig_len = 0;
    HMAC(EVP_sha256(), signing_key, 32,
         (const unsigned char *)string_to_sign, strlen(string_to_sign), signature, &sig_len);
    char signature_hex[65];
    to_hex(signature, 32, signature_hex);

    char authorization[768];
    snprintf(authorization, sizeof authorization,
             "AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s",
             AK, scope, signed_headers, signature_hex);

    char url[512];
    snprintf(url, sizeof url, "https://%s%s", OBS_HOST, canonical_uri);

    char header_ct[128], header_sha[256], header_date[64], header_auth[800];
    snprintf(header_ct, sizeof header_ct, "Content-Type: %s", mime);
    snprintf(header_sha, sizeof header_sha, "x-amz-content-sha256: %s", payload_sha);
    snprintf(header_date, sizeof header_date, "x-amz-date: %s", amz_date);
    snprintf(header_auth, sizeof header_auth, "Authorization: %s", authorization);

    struct curl_slist *headers = NULL;
    int ok = append_header(&headers, header_ct);
    ok = ok && append_header(&headers, "Expect:");      /* 关闭 100-continue */
    ok = ok && append_header(&headers, header_sha);
    ok = ok && append_header(&headers, header_date);
    ok = ok && append_header(&headers, header_auth);
    if (!ok) {
        curl_slist_free_all(headers);
        set_error(error_out, "构造 OBS 上传请求头失败");
        return 0;
    }

    response_buffer response = {0};
    long status = 0;
    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        curl_slist_free_all(headers);
        set_error(error_out, "无法初始化 OBS 上传请求");
        return 0;
    }
    char curl_error[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_CAINFO, "cacert.pem");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, data);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)data_len);

    CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    int success = 1;
    if (result != CURLE_OK) {
        set_error(error_out, "OBS 上传失败：%s",
                  curl_error[0] != '\0' ? curl_error : curl_easy_strerror(result));
        success = 0;
    } else if (status < 200 || status >= 300) {
        set_error(error_out, "OBS 上传返回 HTTP %ld：%s", status,
                  response.data != NULL ? response.data : "");
        success = 0;
    }
    free(response.data);
    return success;
}

/* 生成 V2 预签名下载 URL（OBS 对 V4 预签名返回 403，V2 实测可用） */
static int obs_presign_url(const char *key, long ttl_seconds, char **url_out, char **error_out) {
    long expires = (long)time(NULL) + ttl_seconds;
    char string_to_sign[512];
    snprintf(string_to_sign, sizeof string_to_sign, "GET\n\n\n%ld\n/%s/%s",
             expires, OBS_BUCKET, key);

    unsigned char mac[EVP_MAX_MD_SIZE];
    unsigned int mac_len = 0;
    HMAC(EVP_sha1(), SK, (int)strlen(SK),
         (const unsigned char *)string_to_sign, strlen(string_to_sign), mac, &mac_len);

    unsigned char base64[256];
    int base64_len = EVP_EncodeBlock(base64, mac, (int)mac_len);
    if (base64_len <= 0) {
        set_error(error_out, "生成 OBS 签名失败");
        return 0;
    }

    char encoded[512];
    url_encode_component((const char *)base64, encoded, sizeof encoded);

    char url[1200];
    snprintf(url, sizeof url,
             "https://%s/%s?AWSAccessKeyId=%s&Expires=%ld&Signature=%s",
             OBS_HOST, key, AK, expires, encoded);

    *url_out = copy_string(url);
    if (*url_out == NULL) {
        set_error(error_out, "内存不足");
        return 0;
    }
    return 1;
}

int upload_agentarts_image(const char *data_url, char **url_out, char **error_out) {
    if (url_out == NULL) return 0;
    *url_out = NULL;
    if (error_out != NULL) *error_out = NULL;

    unsigned char *image = NULL;
    size_t image_len = 0;
    char *mime = NULL;
    if (!decode_image_data_url(data_url, &image, &image_len, &mime, error_out)) return 0;

    const char *ext = "jpg";
    if (strcmp(mime, "image/png") == 0) ext = "png";
    else if (strcmp(mime, "image/gif") == 0) ext = "gif";
    else if (strcmp(mime, "image/webp") == 0) ext = "webp";

    unsigned char random_bytes[16];
    char random_hex[33];
    if (RAND_bytes(random_bytes, sizeof random_bytes) != 1) {
        free(image);
        free(mime);
        set_error(error_out, "生成图片对象名失败");
        return 0;
    }
    to_hex(random_bytes, sizeof random_bytes, random_hex);

    char key[128];
    snprintf(key, sizeof key, "facer/%s.%s", random_hex, ext);

    int uploaded = obs_put_object(key, mime, image, image_len, error_out);
    free(image);
    free(mime);
    if (!uploaded) return 0;

    return obs_presign_url(key, OBS_URL_TTL_SECONDS, url_out, error_out);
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

void push_stream_error(const char *message) {
    if (message == NULL || message[0] == '\0') message = "图片处理失败";
    cJSON *ev = cJSON_CreateObject();
    if (ev == NULL) return;
    cJSON_AddStringToObject(ev, "type", "error");
    cJSON_AddStringToObject(ev, "msg", message);

    pthread_mutex_lock(&g_stream_mu);
    if (g_stream_info.buf == NULL) g_stream_info.buf = malloc(g_stream_info.cap);
    char *line = cJSON_PrintUnformatted(ev);
    if (line != NULL && g_stream_info.buf != NULL) {
        appendf(&g_stream_info.buf, &g_stream_info.cap, &g_stream_info.len, "data: %s\n\n", line);
    }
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
        push_stream_error("工作流会话尚未初始化");
        return;
    }

    struct curl_slist *hs = create_signed_headers(
        "POST",
        WORKFLOW_HOST,
        WORKFLOW_PATH,
        "application/json",
        g_session_id
    );
    if (hs == NULL) {
        fprintf(stderr, "【签名】无法创建工作流请求签名\n");
        push_stream_error("无法创建工作流请求签名");
        return;
    }

    char url[512];
    snprintf(url, sizeof url, "https://%s%s", WORKFLOW_HOST, WORKFLOW_PATH);

    CURL *h = curl_easy_init();
    if (h == NULL) {
        fprintf(stderr, "【工作流】无法初始化请求\n");
        push_stream_error("无法初始化工作流请求");
        curl_slist_free_all(hs);
        return;
    }
    char curl_error[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hs);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, request_out);
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, (long)strlen(request_out));
    curl_easy_setopt(h, CURLOPT_CAINFO, "cacert.pem");
    curl_easy_setopt(h, CURLOPT_TIMEOUT, 300L);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, curl_error);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, history_file); // 设置给 onsse 的传参
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, onsse);   // 传 onsse 函数，指定数据返回后的处理方式
    CURLcode rc = curl_easy_perform(h);
    long status = 0;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK) {
        push_stream_error(curl_error[0] == '\0' ? curl_easy_strerror(rc) : curl_error);
    } else if (status < 200 || status >= 300) {
        char message[128];
        snprintf(message, sizeof message, "工作流请求失败：HTTP %ld", status);
        push_stream_error(message);
    }

    curl_slist_free_all(hs);
    curl_easy_cleanup(h);
}
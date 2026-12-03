#ifndef HUAWEI
#define HUAWEI

#include "utils.h"
int load_or_create_session_id(const char *path);
int upload_agentarts_image(const char *data_url, char **url_out, char **error_out);
void upload_and_sse(const char *request_out, const char *WORKFLOW_HOST, const char *WORKFLOW_PATH, const char *history_file);
void push_stream_error(const char *message);
stream move_push_stream();
#endif
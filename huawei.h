#ifndef HUAWEI
#define HUAWEI

#include "utils.h"
int load_or_create_session_id(const char *path);
void upload_and_sse(const char *request_out, const char *WORKFLOW_HOST, const char *WORKFLOW_PATH, const char *history_file);
stream move_push_stream();
#endif
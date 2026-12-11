#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum hpk_ios_operation_v1 {
  HPK_IOS_DESCRIBE = 1,
  HPK_IOS_OPEN,
  HPK_IOS_OPEN_VIEW,
  HPK_IOS_CLOSE_VIEW,
  HPK_IOS_CLOSE
};

/* The Swift host bridge copies strings and retains descriptors before returning. */
typedef void (*hpk_ios_submit_v1)(uint64_t request, uint32_t operation, const char* bundle_id,
                                 uint64_t session, uint64_t view, int stream, int callbacks);
void hpk_ios_register_host_v1(hpk_ios_submit_v1 submit);
void hpk_ios_publish_candidates_v1(const char* json);
void hpk_ios_complete_v1(uint64_t request, int32_t status, const char* error);
void hpk_ios_interrupted_v1(uint64_t session);

struct hpk_plugin_v1;
typedef const struct hpk_plugin_v1* (*hpk_ios_query_v1)(void);
int hpk_ios_configure_extension_v1(const char* bundle, const char* executable, const char* data,
                                   hpk_ios_query_v1 query);

/* The extension bridge consumes received descriptors, including on failure. */
int hpk_ios_extension_request_v1(uint32_t operation, uint64_t session, uint64_t view, int stream, int callbacks);

#ifdef __cplusplus
}
#endif

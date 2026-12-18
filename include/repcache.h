#pragma once
#include <stdint.h>
#ifdef _WIN32
# ifdef RC_BUILD
#  define RC_API __declspec(dllexport)
# else
#  define RC_API __declspec(dllimport)
# endif
#else
# define RC_API __attribute__((visibility("default")))
#endif
#ifdef __cplusplus
extern "C" {
#endif
/* Stable v1 interface. No C++ objects or allocation ownership cross the ABI. */
typedef struct rc_store rc_store;
enum { RC_ERROR=-2, RC_CONFLICT=-1, RC_MISSING=0, RC_MAX_VALUE=32768 };
enum { RC_READ=1, RC_CREATE, RC_UPDATE, RC_DELETE, RC_REAP, RC_TOUCH_CONTEXT,
       RC_DELETE_CONTEXT, RC_INCREMENT };
typedef struct rc_record {
    int64_t expires; /* absolute UTC seconds */
    int32_t version;
    char data[RC_MAX_VALUE+1];
} rc_record;
RC_API rc_store* rc_open_v1(const char* name);
RC_API void rc_close_v1(rc_store*);
/* Recovery from one authoritative writer. Caller fences the receiver and
 * authenticates the transport. Reject changes to either side during transfer. */
enum { RC_MAX_IMAGE=18*1024*1024 };
RC_API int rc_revision_v1(rc_store*, uint64_t* revision);
RC_API int rc_snapshot_v1(rc_store*, unsigned char* output, uint32_t capacity,
                          uint32_t* length, uint64_t* revision);
RC_API int rc_restore_v1(rc_store*, const unsigned char* input, uint32_t length,
                         uint64_t expected_local, uint64_t confirmed_source);
RC_API int rc_apply_v1(rc_store*, int op, const char* context, const char* key,
                      const char* value, int64_t expires, int version, rc_record* output);
#ifdef __cplusplus
}
#endif

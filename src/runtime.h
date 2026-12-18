// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct peer_runtime peer_runtime;
int peer_map_valid(const char* path);
peer_runtime* peer_start(const char* directory,const char* map,const char* prefix,const char* control,
                         void (*warning)(void*),void* server);
const char* peer_map(peer_runtime*,const char* input,int* code);
void peer_stop(peer_runtime*);
int peer_health(peer_runtime*,uint64_t* sequence,uint64_t* entries,uint64_t* age_ms);
const char* peer_observe(peer_runtime*,const char* digest,const char* context,int lookup,
                         uint64_t* count,unsigned* sources,unsigned* contexts);
#ifdef __cplusplus
}
#endif

#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Stories Stories;

Stories* stories_load(const void* checkpoint, size_t size);
void stories_step(Stories* gpu, int token, int pos, float* logits);
void stories_free(Stories* gpu);

#ifdef __cplusplus
}
#endif

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void* cv_q4f_open(const char* path, int dev_id, int eos_id, int capacity);
// Optional physical ids, copied at load. declared=0 infers width from the BModel.
void* cv_q4f_open_with_cores(const char* path, int dev_id, int eos_id,
                              int capacity, const int* ids, int count, int declared);

#ifdef __cplusplus
}
#endif

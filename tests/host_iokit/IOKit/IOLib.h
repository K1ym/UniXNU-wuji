#ifndef WUJI_HOST_IOLIB_H
#define WUJI_HOST_IOLIB_H
#include <stdlib.h>
#include <IOKit/IOTypes.h>
static inline void IOLog(const char *, ...) {}
static inline void *IOMallocData(size_t n) { return n ? malloc(n) : NULL; }
static inline void IOFreeData(void *p, size_t n) { (void)n; free(p); }
#ifdef __cplusplus
#define IONewData(type, count) static_cast<type *>(IOMallocData(sizeof(type) * size_t(count)))
#define IODeleteData(ptr, type, count) IOFreeData(ptr, sizeof(type) * size_t(count))
#endif
#endif

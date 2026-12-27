#ifndef EXTRACTOR_H
#define EXTRACTOR_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

/* Extracts top-level regular files whose archive name satisfies `wanted` below `tmppath`,
 * calling `extracted` with each resulting path. Other entries are ignored. */
bool extractor(const char *filename, const char *tmppath,
               bool (*wanted)(const char *name), void (*extracted)(const char *path));

#ifdef __cplusplus
}
#endif

#endif

/*
 * Streaming binary delta applier (NXAPKP01) for Android incremental updates.
 * Uses stdio (fseeko/fread/fwrite) + zlib with <300 KB RAM footprint.
 */
#ifndef NX_APK_PATCH_H
#define NX_APK_PATCH_H

#include <stdbool.h>
#include <stdint.h>

typedef enum
{
    NX_PATCH_OK = 0,
    NX_PATCH_STOPPED,
    NX_PATCH_IO_OLD,
    NX_PATCH_IO_PATCH,
    NX_PATCH_IO_OUT,
    NX_PATCH_CORRUPT,
} NxPatchResult;

/*
 * Applies binary delta `patchPath` onto `oldPath`, writing `outPath`.
 * On NX_PATCH_OK, `outSha256Hex` receives the lowercase 64-char SHA-256 hex of `outPath`.
 * `going` (optional) is polled periodically; returning false aborts with NX_PATCH_STOPPED.
 */
NxPatchResult NxApkPatch_Apply(const char *oldPath, const char *patchPath, const char *outPath,
                               char outSha256Hex[65], bool (*going)(void *ctx), void *ctx);

#endif

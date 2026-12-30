/*
 * Streaming binary delta applier (NXAPKP01).
 * Format:
 *   Header (40 bytes LE):
 *     [0..7]   magic "NXAPKP01"
 *     [8..15]  uint64 old_size
 *     [16..23] uint64 new_size
 *     [24..31] uint64 raw_stream_size (informational, 0 allowed)
 *     [32..35] uint32 flags (must be 0)
 *     [36..39] uint32 reserved (must be 0)
 *   Body: zlib-compressed opcode stream:
 *     0x00: OP_END
 *     0x01: OP_COPY  <u64 old_off> <u32 len>
 *     0x02: OP_ADD   <u32 len> <len literal bytes>
 *     0x03: OP_DIFF  <u64 old_off> <u32 len> <len delta bytes>
 */
#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "nx_apk_patch.h"
#include "nx_sha256.h"

#define PATCH_MAGIC "NXAPKP01"
#define HEADER_SIZE 40
#define CHUNK_SIZE (64 * 1024)

enum
{
    OP_END = 0,
    OP_COPY = 1,
    OP_ADD = 2,
    OP_DIFF = 3,
};

typedef struct
{
    FILE *file;
    z_stream zs;
    uint8_t inBuf[CHUNK_SIZE];
    uint8_t outBuf[CHUNK_SIZE];
    size_t outPos, outLen;
    bool eof;
    bool zEnd;
} ZReader;

static uint32_t ReadU32LE(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ReadU64LE(const uint8_t *p)
{
    return (uint64_t)ReadU32LE(p) | ((uint64_t)ReadU32LE(p + 4) << 32);
}

static bool ZReadExact(ZReader *r, uint8_t *dst, size_t n)
{
    while (n > 0)
    {
        if (r->outPos < r->outLen)
        {
            size_t avail = r->outLen - r->outPos;
            size_t take = avail < n ? avail : n;
            memcpy(dst, r->outBuf + r->outPos, take);
            r->outPos += take;
            dst += take;
            n -= take;
            continue;
        }
        if (r->zEnd)
            return false;
        if (r->zs.avail_in == 0 && !r->eof)
        {
            size_t got = fread(r->inBuf, 1, sizeof(r->inBuf), r->file);
            if (got == 0)
            {
                if (ferror(r->file))
                    return false;
                r->eof = true;
            }
            r->zs.next_in = r->inBuf;
            r->zs.avail_in = (uInt)got;
        }
        r->zs.next_out = r->outBuf;
        r->zs.avail_out = (uInt)sizeof(r->outBuf);
        int zret = inflate(&r->zs, Z_NO_FLUSH);
        if (zret != Z_OK && zret != Z_STREAM_END)
            return false;
        r->outPos = 0;
        r->outLen = sizeof(r->outBuf) - r->zs.avail_out;
        if (zret == Z_STREAM_END)
            r->zEnd = true;
        else if (r->outLen == 0 && r->eof)
            return false;
    }
    return true;
}

static bool ZFinish(ZReader *r)
{
    if (r->outPos != r->outLen)
        return false;
    while (!r->zEnd)
    {
        if (r->zs.avail_in == 0 && !r->eof)
        {
            size_t got = fread(r->inBuf, 1, sizeof(r->inBuf), r->file);
            if (got == 0)
            {
                if (ferror(r->file))
                    return false;
                r->eof = true;
            }
            r->zs.next_in = r->inBuf;
            r->zs.avail_in = (uInt)got;
        }
        r->zs.next_out = r->outBuf;
        r->zs.avail_out = (uInt)sizeof(r->outBuf);
        int zret = inflate(&r->zs, Z_NO_FLUSH);
        if (zret != Z_OK && zret != Z_STREAM_END)
            return false;
        if (sizeof(r->outBuf) - r->zs.avail_out != 0)
            return false; /* trailing uncompressed bytes after OP_END */
        if (zret == Z_STREAM_END)
            r->zEnd = true;
        else if (r->eof)
            return false;
    }
    return true;
}

NxPatchResult NxApkPatch_Apply(const char *oldPath, const char *patchPath, const char *outPath,
                               char outSha256Hex[65], bool (*going)(void *ctx), void *ctx)
{
    FILE *oldF = NULL, *patchF = NULL, *outF = NULL;
    ZReader *zr = NULL;
    uint8_t *bufA = NULL, *bufB = NULL;
    uint8_t hdr[HEADER_SIZE];
    uint64_t oldSize, newSize, written = 0;
    NxSha256 sha;
    NxPatchResult res = NX_PATCH_CORRUPT;
    bool zInit = false;

    if (outSha256Hex != NULL)
        outSha256Hex[0] = 0;

    oldF = fopen(oldPath, "rb");
    if (oldF == NULL)
        return NX_PATCH_IO_OLD;
    if (fseeko(oldF, 0, SEEK_END) != 0)
    {
        res = NX_PATCH_IO_OLD;
        goto cleanup;
    }
    off_t actualOldSize = ftello(oldF);
    if (actualOldSize < 0)
    {
        res = NX_PATCH_IO_OLD;
        goto cleanup;
    }

    patchF = fopen(patchPath, "rb");
    if (patchF == NULL)
    {
        res = NX_PATCH_IO_PATCH;
        goto cleanup;
    }
    if (fread(hdr, 1, HEADER_SIZE, patchF) != HEADER_SIZE)
    {
        res = NX_PATCH_CORRUPT;
        goto cleanup;
    }
    if (memcmp(hdr, PATCH_MAGIC, 8) != 0 || ReadU32LE(hdr + 32) != 0 || ReadU32LE(hdr + 36) != 0)
    {
        res = NX_PATCH_CORRUPT;
        goto cleanup;
    }
    oldSize = ReadU64LE(hdr + 8);
    newSize = ReadU64LE(hdr + 16);
    if ((uint64_t)actualOldSize != oldSize)
    {
        res = NX_PATCH_CORRUPT;
        goto cleanup;
    }

    outF = fopen(outPath, "wb");
    if (outF == NULL)
    {
        res = NX_PATCH_IO_OUT;
        goto cleanup;
    }

    zr = (ZReader *)calloc(1, sizeof(ZReader));
    bufA = (uint8_t *)malloc(CHUNK_SIZE);
    bufB = (uint8_t *)malloc(CHUNK_SIZE);
    if (zr == NULL || bufA == NULL || bufB == NULL)
    {
        res = NX_PATCH_IO_OUT;
        goto cleanup;
    }
    zr->file = patchF;
    if (inflateInit(&zr->zs) != Z_OK)
    {
        res = NX_PATCH_CORRUPT;
        goto cleanup;
    }
    zInit = true;

    NxSha256_Start(&sha);

    for (;;)
    {
        uint8_t op;
        if (going != NULL && !going(ctx))
        {
            res = NX_PATCH_STOPPED;
            goto cleanup;
        }
        if (!ZReadExact(zr, &op, 1))
        {
            res = NX_PATCH_CORRUPT;
            goto cleanup;
        }
        if (op == OP_END)
            break;

        if (op == OP_COPY)
        {
            uint8_t args[12];
            if (!ZReadExact(zr, args, sizeof(args)))
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            uint64_t off = ReadU64LE(args);
            uint32_t len = ReadU32LE(args + 8);
            if (off > oldSize || (uint64_t)len > oldSize - off || (uint64_t)len > newSize - written)
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            if (fseeko(oldF, (off_t)off, SEEK_SET) != 0)
            {
                res = NX_PATCH_IO_OLD;
                goto cleanup;
            }
            uint32_t rem = len;
            while (rem > 0)
            {
                if (going != NULL && !going(ctx))
                {
                    res = NX_PATCH_STOPPED;
                    goto cleanup;
                }
                size_t chunk = rem < CHUNK_SIZE ? rem : CHUNK_SIZE;
                if (fread(bufA, 1, chunk, oldF) != chunk)
                {
                    res = NX_PATCH_IO_OLD;
                    goto cleanup;
                }
                if (fwrite(bufA, 1, chunk, outF) != chunk)
                {
                    res = NX_PATCH_IO_OUT;
                    goto cleanup;
                }
                NxSha256_Add(&sha, bufA, chunk);
                rem -= (uint32_t)chunk;
                written += chunk;
            }
        }
        else if (op == OP_ADD)
        {
            uint8_t args[4];
            if (!ZReadExact(zr, args, sizeof(args)))
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            uint32_t len = ReadU32LE(args);
            if ((uint64_t)len > newSize - written)
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            uint32_t rem = len;
            while (rem > 0)
            {
                if (going != NULL && !going(ctx))
                {
                    res = NX_PATCH_STOPPED;
                    goto cleanup;
                }
                size_t chunk = rem < CHUNK_SIZE ? rem : CHUNK_SIZE;
                if (!ZReadExact(zr, bufA, chunk))
                {
                    res = NX_PATCH_CORRUPT;
                    goto cleanup;
                }
                if (fwrite(bufA, 1, chunk, outF) != chunk)
                {
                    res = NX_PATCH_IO_OUT;
                    goto cleanup;
                }
                NxSha256_Add(&sha, bufA, chunk);
                rem -= (uint32_t)chunk;
                written += chunk;
            }
        }
        else if (op == OP_DIFF)
        {
            uint8_t args[12];
            if (!ZReadExact(zr, args, sizeof(args)))
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            uint64_t off = ReadU64LE(args);
            uint32_t len = ReadU32LE(args + 8);
            if (off > oldSize || (uint64_t)len > oldSize - off || (uint64_t)len > newSize - written)
            {
                res = NX_PATCH_CORRUPT;
                goto cleanup;
            }
            if (fseeko(oldF, (off_t)off, SEEK_SET) != 0)
            {
                res = NX_PATCH_IO_OLD;
                goto cleanup;
            }
            uint32_t rem = len;
            while (rem > 0)
            {
                if (going != NULL && !going(ctx))
                {
                    res = NX_PATCH_STOPPED;
                    goto cleanup;
                }
                size_t chunk = rem < CHUNK_SIZE ? rem : CHUNK_SIZE;
                if (fread(bufA, 1, chunk, oldF) != chunk)
                {
                    res = NX_PATCH_IO_OLD;
                    goto cleanup;
                }
                if (!ZReadExact(zr, bufB, chunk))
                {
                    res = NX_PATCH_CORRUPT;
                    goto cleanup;
                }
                for (size_t i = 0; i < chunk; i++)
                    bufA[i] = (uint8_t)(bufA[i] + bufB[i]);
                if (fwrite(bufA, 1, chunk, outF) != chunk)
                {
                    res = NX_PATCH_IO_OUT;
                    goto cleanup;
                }
                NxSha256_Add(&sha, bufA, chunk);
                rem -= (uint32_t)chunk;
                written += chunk;
            }
        }
        else
        {
            res = NX_PATCH_CORRUPT;
            goto cleanup;
        }
    }

    if (written != newSize || !ZFinish(zr))
    {
        res = NX_PATCH_CORRUPT;
        goto cleanup;
    }
    if (fflush(outF) != 0 || ferror(outF))
    {
        res = NX_PATCH_IO_OUT;
        goto cleanup;
    }
    if (outSha256Hex != NULL)
        NxSha256_Hex(&sha, outSha256Hex);
    res = NX_PATCH_OK;

cleanup:
    if (zInit)
        inflateEnd(&zr->zs);
    free(zr);
    free(bufA);
    free(bufB);
    if (oldF != NULL)
        fclose(oldF);
    if (patchF != NULL)
        fclose(patchF);
    if (outF != NULL)
    {
        if (fclose(outF) != 0 && res == NX_PATCH_OK)
            res = NX_PATCH_IO_OUT;
    }
    return res;
}

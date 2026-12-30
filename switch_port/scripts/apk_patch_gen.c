/*
 * Host binary delta generator for NXAPKP01 (paired with switch_port/src/nx_apk_patch.c).
 * Compile: gcc -O2 -Wall -Wextra -o apk_patch_gen apk_patch_gen.c -lz
 * Usage:   apk_patch_gen <old.apk> <new.apk> <out.patch>
 */
#define _FILE_OFFSET_BITS 64
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#define PATCH_MAGIC "NXAPKP01"
#define HEADER_SIZE 40
#define WIN 32
#define STRIDE 16
#define HASH_BITS 24
#define HASH_SIZE (1u << HASH_BITS)
#define HASH_MASK (HASH_SIZE - 1u)
#define EMPTY_SLOT 0xFFFFFFFFu
#define MIN_COPY 32
#define ZBUF_SIZE (64 * 1024)

enum
{
    OP_END = 0,
    OP_COPY = 1,
    OP_ADD = 2,
};

static void WriteU32LE(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void WriteU64LE(uint8_t *p, uint64_t v)
{
    WriteU32LE(p, (uint32_t)(v & 0xffffffffu));
    WriteU32LE(p + 4, (uint32_t)(v >> 32));
}

static uint32_t HashWindow(const uint8_t *p)
{
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < WIN; i += 8)
    {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h ^= w;
        h *= 1099511628211ULL;
    }
    h ^= h >> 33;
    return (uint32_t)(h & HASH_MASK);
}

static uint8_t *ReadWhole(const char *path, uint64_t *outSize)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        perror(path);
        return NULL;
    }
    if (fseeko(f, 0, SEEK_END) != 0)
    {
        fclose(f);
        return NULL;
    }
    off_t sz = ftello(f);
    if (sz < 0)
    {
        fclose(f);
        return NULL;
    }
    if (fseeko(f, 0, SEEK_SET) != 0)
    {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)(sz > 0 ? sz : 1));
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz)
    {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *outSize = (uint64_t)sz;
    return buf;
}

typedef struct
{
    FILE *f;
    z_stream zs;
    uint8_t outBuf[ZBUF_SIZE];
    uint64_t rawBytes;
} ZWriter;

static int ZWrite(ZWriter *zw, const void *data, size_t len)
{
    zw->rawBytes += len;
    zw->zs.next_in = (Bytef *)data;
    zw->zs.avail_in = (uInt)len;
    while (zw->zs.avail_in > 0)
    {
        zw->zs.next_out = zw->outBuf;
        zw->zs.avail_out = ZBUF_SIZE;
        if (deflate(&zw->zs, Z_NO_FLUSH) == Z_STREAM_ERROR)
            return -1;
        size_t have = ZBUF_SIZE - zw->zs.avail_out;
        if (have > 0 && fwrite(zw->outBuf, 1, have, zw->f) != have)
            return -1;
    }
    return 0;
}

static int ZFlushEnd(ZWriter *zw)
{
    zw->zs.next_in = NULL;
    zw->zs.avail_in = 0;
    for (;;)
    {
        zw->zs.next_out = zw->outBuf;
        zw->zs.avail_out = ZBUF_SIZE;
        int ret = deflate(&zw->zs, Z_FINISH);
        if (ret == Z_STREAM_ERROR)
            return -1;
        size_t have = ZBUF_SIZE - zw->zs.avail_out;
        if (have > 0 && fwrite(zw->outBuf, 1, have, zw->f) != have)
            return -1;
        if (ret == Z_STREAM_END)
            return 0;
    }
}

static int EmitAdd(ZWriter *zw, const uint8_t *data, uint64_t len)
{
    while (len > 0)
    {
        uint32_t chunk = len > 0x40000000ULL ? 0x40000000u : (uint32_t)len;
        uint8_t hdr[5];
        hdr[0] = OP_ADD;
        WriteU32LE(hdr + 1, chunk);
        if (ZWrite(zw, hdr, sizeof(hdr)) != 0)
            return -1;
        if (ZWrite(zw, data, chunk) != 0)
            return -1;
        data += chunk;
        len -= chunk;
    }
    return 0;
}

static int EmitCopy(ZWriter *zw, uint64_t off, uint64_t len)
{
    while (len > 0)
    {
        uint32_t chunk = len > 0x40000000ULL ? 0x40000000u : (uint32_t)len;
        uint8_t hdr[13];
        hdr[0] = OP_COPY;
        WriteU64LE(hdr + 1, off);
        WriteU32LE(hdr + 9, chunk);
        if (ZWrite(zw, hdr, sizeof(hdr)) != 0)
            return -1;
        off += chunk;
        len -= chunk;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 4)
    {
        fprintf(stderr, "Usage: %s <old.apk> <new.apk> <out.patch>\n", argv[0]);
        return 2;
    }
    uint64_t oldSize = 0, newSize = 0;
    uint8_t *oldBuf = ReadWhole(argv[1], &oldSize);
    uint8_t *newBuf = ReadWhole(argv[2], &newSize);
    if (!oldBuf || !newBuf)
        return 1;
    if (oldSize >= 0xFFFFFFFFULL)
    {
        fprintf(stderr, "old file too large (>= 4GB)\n");
        return 1;
    }

    uint32_t *ht = (uint32_t *)malloc((size_t)HASH_SIZE * sizeof(uint32_t));
    if (!ht)
    {
        fprintf(stderr, "OOM hash table\n");
        return 1;
    }
    memset(ht, 0xFF, (size_t)HASH_SIZE * sizeof(uint32_t));

    if (oldSize >= WIN)
    {
        for (uint64_t pos = 0; pos + WIN <= oldSize; pos += STRIDE)
        {
            uint32_t h = HashWindow(oldBuf + pos);
            ht[h] = (uint32_t)pos;
        }
    }

    FILE *out = fopen(argv[3], "wb");
    if (!out)
    {
        perror(argv[3]);
        return 1;
    }

    uint8_t hdr[HEADER_SIZE];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, PATCH_MAGIC, 8);
    WriteU64LE(hdr + 8, oldSize);
    WriteU64LE(hdr + 16, newSize);
    if (fwrite(hdr, 1, HEADER_SIZE, out) != HEADER_SIZE)
    {
        fprintf(stderr, "write header failed\n");
        return 1;
    }

    ZWriter zw;
    memset(&zw, 0, sizeof(zw));
    zw.f = out;
    if (deflateInit(&zw.zs, Z_DEFAULT_COMPRESSION) != Z_OK)
    {
        fprintf(stderr, "deflateInit failed\n");
        return 1;
    }

    uint64_t pos = 0;
    uint64_t litStart = 0;
    uint64_t copyTotal = 0, addTotal = 0;

    while (pos + WIN <= newSize)
    {
        uint32_t h = HashWindow(newBuf + pos);
        uint32_t cand = ht[h];
        if (cand != EMPTY_SLOT && memcmp(oldBuf + cand, newBuf + pos, WIN) == 0)
        {
            uint64_t oldPos = cand;
            uint64_t newPos = pos;

            /* Extend backwards into pending literals */
            while (newPos > litStart && oldPos > 0 && newBuf[newPos - 1] == oldBuf[oldPos - 1])
            {
                newPos--;
                oldPos--;
            }

            /* Extend forwards */
            uint64_t matchLen = (pos - newPos) + WIN;
            while (newPos + matchLen < newSize && oldPos + matchLen < oldSize
                   && newBuf[newPos + matchLen] == oldBuf[oldPos + matchLen])
            {
                matchLen++;
            }

            if (matchLen >= MIN_COPY)
            {
                if (newPos > litStart)
                {
                    if (EmitAdd(&zw, newBuf + litStart, newPos - litStart) != 0)
                        return 1;
                    addTotal += newPos - litStart;
                }
                if (EmitCopy(&zw, oldPos, matchLen) != 0)
                    return 1;
                copyTotal += matchLen;
                pos = newPos + matchLen;
                litStart = pos;
                continue;
            }
        }
        pos++;
    }

    if (newSize > litStart)
    {
        if (EmitAdd(&zw, newBuf + litStart, newSize - litStart) != 0)
            return 1;
        addTotal += newSize - litStart;
    }

    uint8_t endOp = OP_END;
    if (ZWrite(&zw, &endOp, 1) != 0 || ZFlushEnd(&zw) != 0)
    {
        fprintf(stderr, "deflate failed\n");
        return 1;
    }
    deflateEnd(&zw.zs);

    /* Patch raw_stream_size into header */
    WriteU64LE(hdr + 24, zw.rawBytes);
    if (fseeko(out, 0, SEEK_SET) != 0 || fwrite(hdr, 1, HEADER_SIZE, out) != HEADER_SIZE)
    {
        fprintf(stderr, "header update failed\n");
        return 1;
    }
    if (fclose(out) != 0)
    {
        perror("fclose");
        return 1;
    }

    free(ht);
    free(oldBuf);
    free(newBuf);

    fprintf(stderr, "apk_patch_gen: old=%llu new=%llu copied=%llu (%.2f%%) added=%llu\n",
            (unsigned long long)oldSize, (unsigned long long)newSize,
            (unsigned long long)copyTotal, newSize ? (100.0 * (double)copyTotal / (double)newSize) : 100.0,
            (unsigned long long)addTotal);
    return 0;
}

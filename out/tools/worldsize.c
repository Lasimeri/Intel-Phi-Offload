/* worldsize: what a Minecraft save holds, measured. Reads .mca paths from stdin (one a line), groups
 * them by the name of the directory each sits in (region, entities, poi), and for every chunk slot
 * reads the location entry, the length and the compression type, then counts the stored bytes and
 * the bytes after decompression (zlib and gzip are inflated in full; LZ4 block streams are walked by
 * their block heads; type 3 is stored raw). Self-checks: slots used = sum over the types + external +
 * undecided; file bytes are summed for a comparison with du. Nothing is written anywhere. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { KINDS = 16, TYPES = 5, SECTOR = 4096, FLAT = 16 * 16 * 384 * 2 };

struct kind {
    char name[64];
    long files, file_bytes, used, stored, raw, max_raw, by_type[TYPES], external, undecided;
};

static struct kind kinds[KINDS];
static int nkinds;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }

static struct kind *kind_of(const char *path) {
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    char *slash = strrchr(buf, '/');
    const char *name = "(none)";
    if (slash) {
        *slash = 0;
        char *up = strrchr(buf, '/');
        name = up ? up + 1 : buf;
    }
    for (int i = 0; i < nkinds; i++)
        if (!strcmp(kinds[i].name, name)) return &kinds[i];
    if (nkinds == KINDS) return &kinds[KINDS - 1];
    snprintf(kinds[nkinds].name, sizeof kinds[nkinds].name, "%s", name);
    return &kinds[nkinds++];
}

/* Bytes after inflation, or -1 when the stream is broken. */
static long inflated(const uint8_t *in, long n) {
    static uint8_t out[1 << 16];
    z_stream z;
    memset(&z, 0, sizeof z);
    if (inflateInit2(&z, 47) != Z_OK) return -1; /* 47: zlib or gzip, detected */
    z.next_in = (Bytef *)in;
    z.avail_in = (uInt)n;
    int r;
    do {
        z.next_out = out;
        z.avail_out = sizeof out;
        r = inflate(&z, Z_NO_FLUSH);
    } while (r == Z_OK);
    long total = (long)z.total_out;
    inflateEnd(&z);
    return r == Z_STREAM_END ? total : -1;
}

/* Bytes after decompression of an LZ4 block stream (magic "LZ4Block", token, lengths, checksum), or -1. */
static long lz4_blocks(const uint8_t *in, long n) {
    long at = 0, total = 0;
    while (at + 21 <= n) {
        if (memcmp(in + at, "LZ4Block", 8)) return -1;
        uint32_t comp = le32(in + at + 9), orig = le32(in + at + 13);
        if (orig == 0) return total;
        total += orig;
        at += 21 + (long)comp;
    }
    return -1;
}

static void one(const char *path) {
    struct kind *k = kind_of(path);
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "worldsize: cannot open %s\n", path); k->undecided++; return; }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(size > 0 ? (size_t)size : 1);
    if (!d || fread(d, 1, (size_t)size, f) != (size_t)size) { fprintf(stderr, "worldsize: cannot read %s\n", path); k->undecided++; fclose(f); free(d); return; }
    fclose(f);
    k->files++;
    k->file_bytes += size;
    if (size >= 2 * SECTOR)
        for (int i = 0; i < 1024; i++) {
            uint32_t loc = be32(d + 4 * i);
            if (!loc) continue;
            k->used++;
            long at = (long)(loc >> 8) * SECTOR;
            if (at + 5 > size) { k->undecided++; continue; }
            long len = be32(d + at);
            int type = d[at + 4];
            if (type & 0x80) { k->external++; continue; }
            if (len < 1 || at + 4 + len > size || type < 1 || type >= TYPES) { k->undecided++; continue; }
            long raw = type == 3 ? len - 1 : type == 4 ? lz4_blocks(d + at + 5, len - 1) : inflated(d + at + 5, len - 1);
            if (raw < 0) { k->undecided++; continue; }
            k->by_type[type]++;
            k->stored += len - 1;
            k->raw += raw;
            if (raw > k->max_raw) k->max_raw = raw;
        }
    free(d);
}

int main(void) {
    char line[4096];
    long paths = 0;
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!*line) continue;
        paths++;
        one(line);
    }
    if (!paths) { printf("worldsize: no paths on stdin, nothing measured\n"); return 1; }
    int bad = 0;
    printf("%-10s %6s %12s %8s %12s %14s %10s %9s  %s\n", "dir", "files", "file bytes", "chunks", "stored B", "decompressed B", "largest B", "mean B", "gzip/zlib/raw/lz4, external, undecided");
    for (int i = 0; i < nkinds; i++) {
        struct kind *k = &kinds[i];
        long typed = 0;
        for (int t = 1; t < TYPES; t++) typed += k->by_type[t];
        if (typed + k->external + k->undecided != k->used) bad = 1;
        printf("%-10s %6ld %12ld %8ld %12ld %14ld %10ld %9ld  %ld/%ld/%ld/%ld, %ld, %ld\n", k->name, k->files, k->file_bytes, typed, k->stored, k->raw,
               k->max_raw, typed ? k->raw / typed : 0, k->by_type[1], k->by_type[2], k->by_type[3], k->by_type[4], k->external, k->undecided);
        if (!strcmp(k->name, "region"))
            printf("%-10s flat mirror, arithmetic: %ld chunks x %d B (16 x 16 x 384 blocks, 2 B a block) = %ld B\n", "", typed, FLAT, typed * FLAT);
    }
    printf("self-check (slots used = typed + external + undecided, every dir): %s\n", bad ? "FAILED" : "holds");
    return bad;
}

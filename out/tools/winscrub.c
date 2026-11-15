/* winscrub: count and, with "zero", clear the non-zero bytes of a range of the card window.
 * It maps the file (no write() and no open flag that could truncate it), refuses a range that is
 * not inside the file or that reaches below FROM_MIN, and reports what it found per 16 MiB.
 *   winscrub FILE FROM_MIB TO_MIB [zero] */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define FROM_MIN 32u /* below this lies the matrix data area and the control lines: never touched here */

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: winscrub FILE FROM_MIB TO_MIB [zero]\n"); return 2; }
    unsigned long from = strtoul(argv[2], NULL, 10), to = strtoul(argv[3], NULL, 10);
    int zero = argc > 4 && !strcmp(argv[4], "zero");
    struct stat st;
    int fd = open(argv[1], O_RDWR);
    if (fd < 0 || fstat(fd, &st)) { perror(argv[1]); return 1; }
    if (from < FROM_MIN || to <= from || (uint64_t)to << 20 > (uint64_t)st.st_size) {
        fprintf(stderr, "winscrub: range [%lu, %lu) MiB refused (file is %lld bytes, floor %u MiB)\n", from, to, (long long)st.st_size, FROM_MIN);
        return 2;
    }
    uint8_t *w = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (w == MAP_FAILED) { perror("mmap"); return 1; }
    uint64_t total = 0;
    for (unsigned long m = from; m < to; m += 16) {
        unsigned long end = m + 16 < to ? m + 16 : to;
        uint64_t nz = 0;
        for (uint64_t i = (uint64_t)m << 20; i < (uint64_t)end << 20; i++) nz += w[i] != 0;
        printf("  [%4lu, %4lu) MiB: %llu non-zero bytes\n", m, end, (unsigned long long)nz);
        total += nz;
    }
    printf("winscrub: [%lu, %lu) MiB holds %llu non-zero bytes\n", from, to, (unsigned long long)total);
    if (zero) {
        memset(w + ((uint64_t)from << 20), 0, (uint64_t)(to - from) << 20);
        uint64_t left = 0;
        for (uint64_t i = (uint64_t)from << 20; i < (uint64_t)to << 20; i++) left += w[i] != 0;
        printf("winscrub: zeroed; %llu non-zero bytes left (want 0); file still %lld bytes\n", (unsigned long long)left, (long long)st.st_size);
        return left != 0;
    }
    return 0;
}

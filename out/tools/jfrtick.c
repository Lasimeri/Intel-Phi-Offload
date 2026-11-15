/* jfrtick: digest of `jfr print --events jdk.CPUTimeSample` text. One pass: CPU time by thread
 * group, and for the server thread the part of the tick each sample falls in (the first marker,
 * in order from the most specific, found anywhere in its stack). Checks itself: every sample lands
 * in exactly one group and one part, and the block count is printed for comparison with
 * `jfr summary`.   jfrtick FILE PERIOD_MS SERVER_TICKS */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXF 96
#define MAXG 64

static const struct { const char *marker, *name; } PART[] = {
    { "ServerLevel.tickChunk(", "chunk ticks (ServerLevel.tickChunk)" },
    { "NaturalSpawner.", "mob spawning" },
    { "ServerChunkCache.tickChunks", "chunk loop outside tickChunk" },
    { "tickBlockEntities", "block entities" },
    { "tickNonPassenger", "entities" },
    { "EntityTickList.forEach", "entities" },
    { "LevelTicks.tick", "scheduled block and fluid ticks" },
    { "ChunkMap.tick", "chunk map (load, unload, tracking)" },
    { "ServerChunkCache.tick(", "chunk cache tick, other" },
    { "ServerLevel.tick(", "level tick, other" },
    { "ServerConnectionListener.tick", "network" },
    { "PlayerList.", "players (list, saving, broadcast)" },
    { "MinecraftServer.saveEverything", "saving" },
    { "MinecraftServer.tickServer", "server tick, other" },
    { "NoiseBasedChunkGenerator.", "terrain generation on the server thread" },
    { "ChunkMap.", "chunk tasks between ticks" },
    { "ServerChunkCache.", "chunk tasks between ticks" },
    { "ThreadedLevelLightEngine.", "lighting tasks" },
};
#define NPART ((int)(sizeof PART / sizeof PART[0]))
static const char *SUB[] = { "randomTick(", "tickPrecipitation", "tickThunder", "isRandomlyTicking", "getBlockState" };
#define NSUB 5

struct grp { char name[64]; long n; };
static struct grp G[MAXG]; static int ng;
struct leaf { char name[160]; long n; };
static struct leaf L[4096]; static int nl;

static void add_group(const char *thread)
{
    char g[64];
    size_t k = strlen(thread);
    snprintf(g, sizeof g, "%s", thread);
    if (k >= sizeof g) k = sizeof g - 1;
    while (k && ((g[k - 1] >= '0' && g[k - 1] <= '9') || g[k - 1] == '-' || g[k - 1] == ' ' || g[k - 1] == '#')) g[--k] = 0;
    if (!k) snprintf(g, sizeof g, "(numbered)");
    for (int i = 0; i < ng; i++) if (!strcmp(G[i].name, g)) { G[i].n++; return; }
    if (ng < MAXG) { snprintf(G[ng].name, sizeof G[0].name, "%s", g); G[ng++].n = 1; }
}
static void add_leaf(const char *frame)
{
    char f[160];
    snprintf(f, sizeof f, "%s", frame);
    char *p = strstr(f, " line:");
    if (p) *p = 0;
    for (int i = 0; i < nl; i++) if (!strcmp(L[i].name, f)) { L[i].n++; return; }
    if (nl < 4096) { snprintf(L[nl].name, sizeof L[0].name, "%s", f); L[nl++].n = 1; }
}
static int by_n_g(const void *a, const void *b) { long d = ((const struct grp *)b)->n - ((const struct grp *)a)->n; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static int by_n_l(const void *a, const void *b) { long d = ((const struct leaf *)b)->n - ((const struct leaf *)a)->n; return d > 0 ? 1 : d < 0 ? -1 : 0; }

int main(int argc, char **argv)
{
    static char line[4096], frames[MAXF][256], thread[128];
    long part[NPART + 1] = { 0 }, sub[NSUB + 1] = { 0 }, blocks = 0, server = 0, total = 0, failed = 0, nothread = 0;
    int nf = 0, in_stack = 0, in_block = 0;
    if (argc < 4) { fprintf(stderr, "usage: jfrtick FILE PERIOD_MS SERVER_TICKS\n"); return 2; }
    FILE *f = fopen(argv[1], "r");
    double period = atof(argv[2]), ticks = atof(argv[3]);
    if (!f) { perror(argv[1]); return 1; }
    while (fgets(line, sizeof line, f)) {
        char *s = line + strspn(line, " \t");
        s[strcspn(s, "\r\n")] = 0;
        if (!strncmp(s, "jdk.CPUTimeSample {", 19)) { in_block = 1; nf = 0; thread[0] = 0; in_stack = 0; blocks++; continue; }
        if (!in_block) continue;
        if (!strncmp(s, "eventThread = \"", 15)) { char *e = strchr(s + 15, '"'); if (e) *e = 0; snprintf(thread, sizeof thread, "%s", s + 15); continue; }
        if (!strncmp(s, "failed = true", 13)) { failed++; continue; }
        if (!strncmp(s, "stackTrace = [", 14)) { in_stack = 1; continue; }
        if (in_stack && s[0] == ']') { in_stack = 0; continue; }
        if (in_stack) { if (nf < MAXF && strncmp(s, "...", 3)) snprintf(frames[nf++], sizeof frames[0], "%s", s); continue; }
        if (s[0] == '}') {
            in_block = 0;
            if (!thread[0]) { nothread++; continue; }
            total++;
            add_group(thread);
            if (strcmp(thread, "Server thread")) continue;
            server++;
            int p = NPART;
            for (int k = 0; k < NPART && p == NPART; k++)
                for (int i = 0; i < nf; i++) if (strstr(frames[i], PART[k].marker)) { p = k; break; }
            part[p]++;
            if (p == 0) {
                int q = NSUB;
                for (int k = 0; k < NSUB && q == NSUB; k++)
                    for (int i = 0; i < nf; i++) if (strstr(frames[i], SUB[k])) { q = k; break; }
                sub[q]++;
                if (nf) add_leaf(frames[0]);
            }
        }
    }
    fclose(f);
    printf("INPUT  %ld sample blocks (compare with jfr summary), %ld without a thread, %ld marked failed; %ld counted\n", blocks, nothread, failed, total);
    qsort(G, (size_t)ng, sizeof G[0], by_n_g);
    printf("THREADS  CPU by thread group, %.0f ms a sample:\n", period);
    long gsum = 0;
    for (int i = 0; i < ng; i++) { gsum += G[i].n; if (i < 10) printf("  %-34s %7ld samples  %8.2f CPU-s  %5.1f %%\n", G[i].name, G[i].n, (double)G[i].n * period / 1e3, 100.0 * (double)G[i].n / (double)total); }
    printf("CHECK  thread groups sum to %ld of %ld\n", gsum, total);
    printf("SERVER THREAD  %ld samples = %.2f CPU-s over %.0f server ticks = %.3f ms of CPU a tick\n", server, (double)server * period / 1e3, ticks, (double)server * period / ticks);
    long psum = 0;
    static struct { char name[64]; long n; } M[NPART + 1];
    int nm = 0;
    for (int k = 0; k <= NPART; k++) {
        const char *name = k < NPART ? PART[k].name : "none of the markers (idle polling, startup, other)";
        int j;
        psum += part[k];
        for (j = 0; j < nm && strcmp(M[j].name, name); j++) ;
        if (j == nm) { snprintf(M[nm].name, sizeof M[0].name, "%s", name); M[nm++].n = 0; }
        M[j].n += part[k];
    }
    for (int j = 0; j < nm; j++) if (M[j].n) printf("  %-52s %6ld  %5.1f %%  %7.3f ms a tick\n", M[j].name, M[j].n, 100.0 * (double)M[j].n / (double)server, (double)M[j].n * period / ticks);
    printf("CHECK  parts sum to %ld of %ld\n", psum, server);
    printf("INSIDE tickChunk (%ld samples):", part[0]);
    for (int k = 0; k <= NSUB; k++) printf("  %s %ld", k < NSUB ? SUB[k] : "other", sub[k]);
    printf("\n");
    qsort(L, (size_t)nl, sizeof L[0], by_n_l);
    printf("TOP FRAMES inside tickChunk:\n");
    for (int i = 0; i < nl && i < 10; i++) printf("  %5ld  %s\n", L[i].n, L[i].name);
    return 0;
}

/* strrepl.c: apply one recorded Edit-tool event to a file, exactly as the tool does.
 * Usage: strrepl FILE OLDFILE NEWFILE ALL
 *   OLDFILE / NEWFILE hold old_string / new_string byte for byte; ALL is 1 for replace_all.
 * Counts the non-overlapping occurrences of old_string first. With ALL=0 the count must be 1;
 * otherwise nothing is written and the exit code is 2 (count printed). On success prints
 * "replaced N" and exits 0. A missing FILE exits 3.
 * Build: tcc -Wall -Werror -o strrepl strrepl.c */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *slurp(const char *p, size_t *n) {
  FILE *f = fopen(p, "rb"); char *b; long m;
  if (!f) return NULL;
  if (fseek(f, 0, SEEK_END) || (m = ftell(f)) < 0 || fseek(f, 0, SEEK_SET)) { fclose(f); return NULL; }
  b = malloc((size_t)m + 1);
  if (!b || fread(b, 1, (size_t)m, f) != (size_t)m) { fclose(f); free(b); return NULL; }
  b[m] = 0; *n = (size_t)m; fclose(f); return b;
}

static size_t find(const char *h, size_t hn, size_t from, const char *nd, size_t nn) {
  size_t i;
  if (nn == 0 || hn < nn) return (size_t)-1;
  for (i = from; i + nn <= hn; i++) if (h[i] == nd[0] && !memcmp(h + i, nd, nn)) return i;
  return (size_t)-1;
}

int main(int argc, char **argv) {
  size_t fn, on, nn, cnt = 0, at, pos;
  char *f, *o, *n; int all; FILE *w;
  if (argc != 5) { fprintf(stderr, "usage: strrepl FILE OLDFILE NEWFILE ALL\n"); return 1; }
  f = slurp(argv[1], &fn); if (!f) { printf("missing %s\n", argv[1]); return 3; }
  o = slurp(argv[2], &on); n = slurp(argv[3], &nn);
  if (!o || !n) { fprintf(stderr, "strrepl: cannot read old/new\n"); return 1; }
  all = atoi(argv[4]);
  for (pos = 0; (at = find(f, fn, pos, o, on)) != (size_t)-1; pos = at + on) cnt++;
  if (cnt == 0 || (!all && cnt != 1)) { printf("occurrences %lu\n", (unsigned long)cnt); return 2; }
  w = fopen(argv[1], "wb"); if (!w) { perror(argv[1]); return 1; }
  for (pos = 0; (at = find(f, fn, pos, o, on)) != (size_t)-1; pos = at + on) {
    fwrite(f + pos, 1, at - pos, w); fwrite(n, 1, nn, w);
    if (!all) { pos = at + on; break; }
  }
  fwrite(f + pos, 1, fn - pos, w);
  if (fclose(w)) { perror(argv[1]); return 1; }
  printf("replaced %lu\n", (unsigned long)(all ? cnt : 1));
  return 0;
}

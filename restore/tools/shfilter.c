/* shfilter.c: turn one recorded shell command into its file-operation skeleton.
 *
 * The recorded command is parsed (never run): lists, pipelines, if/for/while/until/case,
 * groups, subshells, function bodies, command substitutions, process substitutions,
 * heredocs. Every simple command is numbered in text order (ordinal) and either KEPT
 * verbatim (cd, assignments, shell builtins, and a whitelist of text and file tools such
 * as cat, sed, awk, cp, mv, mkdir, tee, printf) or DROPPED: its words, redirects and
 * heredoc bodies are replaced by ":" (or by "false" when its ordinal is named with -f,
 * to reproduce a step that failed in the original run). The skeleton goes to stdout;
 * one report line a simple command goes to stderr:
 *   KEEP|DROP|FAIL <ordinal> line=<n> name=<word> [redir=<op><target>]... [pipe=<k>/<n>]
 *   FLAG <ordinal> <reason>
 * Options: -f N[,N...] dropped ordinals that become "false"
 *          -d N[,N...] kept ordinals that are dropped anyway
 *          -k N[,N...] dropped ordinals that are kept anyway
 * Exit 0 on a full parse, 2 when the parser met something it could not place (the
 * skeleton is then still printed and the report says where).
 * Build: tcc -Wall -Werror -o shfilter shfilter.c  (also gcc -Wall -Wextra -Werror). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static char *T;           /* the command text */
static int N;             /* its length */
static int bad;           /* parse problems seen */
static int DRY;           /* >0 while peeking: parse without side effects */

/* ---- edits: (start, end, replacement) applied at the end, sorted by start ---- */
typedef struct { int s, e; const char *r; } Edit;
static Edit *ED; static int NED, CED;
static void edit_add(int s, int e, const char *r) {
  if (DRY) return;
  if (NED == CED) { CED = CED ? CED * 2 : 256; ED = realloc(ED, sizeof(Edit) * (size_t)CED); if (!ED) exit(3); }
  ED[NED].s = s; ED[NED].e = e; ED[NED].r = r; NED++;
}

/* ---- option lists ---- */
static int in_list(const char *list, int n) {
  const char *p = list;
  if (!p) return 0;
  while (*p) { int v = atoi(p); if (v == n) return 1; while (*p && *p != ',') p++; if (*p) p++; }
  return 0;
}
static const char *OPT_F, *OPT_D, *OPT_K;

/* ---- simple-command records, for heredoc ownership ---- */
#define MAXC 8192
static int cmd_dropped[MAXC];
static int ncmd;

/* ---- pending heredocs ---- */
typedef struct { int cmd; char tag[128]; int strip; } Hd;
static Hd HD[64]; static int NHD;

static int line_of(int i) { int l = 1, k; for (k = 0; k < i && k < N; k++) if (T[k] == '\n') l++; return l; }

/* read the bodies of all pending heredocs starting at i (the first byte after a newline);
 * returns the index after the last terminator line */
static int read_heredocs(int i) {
  int h;
  for (h = 0; h < NHD; h++) {
    int bs = i, done = 0;
    while (i < N && !done) {
      int ls = i, le = i, k;
      while (le < N && T[le] != '\n') le++;
      k = ls;
      if (HD[h].strip) while (k < le && T[k] == '\t') k++;
      if ((int)strlen(HD[h].tag) == le - k && strncmp(T + k, HD[h].tag, (size_t)(le - k)) == 0) done = 1;
      i = le < N ? le + 1 : le;
    }
    if (!done) { if (!DRY) { fprintf(stderr, "FLAG - heredoc '%s' has no terminator (line %d)\n", HD[h].tag, line_of(bs)); bad++; } }
    if (HD[h].cmd >= 0 && HD[h].cmd < MAXC && cmd_dropped[HD[h].cmd]) edit_add(bs, i, "");
  }
  NHD = 0;
  return i;
}

static int is_blank(char c) { return c == ' ' || c == '\t'; }
static int is_meta(char c) { return c == ' ' || c == '\t' || c == '\n' || c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '(' || c == ')'; }

static int parse_list(int i, int stop_rparen);
static int scan_word(int i);

/* skip blanks and backslash-newlines (not newlines) */
static int skip_blank(int i) {
  for (;;) {
    if (i < N && is_blank(T[i])) { i++; continue; }
    if (i + 1 < N && T[i] == '\\' && T[i + 1] == '\n') { i += 2; continue; }
    return i;
  }
}
/* skip blanks, comments and newlines; reads heredoc bodies after each newline */
static int skip_space(int i) {
  for (;;) {
    i = skip_blank(i);
    if (i < N && T[i] == '#') { while (i < N && T[i] != '\n') i++; continue; }
    if (i < N && T[i] == '\n') { i = DRY ? i + 1 : read_heredocs(i + 1); continue; }
    return i;
  }
}

/* $( ... ) after the "$(" ; returns index after ")" */
static int scan_cmdsub(int i) {
  i = parse_list(i, 1);
  if (i < N && T[i] == ')') return i + 1;
  if (!DRY) { fprintf(stderr, "FLAG - unclosed $( at line %d\n", line_of(i)); bad++; }
  return i;
}
/* arithmetic $(( ... )) after "$((" ; returns index after "))" */
static int scan_arith(int i) {
  int depth = 2;
  while (i < N && depth > 0) { if (T[i] == '(') depth++; else if (T[i] == ')') depth--; i++; }
  return i;
}
static int scan_sq(int i) { /* after opening ' */ while (i < N && T[i] != '\'') i++; return i < N ? i + 1 : i; }
static int scan_dollar_sq(int i) { while (i < N && T[i] != '\'') { if (T[i] == '\\') i++; i++; } return i < N ? i + 1 : i; }
static int scan_bq(int i) { while (i < N && T[i] != '`') { if (T[i] == '\\') i++; i++; } return i < N ? i + 1 : i; }
static int scan_brace(int i) { /* after "${" */
  int depth = 1;
  while (i < N && depth > 0) {
    char c = T[i];
    if (c == '\\') { i += 2; continue; }
    if (c == '\'') { i = scan_sq(i + 1); continue; }
    if (c == '"') { i++; while (i < N && T[i] != '"') { if (T[i] == '\\') i++; i++; } i++; continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '(') { i = (i + 2 < N && T[i + 2] == '(') ? scan_arith(i + 3) : scan_cmdsub(i + 2); continue; }
    if (c == '{') depth++; else if (c == '}') depth--;
    i++;
  }
  return i;
}
static int scan_dq(int i) { /* after opening " */
  while (i < N && T[i] != '"') {
    char c = T[i];
    if (c == '\\') { i += 2; continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '(') { i = (i + 2 < N && T[i + 2] == '(') ? scan_arith(i + 3) : scan_cmdsub(i + 2); continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '{') { i = scan_brace(i + 2); continue; }
    if (c == '`') { i = scan_bq(i + 1); continue; }
    i++;
  }
  return i < N ? i + 1 : i;
}
/* one shell word starting at i; returns its end */
static int scan_word(int i) {
  int start = i;
  while (i < N) {
    char c = T[i];
    if (c == '\\') { i += 2; continue; }
    if (c == '\'') { i = scan_sq(i + 1); continue; }
    if (c == '"') { i = scan_dq(i + 1); continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '\'') { i = scan_dollar_sq(i + 2); continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '(') { i = (i + 2 < N && T[i + 2] == '(') ? scan_arith(i + 3) : scan_cmdsub(i + 2); continue; }
    if (c == '$' && i + 1 < N && T[i + 1] == '{') { i = scan_brace(i + 2); continue; }
    if (c == '`') { i = scan_bq(i + 1); continue; }
    if ((c == '<' || c == '>') && i == start && i + 1 < N && T[i + 1] == '(') { i = scan_cmdsub(i + 2); continue; }
    if (c == '(' && i > start && T[i - 1] == '=') { /* array assignment */
      int depth = 1; i++;
      while (i < N && depth) { if (T[i] == '\'') { i = scan_sq(i + 1); continue; } if (T[i] == '"') { i = scan_dq(i + 1); continue; } if (T[i] == '(') depth++; else if (T[i] == ')') depth--; i++; }
      continue;
    }
    if (c == '(' && i > start && (T[i - 1] == '@' || T[i - 1] == '?' || T[i - 1] == '*' || T[i - 1] == '+' || T[i - 1] == '!')) { /* extglob */
      int depth = 1; i++;
      while (i < N && depth) { if (T[i] == '(') depth++; else if (T[i] == ')') depth--; i++; }
      continue;
    }
    if (is_meta(c)) break;
    i++;
  }
  return i;
}
/* copy a word without quotes into buf (best effort, for names and tags) */
static void unquote(int s, int e, char *buf, int cap) {
  int k = 0, i = s;
  while (i < e && k < cap - 1) {
    char c = T[i];
    if (c == '\\' && i + 1 < e) { buf[k++] = T[i + 1]; i += 2; continue; }
    if (c == '\'' || c == '"') { i++; continue; }
    buf[k++] = c; i++;
  }
  buf[k] = 0;
}
static int word_is(int s, int e, const char *w) { return (int)strlen(w) == e - s && strncmp(T + s, w, (size_t)(e - s)) == 0; }
static int peek_word(int i, int *e) { DRY++; *e = scan_word(i); DRY--; return *e > i; }
static int is_assignment(int s, int e) {
  int i = s;
  if (i >= e || !(isalpha((unsigned char)T[i]) || T[i] == '_')) return 0;
  while (i < e && (isalnum((unsigned char)T[i]) || T[i] == '_')) i++;
  if (i < e && T[i] == '[') { while (i < e && T[i] != ']') i++; if (i < e) i++; }
  if (i < e && T[i] == '+') i++;
  return i < e && T[i] == '=';
}

static const char *WL[] = {
  "cat", "sed", "awk", "gawk", "grep", "egrep", "fgrep", "head", "tail", "sort", "uniq", "cut", "tr",
  "paste", "printf", "echo", "cp", "mv", "mkdir", "touch", "tee", "wc", "ls", "date", "basename",
  "dirname", "readlink", "realpath", "stat", "chmod", "sha256sum", "md5sum", "sha1sum", "cmp", "diff",
  "comm", "seq", "expr", "test", "[", "true", "false", ":", "cd", "export", "set", "shopt", "local",
  "declare", "read", "column", "nl", "od", "xxd", "tac", "fold", "rev", "exit", "return", "shift",
  "unset", "let", "pwd", "install", "ln", "jq", "numfmt", "join", "split", "csplit", "truncate",
  "printenv", "pushd", "popd", "dirs", "umask", "readarray",
  "mapfile", "fmt", "expand", "unexpand", "iconv", "base64", "cksum", "sum", "nproc", "getconf",
  "find", "mktemp", "rm", 0 };
/* rm is kept by name only: the sandbox defines rm as a function that moves the file into the
 * replay's own attic inside vscratch (nothing is ever deleted) */
static int span_has(int s, int e, const char *w) { int n = (int)strlen(w), k; for (k = s; k + n <= e; k++) if (!strncmp(T + k, w, (size_t)n)) return 1; return 0; }
static int whitelisted(const char *b) {
  /* perl, command, builtin, type, hash, eval, source, xargs, env: never (they run other programs) */ int k; for (k = 0; WL[k]; k++) if (!strcmp(WL[k], b)) return 1; return 0; }

static int parse_command(int i);

static int parse_redirect(int i, int cmd, char *rbuf, int rcap, int *rlen, int *is_redir) {
  int j = i, op_s;
  *is_redir = 0;
  while (j < N && isdigit((unsigned char)T[j])) j++;
  if (j < N && T[j] == '&' && j + 1 < N && T[j + 1] == '>') j++;
  if (!(j < N && (T[j] == '<' || T[j] == '>'))) return i;
  if (j + 1 < N && T[j + 1] == '(') return i; /* process substitution: a word */
  op_s = j;
  *is_redir = 1;
  if (T[j] == '<' && j + 1 < N && T[j + 1] == '<') {
    if (j + 2 < N && T[j + 2] == '<') { /* here-string */
      int e; j = skip_blank(j + 3); e = scan_word(j); return e;
    } else {
      int strip = 0, e; char tag[128];
      j += 2; if (j < N && T[j] == '-') { strip = 1; j++; }
      j = skip_blank(j); e = scan_word(j);
      unquote(j, e, tag, (int)sizeof tag);
      if (NHD < 64 && !DRY) { HD[NHD].cmd = cmd; memcpy(HD[NHD].tag, tag, sizeof HD[NHD].tag); HD[NHD].strip = strip; NHD++; }
      if (*rlen < rcap - 40) *rlen += snprintf(rbuf + *rlen, (size_t)(rcap - *rlen), " heredoc=%s", tag);
      return e;
    }
  }
  j++;
  if (j < N && (T[j] == '>' || T[j] == '|' || T[j] == '&')) j++;
  if (T[j - 1] == '&') { /* >&N or <&N or >&- */
    if (j < N && (isdigit((unsigned char)T[j]) || T[j] == '-')) { while (j < N && (isdigit((unsigned char)T[j]) || T[j] == '-')) j++; return j; }
  }
  {
    int ws = skip_blank(j), we = scan_word(ws); char tgt[512];
    unquote(ws, we, tgt, (int)sizeof tgt);
    if (T[op_s] == '>' && strcmp(tgt, "/dev/null") && strcmp(tgt, "/dev/stderr") && strcmp(tgt, "/dev/stdout") && *rlen < rcap - 40)
      *rlen += snprintf(rbuf + *rlen, (size_t)(rcap - *rlen), " redir=%.*s%s", j - op_s, T + op_s, tgt);
    return we;
  }
}

/* pipeline bookkeeping for the report */
static int cur_pipe_k, cur_pipe_n;

static int parse_simple(int i) {
  int start = i, end = i, have_name = 0, ned0 = NED, my = DRY ? -1 : ncmd++;
  int ns = 0, ne = 0, nwords = 0, drop, j;
  char rbuf[2048]; int rlen = 0; char name[256] = "";
  char base[256]; const char *why = "";
  rbuf[0] = 0;
  if (my >= 0 && my < MAXC) cmd_dropped[my] = 0;
  for (;;) {
    int is_redir, e;
    i = skip_blank(i);
    if (i >= N) break;
    if (T[i] == ';' || T[i] == '\n' || T[i] == ')' || T[i] == '|') break;
    if (T[i] == '&' && !(i + 1 < N && T[i + 1] == '>')) break;
    e = parse_redirect(i, my, rbuf, (int)sizeof rbuf, &rlen, &is_redir);
    if (is_redir) { i = e; end = e; continue; }
    if (T[i] == '(' && have_name) { /* function definition name() body */
      if (i + 1 < N && T[i + 1] == ')') {
        int b = skip_space(i + 2);
        if (my >= 0 && my < MAXC) cmd_dropped[my] = 0;
        if (!DRY) fprintf(stderr, "KEEP %d line=%d name=%s() function\n", my, line_of(start), name);
        return parse_command(b);
      }
    }
    e = scan_word(i);
    if (e == i) { if (!DRY) { fprintf(stderr, "FLAG %d unexpected '%c' at line %d\n", my, T[i], line_of(i)); bad++; } i++; end = i; continue; }
    if (!have_name && is_assignment(i, e)) { i = e; end = e; continue; }
    if (!have_name) { have_name = 1; ns = i; ne = e; unquote(i, e, name, (int)sizeof name); }
    nwords++;
    i = e; end = e;
  }
  if (DRY) return end > i ? end : i;
  /* decide */
  {
    const char *b = strrchr(name, '/');
    snprintf(base, sizeof base, "%s", b ? b + 1 : name);
  }
  if (!have_name) drop = 0;
  else if (memchr(T + ns, '$', (size_t)(ne - ns)) || memchr(T + ns, '`', (size_t)(ne - ns))) { drop = 1; why = " (variable command)"; }
  else if (strchr(name, '/') && strncmp(name, "/usr/bin/", 9) && strncmp(name, "/bin/", 5)) { drop = 1; why = " (path command)"; }
  else if (strchr(name, '/') && !strcmp(base, "rm")) { drop = 1; why = " (rm by path: never)"; }
  else if ((!strcmp(base, "source") || !strcmp(base, ".")) && span_has(start, end, "out/harness/") && span_has(start, end, "env.sh")) { drop = 0; why = " (project env file: definitions only)"; }
  else if (!whitelisted(base)) drop = 1;
  else drop = 0;
  if (!drop && !strcmp(base, "find")) {
    for (j = start; j < end; j++) if (!strncmp(T + j, "-exec", 5) || !strncmp(T + j, "-delete", 7) || !strncmp(T + j, "-ok", 3) || !strncmp(T + j, "-fprint", 7)) { drop = 1; why = " (find with action)"; break; }
  }
  if (!drop && !strcmp(base, "perl")) {
    /* perl only as a filter: refuse system/exec/backticks/unlink */
    for (j = start; j < end; j++) if (!strncmp(T + j, "system", 6) || !strncmp(T + j, "exec", 4) || !strncmp(T + j, "unlink", 6) || !strncmp(T + j, "qx", 2)) { drop = 1; why = " (perl with system)"; break; }
  }
  if (in_list(OPT_D, my) && !drop) { drop = 1; why = " (forced by -d)"; }
  if (in_list(OPT_K, my) && drop) { drop = 0; why = " (kept by -k)"; }
  if (drop) {
    int fail = in_list(OPT_F, my);
    NED = ned0; /* forget edits nested inside the dropped words */
    edit_add(start, end, fail ? "false" : ":");
    if (my < MAXC) cmd_dropped[my] = 1;
    fprintf(stderr, "%s %d line=%d name=%s%s%s", fail ? "FAIL" : "DROP", my, line_of(start), name, why, rbuf);
  } else {
    fprintf(stderr, "KEEP %d line=%d name=%s%s%s", my, line_of(start), have_name ? name : "(assign)", why, rbuf);
  }
  if (cur_pipe_n > 1) fprintf(stderr, " pipe=%d/%d", cur_pipe_k, cur_pipe_n);
  fprintf(stderr, "\n");
  (void)nwords;
  return end > i ? end : i;
}

static int expect_kw(int i, const char *kw) {
  int e;
  i = skip_space(i);
  if (peek_word(i, &e) && word_is(i, e, kw)) return e;
  if (!DRY) { fprintf(stderr, "FLAG - expected '%s' at line %d\n", kw, line_of(i)); bad++; }
  return i;
}
static int is_stop_word(int s, int e) {
  static const char *K[] = { "then", "do", "done", "fi", "else", "elif", "esac", "}", ";;", 0 };
  int k; for (k = 0; K[k]; k++) if (word_is(s, e, K[k])) return 1;
  return 0;
}
static int trailing_redirects(int i) {
  char rbuf[1024]; int rlen = 0; rbuf[0] = 0;
  for (;;) {
    int is_redir, e;
    i = skip_blank(i);
    e = parse_redirect(i, -1, rbuf, (int)sizeof rbuf, &rlen, &is_redir);
    if (!is_redir) break;
    i = e;
  }
  if (rlen && !DRY) fprintf(stderr, "GROUP line=%d%s\n", line_of(i), rbuf);
  return i;
}

static int parse_command(int i) {
  int e;
  i = skip_blank(i);
  if (i >= N) return i;
  if (T[i] == '(') {
    if (i + 1 < N && T[i + 1] == '(') { i = scan_arith(i + 2); return trailing_redirects(i); }
    i = parse_list(i + 1, 1);
    if (i < N && T[i] == ')') i++; else { if (!DRY) { fprintf(stderr, "FLAG - unclosed ( at line %d\n", line_of(i)); bad++; } }
    return trailing_redirects(i);
  }
  if (!peek_word(i, &e)) return parse_simple(i);
  if (word_is(i, e, "{")) {
    i = parse_list(e, 0); i = expect_kw(i, "}"); return trailing_redirects(i);
  }
  if (word_is(i, e, "if")) {
    i = parse_list(e, 0); i = expect_kw(i, "then"); i = parse_list(i, 0);
    for (;;) {
      int e2; i = skip_space(i);
      if (peek_word(i, &e2) && word_is(i, e2, "elif")) { i = parse_list(e2, 0); i = expect_kw(i, "then"); i = parse_list(i, 0); continue; }
      if (peek_word(i, &e2) && word_is(i, e2, "else")) { i = parse_list(e2, 0); continue; }
      break;
    }
    i = expect_kw(i, "fi"); return trailing_redirects(i);
  }
  if (word_is(i, e, "while") || word_is(i, e, "until")) {
    i = parse_list(e, 0); i = expect_kw(i, "do"); i = parse_list(i, 0); i = expect_kw(i, "done"); return trailing_redirects(i);
  }
  if (word_is(i, e, "for") || word_is(i, e, "select")) {
    i = skip_blank(e);
    if (i + 1 < N && T[i] == '(' && T[i + 1] == '(') i = scan_arith(i + 2);
    else {
      int e2; i = scan_word(i); i = skip_space(i);
      if (peek_word(i, &e2) && word_is(i, e2, "in")) {
        i = e2;
        for (;;) { i = skip_blank(i); if (i >= N || T[i] == ';' || T[i] == '\n') break; i = scan_word(i); }
      }
    }
    i = skip_blank(i); if (i < N && T[i] == ';') i++;
    i = expect_kw(i, "do"); i = parse_list(i, 0); i = expect_kw(i, "done"); return trailing_redirects(i);
  }
  if (word_is(i, e, "case")) {
    int e2;
    i = skip_blank(e); i = scan_word(i); i = expect_kw(i, "in");
    for (;;) {
      i = skip_space(i);
      if (peek_word(i, &e2) && word_is(i, e2, "esac")) { i = e2; break; }
      if (i >= N) { if (!DRY) { fprintf(stderr, "FLAG - unclosed case\n"); bad++; } break; }
      if (T[i] == '(') i++;
      while (i < N && T[i] != ')') { if (T[i] == '\'') { i = scan_sq(i + 1); continue; } if (T[i] == '"') { i = scan_dq(i + 1); continue; } i++; }
      i++;
      i = parse_list(i, 0);
      i = skip_space(i);
      if (i + 1 < N && T[i] == ';' && (T[i + 1] == ';' || T[i + 1] == '&')) { i += 2; if (i < N && T[i] == '&') i++; }
    }
    return trailing_redirects(i);
  }
  if (word_is(i, e, "[[")) {
    int e2; i = e;
    for (;;) { i = skip_blank(i); if (i >= N) break; if (peek_word(i, &e2) && word_is(i, e2, "]]")) { i = e2; break; } if (peek_word(i, &e2)) i = e2; else i++; }
    if (!DRY) fprintf(stderr, "KEEP - line=%d name=[[\n", line_of(i));
    return trailing_redirects(i);
  }
  if (word_is(i, e, "function")) {
    i = skip_blank(e); i = scan_word(i); i = skip_blank(i);
    if (i + 1 < N && T[i] == '(' && T[i + 1] == ')') i += 2;
    i = skip_space(i); return parse_command(i);
  }
  if (word_is(i, e, "time")) return parse_command(e);
  return parse_simple(i);
}

static int parse_pipeline(int i) {
  int e, k = 0, n = 1, j;
  i = skip_blank(i);
  if (peek_word(i, &e) && word_is(i, e, "!")) i = e;
  /* count the members first (cheap: a dry scan is the parse itself, so count afterwards) */
  cur_pipe_k = 1; cur_pipe_n = 1;
  j = i; (void)j;
  for (;;) {
    i = parse_command(i);
    i = skip_blank(i);
    if (i < N && T[i] == '|' && !(i + 1 < N && T[i + 1] == '|')) {
      i++; if (i < N && T[i] == '&') i++;
      i = skip_space(i);
      k++; n++; cur_pipe_k = k + 1; cur_pipe_n = n;
      continue;
    }
    break;
  }
  cur_pipe_n = 1; cur_pipe_k = 1;
  return i;
}

static int parse_list(int i, int stop_rparen) {
  for (;;) {
    int e;
    i = skip_space(i);
    if (i >= N) return i;
    if (stop_rparen && T[i] == ')') return i;
    if (T[i] == ';' && i + 1 < N && (T[i + 1] == ';' || T[i + 1] == '&')) return i;
    if (peek_word(i, &e) && is_stop_word(i, e)) return i;
    if (T[i] == ')') { if (!DRY) { fprintf(stderr, "FLAG - stray ) at line %d\n", line_of(i)); bad++; } return i; }
    i = parse_pipeline(i);
    i = skip_blank(i);
    if (i + 1 < N && ((T[i] == '&' && T[i + 1] == '&') || (T[i] == '|' && T[i + 1] == '|'))) { i += 2; continue; }
    if (i < N && T[i] == ';' && !(i + 1 < N && (T[i + 1] == ';' || T[i + 1] == '&'))) { i++; continue; }
    if (i < N && T[i] == '&') { i++; continue; }
    if (i < N && T[i] == '\n') continue;
    if (i >= N) return i;
    if (T[i] == ')' ) { if (stop_rparen) return i; if (!DRY) { fprintf(stderr, "FLAG - stray ) at line %d\n", line_of(i)); bad++; } i++; continue; }
    if (peek_word(i, &e) && is_stop_word(i, e)) return i;
    if (T[i] == ';') return i;
    if (!DRY) { fprintf(stderr, "FLAG - unexpected '%c' at line %d\n", T[i], line_of(i)); bad++; } i++;
  }
}

static int cmp_edit(const void *a, const void *b) { const Edit *x = a, *y = b; return x->s - y->s; }

int main(int argc, char **argv) {
  size_t cap = 1 << 16, len = 0; int c, k, pos, i;
  for (k = 1; k < argc; k++) {
    if (!strcmp(argv[k], "-f") && k + 1 < argc) OPT_F = argv[++k];
    else if (!strcmp(argv[k], "-d") && k + 1 < argc) OPT_D = argv[++k];
    else if (!strcmp(argv[k], "-k") && k + 1 < argc) OPT_K = argv[++k];
    else { fprintf(stderr, "usage: shfilter [-f N,..] [-d N,..] [-k N,..] < cmd > skeleton 2> report\n"); return 1; }
  }
  T = malloc(cap); if (!T) return 3;
  while ((c = getchar()) != EOF) { if (len + 1 >= cap) { cap *= 2; T = realloc(T, cap); if (!T) return 3; } T[len++] = (char)c; }
  T[len] = 0; N = (int)len;
  i = parse_list(0, 0);
  if (i < N) { if (!DRY) { fprintf(stderr, "FLAG - parse stopped at line %d of %d\n", line_of(i), line_of(N)); bad++; } }
  if (NHD) { if (!DRY) { fprintf(stderr, "FLAG - %d heredoc(s) never closed\n", NHD); bad++; } }
  qsort(ED, (size_t)NED, sizeof(Edit), cmp_edit);
  pos = 0;
  for (k = 0; k < NED; k++) {
    if (ED[k].s < pos) { if (!DRY) { fprintf(stderr, "FLAG - overlapping edit at line %d\n", line_of(ED[k].s)); bad++; } continue; }
    fwrite(T + pos, 1, (size_t)(ED[k].s - pos), stdout);
    fputs(ED[k].r, stdout);
    pos = ED[k].e;
  }
  fwrite(T + pos, 1, (size_t)(N - pos), stdout);
  fprintf(stderr, "SUMMARY commands=%d edits=%d problems=%d\n", ncmd, NED, bad);
  return bad ? 2 : 0;
}

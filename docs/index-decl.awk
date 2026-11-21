# index-decl.awk: one source file in, one Markdown section out: the file's leading comment and its
# declarations, each with its line number. Used by docs/mkindex.sh.
#   gawk -v kind=java|c|asm|sh -v path=NAME -v header=0|1 -f docs/index-decl.awk FILE
# java: the Javadoc before the first type, every type, method, static field and mixin annotation.
# c:    the top comment, #define, struct/enum/typedef heads, function heads (prototypes when header=1).
# asm:  the top comment, global labels and .globl lines.   sh: the top comment and function heads.
BEGIN { ndoc = 0; ndecl = 0; nblk = 0; inblk = 0; typed = 0; top = 1; lines = 0; iscomment = 0; i = 0 }

function trim(s) { sub(/^[ \t]+/, "", s); sub(/[ \t\r]+$/, "", s); return s }

function uncomment(s) {
    s = trim(s)
    sub(/^\/\*\*?[ \t]?/, "", s)
    sub(/[ \t]*\*\/$/, "", s)
    sub(/^\*[ \t]?/, "", s)
    sub(/^\/\/[ \t]?/, "", s)
    sub(/^#[ \t]?/, "", s)
    return s
}

function decl(s) {
    s = trim(s)
    if (length(s) > 150) s = substr(s, 1, 147) "..."
    d[++ndecl] = sprintf("%5d  %s", FNR, s)
}

{ lines = FNR }

kind == "java" {
    if (!typed) {
        if (!inblk && $0 ~ /^[ \t]*\/\*\*/) { inblk = 1; nblk = 0 }
        if (inblk) { blk[++nblk] = $0; if ($0 ~ /\*\//) inblk = 0 }
    }
    if ($0 ~ /^[ \t]*@(Mixin|Inject|WrapOperation|WrapMethod|Redirect|ModifyArg|ModifyArgs|ModifyVariable|ModifyConstant|ModifyReturnValue|ModifyExpressionValue|Overwrite|Accessor|Invoker|Shadow)/) {
        decl($0)
    } else if ($0 ~ /^[ \t]*((public|private|protected|static|final|abstract|sealed)[ \t]+)*(class|record|interface|enum)[ \t]+[A-Za-z_]/) {
        if (!typed) {
            typed = 1
            for (i = 1; i <= nblk; i++) doc[++ndoc] = uncomment(blk[i])
        }
        decl($0)
    } else if ($0 ~ /^[ \t]*(public|private|protected|static)[^=;(]*\(/ && $0 !~ /;[ \t]*$/) {
        decl($0)
    } else if ($0 ~ /^[ \t]*((public|private|protected)[ \t]+)?static[ \t]+(final|volatile)[ \t]/) {
        decl($0)
    }
    next
}

{
    if (top) {
        iscomment = 0
        if ((kind == "c" || kind == "asm") && $0 ~ /^[ \t]*(\/\*|\*|\/\/)/) iscomment = 1
        if ((kind == "sh" || kind == "asm") && $0 ~ /^[ \t]*#/ && $0 !~ /^#(include|define|if|ifdef|ifndef|endif|else|!)/) iscomment = 1
        if (iscomment) {
            if (ndoc < 14) doc[++ndoc] = uncomment($0)
        } else if ($0 !~ /^#!/ && $0 !~ /^[ \t]*$/) {
            top = 0
        }
    }
    if (kind == "c") {
        if ($0 ~ /^#define[ \t]+[A-Za-z_]/) decl($0)
        else if ($0 ~ /^(struct|enum|union|typedef)[ \t]/ && $0 !~ /;[ \t]*$/) decl($0)
        else if ($0 ~ /^_Static_assert/) decl($0)
        else if ($0 ~ /^[A-Za-z_][A-Za-z0-9_ \t*]*\(/ && (header == 1 || $0 !~ /;[ \t]*$/)) decl($0)
    } else if (kind == "asm") {
        if ($0 ~ /^[A-Za-z_][A-Za-z0-9_]*:/ || $0 ~ /^[ \t]*\.globl/) decl($0)
    } else if (kind == "sh") {
        if ($0 ~ /^[A-Za-z_][A-Za-z0-9_]*\(\)/) decl($0)
    }
}

END {
    printf "### `%s` (%d lines)\n\n", path, lines
    for (i = 1; i <= ndoc; i++) if (doc[i] != "") printf "%s\n", doc[i]
    if (ndoc) printf "\n"
    if (ndecl) {
        printf "```text\n"
        for (i = 1; i <= ndecl; i++) printf "%s\n", d[i]
        printf "```\n\n"
    }
}

#!/usr/bin/env bash
# mkbin.sh DIR: the sandbox PATH: one link a whitelisted tool (the same list shfilter keeps)
set -eu
D=$1; mkdir -p "$D"
for t in cat sed awk gawk grep egrep fgrep head tail sort uniq cut tr paste printf echo cp mv mkdir touch tee wc ls date \
  basename dirname readlink realpath stat chmod sha256sum md5sum sha1sum cmp diff comm seq expr test '[' true false column nl \
  od xxd tac fold rev install ln jq numfmt join split csplit truncate printenv fmt expand unexpand iconv base64 cksum sum \
  nproc getconf find mktemp; do
  p=$(command -v -- "$t" 2>/dev/null || true)
  case "$p" in /*) ln -sfn "$p" "$D/$t" ;; *) echo "mkbin: no $t" >&2 ;; esac
done
ls "$D" | wc -l

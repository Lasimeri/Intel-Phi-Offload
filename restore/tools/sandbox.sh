#!/usr/bin/env bash
# sandbox.sh SKELETON VTREE VSCRATCH BINDIR SNAPSHOT [NOMATCHOPT] [TRACE]
# Runs INSIDE `unshare -rmn` (own user, mount and network namespaces). Builds the view the
# recorded commands saw, with nothing writable but the replay's own copies:
#   /media/1TB-NVMe/Xeon-Phi                      -> empty tmpfs, holding only:
#   /media/1TB-NVMe/Xeon-Phi/Intel Phi Offload    -> VTREE (bind, writable)
#   /tmp                                          -> empty tmpfs, holding only:
#   /tmp/claude-1000/-home-lasimeri/03028c86-...  -> VSCRATCH (bind, writable)
#   every other mount                             -> remounted read-only
# then runs the skeleton with zsh the way the tool shell did: the shell snapshot sourced,
# setopt NO_EXTENDED_GLOB NO_BARE_GLOB_QUAL, eval of the text, stdin /dev/null, PATH holding
# only BINDIR (links to the whitelisted tools).
# NOMATCHOPT 1 (default): an unmatched glob stays literal (the replay lacks the binaries and data
# the recorded globs matched); 0: zsh default, an unmatched glob aborts, for events whose
# recorded result shows that abort.
# TRACE: a file (a path inside VSCRATCH as seen from outside) that receives one line per
# command zsh is about to run (DEBUG trap), to see which kept steps ran.
# rm is a function here: it MOVES the named files into VSCRATCH/.replay-rm (nothing is deleted).
# FAKE_EPOCH: date answers with the recorded event's time (seconds since 1970), so names and
# stamps built from date are the recorded ones.
set -u
SKEL=$1 VT=$2 VS=$3 BIN=$4 SNAP=$5 NOMATCHOPT=${6:-1} TRACE=${7:-} FAKE_EPOCH=${8:-}
OLD="/media/1TB-NVMe/Xeon-Phi/Intel Phi Offload"
SESS=/tmp/claude-1000/-home-lasimeri/03028c86-70f7-4905-b825-3b0e3198e84a
X=/media/1TB-NVMe/Xeon-Phi
die() { echo "sandbox: $*" >&2; exit 97; }
mount -t tmpfs none "$X" || die "tmpfs Xeon-Phi"
mkdir -p "$OLD" || die "mkdir old root"
mount --bind "$VT" "$OLD" || die "bind vtree"
cp "$SKEL" "$X/.skel" || die "copy skeleton"
cp "$SNAP" "$X/.snap" || die "copy snapshot"
TRIN=""
[ -n "$TRACE" ] && TRIN="$SESS/${TRACE#"$VS"/}"
cat > "$X/.prelude" <<PRELUDE || die "prelude"
source $X/.snap >/dev/null 2>&1
setopt NO_EXTENDED_GLOB NO_BARE_GLOB_QUAL
[ "$NOMATCHOPT" = 1 ] && setopt nonomatch
PATH="$BIN"
FAKE_EPOCH="$FAKE_EPOCH"
function date { if [ -n "\$FAKE_EPOCH" ] && [[ " \$* " != *" -d "* && " \$* " != *" --date"* && " \$* " != *" -r "* ]]; then command date -d "@\$FAKE_EPOCH" "\$@"; else command date "\$@"; fi }
rm() {
  local a f=0 rc=0 p
  for a in "\$@"; do
    case "\$a" in
      -f|-rf|-fr|-r|-R|-fv|-v) [[ "\$a" == *f* ]] && f=1 ;;
      -*) ;;
      *)
        if [ -e "\$a" ] || [ -L "\$a" ]; then
          p=\$(realpath -m -- "\$a")
          case "\$p" in
            "$OLD"/*|"$SESS"/*) mkdir -p "$SESS/.replay-rm" && mv -f -- "\$a" "$SESS/.replay-rm/\$\$-\$RANDOM-\${a:t}" || rc=1 ;;
            *) print -u2 "replay rm: refused \$a"; rc=1 ;;
          esac
        elif [ \$f = 0 ]; then print -u2 "rm: cannot remove '\$a': No such file or directory"; rc=1
        fi ;;
    esac
  done
  return \$rc
}
PRELUDE
if [ -n "$TRIN" ]; then
  printf 'TRACEF=%q\n' "$TRIN" >> "$X/.prelude"
  cat >> "$X/.prelude" <<'TRACE'
if [ -n "$TRACEF" ]; then
  for __t in ls md5sum sha256sum sha1sum stat wc du cmp od xxd realpath readlink cat head tail awk; do
    eval "function $__t { command $__t \"\$@\"; local r=\$?; [ \$r -ne 0 ] && print -r -- \"RFAIL \$r $__t \$*\" >> \"\$TRACEF\"; return \$r }"
  done
  for __t in sed cp mv tee mkdir touch chmod ln install; do
    eval "function $__t { print -r -- \"WOP $__t \$*\" >> \"\$TRACEF\"; command $__t \"\$@\" }"
  done
  functions -c grep __shim_grep 2>/dev/null || function __shim_grep { command grep "$@" }
  function grep { __shim_grep "$@"; local r=$?; [ $r -gt 1 ] && print -r -- "RFAIL $r grep $*" >> "$TRACEF"; return $r }
  unset __t
  TRAPDEBUG() { [[ "$ZSH_DEBUG_CMD" == *'>'* && "$ZSH_DEBUG_CMD" != *TRACEF* ]] && print -r -- "CMD ${${ZSH_DEBUG_CMD//$'\n'/ ⏎ }[1,300]}" >> "$TRACEF" }
fi
TRACE
fi
printf '%s\n' "eval \"\$(<\"$X/.skel\")\" < /dev/null" >> "$X/.prelude"
mount -t tmpfs none /tmp || die "tmpfs /tmp"
mkdir -p "$SESS" || die "mkdir session dir"
mount --bind "$VS" "$SESS" || die "bind vscratch"
while read -r m; do
  case "$m" in
    /proc|/proc/*|/sys|/sys/*|/dev|/dev/pts|/dev/mqueue|/tmp|"$X"|"$OLD"|"$SESS"|/media/rack-raid1|/media/rack-raid1/*) continue ;;
  esac
  mount -o remount,bind,ro "$m" 2>/dev/null || true
done < <(findmnt -rn -o TARGET | sed 's/\\x20/ /g')
# check: a write outside the two views must fail
( echo probe > $HOME/.sandbox-probe ) 2>/dev/null && die "home is writable"
( echo probe > /media/1TB-NVMe/.sandbox-probe ) 2>/dev/null && die "nvme is writable"
cd $HOME || die "cd home"
exec env -i HOME=$HOME USER=lasimeri LANG=en_US.UTF-8 TERM=dumb CLAUDE_CODE_EXECPATH=/opt/claude-code/bin/claude \
  PATH="$BIN" /usr/bin/zsh -f "$X/.prelude"

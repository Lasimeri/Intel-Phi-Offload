# wlines.awk: print the lines of a shell command that may write a file,
# skipping heredoc bodies. Usage: awk -f wlines.awk cmd/NNNNN.sh ...
FNR==1 { inh=0; tag="" }
{
  if (inh) { if ($0 == tag || $0 ~ ("^\t*" tag "$")) inh=0; next }
  line=$0
  if (match(line, /<<-?[ ]*['"]?[A-Za-z_][A-Za-z_0-9]*['"]?/)) {
    t=substr(line, RSTART, RLENGTH); sub(/^<<-?[ ]*/, "", t); gsub(/['"]/, "", t); tag=t; inh=1
  }
  w = 0
  s = line; gsub(/[0-9]?>[ ]*\/dev\/null|[0-9]>&[0-9]|&>[ ]*\/dev\/null|>[ ]*\/dev\/stderr|2>[ ]*[^ ;|&]+/, "", s)
  if (s ~ /(^|[^<=-])>>?[ ]*[^ &=)]/) w=1
  if (line ~ /sed -i|sed -E -i|sed -i -E|perl -[a-z0-9]*i|\bcp |\bmv |\btee |\binstall |git apply|\bpatch |\bln |\btouch |unzip|\bmkdir |\bjar |\bcurl |\bwget |\btar /) w=1
  if (inh) w=1
  if (w) printf "%s:%d: %s\n", FILENAME, FNR, substr(line,1,400)
}

/^jdk\.CPUTimeSample/ { n = 0; thread = ""; ts = ""; next }
/startTime/ { ts = $3 }
/eventThread|sampledThread/ { thread = $0; sub(/^[^"]*"/, "", thread); sub(/".*/, "", thread) }
/line:/ { f = $1; sub(/\(.*/, "", f); sub(/^net\.minecraft\.(world\.level\.|server\.level\.)?/, "", f); fr[++n] = f; next }
/^}/ {
    if (thread ~ /^phioffload-card/) { k = thread ": " fr[1] " < " fr[2] " < " fr[3] " < " fr[4]; a[k]++; if (first == "") first = ts; last = ts }
    hit = 0
    for (i = 1; i <= n; i++) if (fr[i] ~ /levelgen|NoiseBasedChunkGenerator|ChunkStatusTasks|worldgen/) { if (!hit) { g[fr[i]]++; hit = 1 } outer = fr[i] }
    if (hit) { o[outer]++; if (gfirst == "") gfirst = ts; glast = ts; gn++ }
}
END {
    print "-- phioffload-card threads, first sample " first ", last " last
    for (k in a) printf "%6d %s\n", a[k], substr(k, 1, 330) | "sort -rn | head -8"
    close("sort -rn | head -8")
    print "-- stacks touching world generation classes: " gn ", first " gfirst ", last " glast "; innermost such frame"
    for (k in g) printf "%6d %s\n", g[k], substr(k, 1, 150) | "sort -rn | head -12"
    close("sort -rn | head -12")
    print "-- outermost such frame"
    for (k in o) printf "%6d %s\n", o[k], substr(k, 1, 150) | "sort -rn | head -8"
}

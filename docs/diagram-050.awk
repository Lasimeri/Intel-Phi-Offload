# diagram-050.awk: draws stacked boxes of one width joined by one vertical connector, from a spec on
# stdin: "D title" / "S title" opens a double or single box, "L text" adds a line, "C label" is the
# connector to the next box (its label to the left of the line), "E" closes a box. Refuses a line,
# a title or a label that does not fit; every output line is W characters, which the caller checks.
BEGIN { W = 96; K = 91 }
function rep(s, n,   o) { o = ""; while (n-- > 0) o = o s; return o }
function refuse(why) { print "REFUSED: " why > "/dev/stderr"; bad = 1; exit 1 }
function border(l, h, r, j, title,   t, o) {
    t = title == "" ? "" : h " " title " "
    if (length(t) + 1 >= K - 1) refuse("title reaches the connector: " title)
    o = l t rep(h, W - 2 - length(t)) r
    return j == "" ? o : substr(o, 1, K - 1) j substr(o, K + 1)
}
/^[DS] / { dbl = ($1 == "D"); title = substr($0, 3); h = dbl ? "═" : "─"; v = dbl ? "║" : "│"
    print border(dbl ? "╔" : "┌", h, dbl ? "╗" : "┐", joined ? (dbl ? "╤" : "┬") : "", title); joined = 0; next }
/^L / { t = substr($0, 3); if (length(t) > W - 4) refuse("line too long: " t)
    print v " " t rep(" ", W - 4 - length(t)) " " v; next }
/^E$/ { pending = 1; hh = h; d = dbl; next }
/^C / { print border(d ? "╚" : "└", hh, d ? "╝" : "┘", d ? "╧" : "┴", ""); pending = 0
    t = substr($0, 3); if (length(t) > K - 3) refuse("label too long: " t)
    print rep(" ", K - 2 - length(t)) t " │" rep(" ", W - K)
    print rep(" ", K - 1) "▼" rep(" ", W - K); joined = 1; next }
END { if (!bad && pending) print border(d ? "╚" : "└", hh, d ? "╝" : "┘", "", "") }

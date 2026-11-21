# Generates the design diagram of docs/fronts/flatten.md with every line the same width (W columns, UTF-8 characters counted).
function rep(c, n,   s, i) { s = ""; for (i = 0; i < n; i++) s = s c; return s }
function pad(s, n) { if (length(s) > n) { print "TOO LONG: " s > "/dev/stderr"; bad = 1 } return sprintf("%-" n "s", s) }
function top(t,   l) { l = W - 2 - length(t) - 2; return "╔" rep("═", int(l / 2)) " " t " " rep("═", l - int(l / 2)) "╗" }
function bot(col,   s) { s = "╚" rep("═", W - 2) "╝"; if (col) s = substr(s, 1, col - 1) "╤" substr(s, col + 1); return s }
function row(s) { return "║ " pad(s, W - 4) " ║" }
function ibox_top() { return row("┌" rep("─", W - 6) "┐") }
function ibox(t) { return row("│ " pad(t, W - 8) " │") }
function ibox_bot(col,   s) { s = "└" rep("─", W - 6) "┘"; if (col) s = substr(s, 1, col - 3) "┬" substr(s, col - 1); return row(s) }
function free(s) { return pad(s, W) }
BEGIN {
    W = 96
    print top("host: game JVM, plain Java (mod/.../dp/flatten; gate: out/harness/flatten/Gate)")
    print row("RandomState.getSampler(finalDensity): 221 sampler objects, depth 43, 10 reached twice")
    print row("   │ reflection over record components and spline coordinates (SamplerTree)")
    print row("   ▼")
    print ibox_top()
    print ibox("Flattener.flatten(root, fold): a node is (sampler object, domain), inputs first")
    print ibox("232 nodes, 7 domains (16x384x16, 5x49x5 corners, y slices), 5 host registers (fold: 0)")
    print ibox_bot(40)
    print bot(40)
    print free(rep(" ", 39) "│ block: head, 232 nodes, 7 domains, params: 46,656 B")
    print free(rep(" ", 39) "▼")
    print top("card side: src/card/dp/flatten.c (integer code, 0 x87, 0 libc calls)")
    print row("dp_program_check(blk, len): every offset, index, domain, params proven first;")
    print row("   38,867 corrupted blocks, one field each: 38,867 rejected")
    print row("   ▼")
    print row("dp_run(blk, vol, kernels[69], arena, host_regs)")
    print row("   plan: free after last use, aliases (CACHE, BLEND, CONTEXT), in-place reuse")
    print row("   overworld finalDensity: peak 12 live registers, 591,056 floats, 113 of 205 in place")
    print row("   run: one kernel per node, in program order, over the node's domain volume")
    print ibox_top()
    print ibox("kernels (other fronts): noise, arith, spline, ...   dp_kernel(vol, params, in, out)")
    print ibox_bot(0)
    print bot(0)
    exit bad
}

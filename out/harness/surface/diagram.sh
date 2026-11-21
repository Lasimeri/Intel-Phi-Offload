#!/bin/bash
# diagram.sh: prints the design diagram of docs/fronts/surface.md; every line is padded to one width by awk (UTF-8 aware)
export LC_ALL=en_US.utf8
awk -v W=100 '
function rep(c, n,   s, i) { s = ""; for (i = 0; i < n; i++) s = s c; return s }
function outer_top(t) { if (length(t) > W - 6) print "TITLE TOO LONG: " t > "/dev/stderr"; printf "╔═ %s %s╗\n", t, rep("═", W - 5 - length(t)) }
function outer_bot() { printf "╚%s╝\n", rep("═", W - 2) }
function line(t) { if (length(t) > W - 4) print "LINE TOO LONG: " t > "/dev/stderr"; printf "║ %-" (W - 4) "s ║\n", t }
function ibox_top(t,   s) { s = "┌─ " t " "; line(s rep("─", W - 4 - length(s) - 1) "┐") }
function ibox_row(t) { if (length(t) > W - 8) print "ROW TOO LONG: " t > "/dev/stderr"; line(sprintf("│ %-" (W - 8) "s │", t)) }
function ibox_bot() { line("└" rep("─", W - 6) "┘") }
function arrow(t) { printf "%-" W "s\n", "        │"; printf "%-" W "s\n", "        ▼ " t }
BEGIN {
  outer_top("HOST: JVM, the mod (Ryzen 7 5800X), per chunk after doFill, before buildSurface")
  ibox_top("SurfaceTables.chunk(): game objects -> CHUNK block (mean 704,722 B; PARAMS 56,960 B once)")
  ibox_row("biome grid 6 x 98 x 6 u8 = 3,528 B from stored chunk biomes             5.2 ms (harness)")
  ibox_row("per column int32: depth, minSurface, 2 secondary terms, band offset       1.1 to 1.3 ms")
  ibox_row("2D noise bits 34 x 256 B; 3D bits 9 x 98,304 B in 20 of 260 chunks        0 to 2.9 ms mean")
  ibox_row("vein thresholds 2 x 2 x 256 x 128 x 4 B = 524,288 B (density volumes)     2.4 to 3.1 ms")
  ibox_row("game heightmap int32[256], extension noise floats, melt flags")
  ibox_bot()
  ibox_top("stays on the host for good")
  ibox_row("eroded badlands and frozen ocean columns: host_eroded, host_frozen (ceil, floor)")
  ibox_row("post-processing marks of placed fluids; section counters; OCEAN_FLOOR_WG (kind 50 front)")
  ibox_bot()
  outer_bot()
  arrow("PARAMS once; per chunk CHUNK + blocks u16[98,304] = 196,608 B (link 0.76 to 1.2 GB/s)")
  outer_top("CARD: Xeon Phi 7120A, one chunk on one of 120 threads (card assembly: x87 0, vector 15)")
  ibox_top("dp_surface_check -> dp_surface_run: 256 columns, x outer, z inner, top-down")
  ibox_row("heightmap mirror -> gradient x,z -> stone depth above and below, water height")
  ibox_row("rule tree 469 nodes, 15.5 visited a block; 83.4% of blocks end at bedrock, veins, deepslate")
  ibox_row("zoom_biome: BiomeManager.getBiome on 8 float64 lanes (v8d + - * , argmin on bit patterns)")
  ibox_row("Xoroshiro128++ at(x,y,z): scalar 64-bit integers (bedrock, deepslate, ore veins)")
  ibox_bot()
  outer_bot()
  arrow("reply: blocks u16 rewritten in place, heightmap int32[256], code 0 or DPS_E_*")
  outer_top("GATE (host only): the real game stage on the same chunk, block for block")
  line("doFill + private buildSurface by reflection: 25,559,040 blocks compared, 0 different")
  outer_bot()
}'

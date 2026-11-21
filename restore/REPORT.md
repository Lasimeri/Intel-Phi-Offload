# Restore report: Intel Phi Offload 0.6.x, rebuilt 2026-11-21

The working tree of this project was lost after 2026-11-15. Only commit `4686700` (mod 0.5.2) had
been pushed. Everything in the tree beyond that commit was rebuilt from the recorded transcripts of
the 15 sessions that wrote it (the coordinator and 14 worker agents, 2026-11-15 05:54:37Z to
16:00:00Z). This file is the restore's own report; the tools are in `tools/`, the per-file record in
`MANIFEST.tsv`.

## What was restored

- Files: 202 in git's view against `4686700`: 13 modified (12 by the recording, `.gitignore` by the
  restore) and 189 new. The ignored `out/harness/classpath.txt` was rebuilt by its recorded recipe
  (55 paths).
- The wrapper clone `wrapper/` (ignored): Intel-Phi-AVX-512-C `e56d8a5` plus
  `patches/wrapper-kind48.patch`, then the restored `src/card/patch-wrapper-kind49.sh`. The
  regenerated `patches/wrapper-kinds-48-49.patch` is 227 lines (recorded: 227) and byte-identical to
  the replayed one.

## Method

1. `tools/extract.sh` (jq) joins every tool call of the 15 transcripts in the window with its result:
   1,429 calls.
2. `tools/replay.sh` applies them in time order to a clone of `4686700`:
   - Write: 50 project files. Edit: 33 events, every one matching exactly once.
   - Bash: `tools/shfilter.c` parses each command without running it and keeps only `cd`,
     assignments, control flow and file and text tools; everything else becomes `:`. 682 skeletons
     ran in `tools/sandbox.sh`: a private namespace where only the replay trees are writable, no
     network, zsh with the recorded shell snapshot. Inside it `date` answers with the event's time
     and `rm` moves files aside. 588 commands had no write step and were not run; 3 waits were
     skipped; 372 events changed a project file.
   - Checkpoints: 58 applied (Edit and Write original contents, Reads, 21 file-history backups); 49
     equal; the other 9 are javap dumps, one scratch file and the INDEX line total; 0 project files
     differ.
3. 21 hand overrides are recorded in `overrides/`, each tied to a divergence below.
4. Generators ran at the recorded moment: `docs/mkindex.sh`, the aquifer layout generator, the
   wrapper diff.
5. The replay converged after 9 full runs.

## Divergences found and how each was resolved

- zsh glob aborts: unmatched globs stay literal, except the 7 events whose recorded result shows
  the abort.
- `docs/fronts/surface.md` was 346 lines, not 374: its diagram came from a dropped
  `bash diagram.sh`. Overrides 758 to 762 keep it; the file now matches the recorded Read.
- `libdp.so` differed in four `dp_blocks_*` functions: `blocks.c` had been edited through scratch
  scripts run with bash. Overrides 861, 863 and 869 keep those runs; `libdp.so` is now identical.
- `docs/INDEX.md` source sections 146/188 instead of 147/189: dropping `source env.sh` broke
  `cd "$R"`, losing `out/harness/flatten/Probe.java` and later edits. Sourcing the harness `env.sh`
  files is now kept.
- `docs/fronts/cardterrain.md` missing: an `md5sum` of an absent binary cut an `&&` chain.
  Override 1234 drops that `md5sum`.
- `G.new` and `replay.h.new` left behind: the recorded `rm` is now emulated as a move.
- Log names built from `date`: answered with the recorded time; events 524 and 665 needed explicit
  times. Names built from `ls logs/gate`: empty stand-ins for every recorded log name, created at the
  name's time (not part of the tree).

## Proven identical

- Oracle 1, the mod: natives built by the restored `out/harness/modglue/build-native.sh`, `libpvc.so`
  by the README's gcc line, then `./gradlew build --offline`: `phioffload-0.6.1.jar` 293,764 B,
  sha256 a5720daadfbdf105edbbbf2e1fc4e0f0f2bf8690f825097bd365df19364ba1a1, byte-identical to the jar
  installed on 2026-11-15 (79 of 79 entries, 74 classes; `libdp.so` 169,352 B and `libpvc.so`
  16,632 B identical). Rechecked by the coordinator with `cmp`.
- Oracle 2: the 6 probe sources `src/card/dp/probe/*` equal Intel-Phi-LLVM `81471a8` `tests/s6/`,
  byte for byte.
- Census files regenerated with the restored Java generators: `docs/fronts/flatten-census.txt`
  176,809 B (34 classes, 953 nodes) and `docs/fronts/surface-census.txt` 64,492 B, as recorded.
- Compile checks: 34 of 34 host builds and 11 Java compile sets with zero diagnostics; 37 shell
  scripts pass `bash -n`.

`MANIFEST.tsv` classes (203 rows): oracle-identical 59, checkpoint-verified 10, gate-passed 44,
compiled 40, regenerated 4, restored-log 13, unverified 33. The unverified are 14 front documents,
16 scripts no gate ran, `docs/diagram.awk`, `lastlog`, `.gitignore` and the derived
`out/llvm/X86InstrKNCGeneric.td.0018`. For C files, "oracle-identical" proves the compiled code, not
the comments.

## Host gates on the restored tree (no card), all PASS with the recorded counts

Logs in `gate-logs/`.

| Gate | Result |
| --- | --- |
| spline | divtest 2,000,000,000 / 0; splinegate 16,384,000 / 0, control 1,379 of 1,379 |
| blocks | positions 173,953,024 / 0, counters 169,876 / 0, heightmaps 5,016 / 0, palettes 42,469 / 0, post-processing 42,469 / 0; ASan 600 chunks / 0 |
| aquifer, seed 424242 | 114,032,640 blocks / 0 |
| arith | 355,166,288 lanes / 0, controls 93 of 93 |
| interp | 4,437,493 / 419,093 / 577,759 / 1,900,335 / 1,135,175 / 17,111, all 0 different |
| flatten | 171,857,760 floats / 0; the C gate rejects 28,951 of 28,951 corrupted blocks |
| link, seed 31337 | 160,454,496 floats / 0 |
| terrain, seed 31337 | 614,727,680 positions / 0 |
| cardterrain | dump 39,418,432 B; proof 12,442,240 bytes / 0, controls 3 of 3 |
| gate6 soft | 0 floats differing; density check 26,132,480 floats / 0 |
| gate5 soft | 0 floats differing; offload check 37,448,920 floats / 0 |

Rerun by the coordinator with seed 777: link 160,454,496 floats / 0 (112 programs); terrain 3,440
chunks, 591,134,720 positions / 0.

## Path step

The only change to restored content: in 17 harness scripts the old project root line now points at
the new location. The byte-faithful originals are kept in the ignored `attic/pre-rewrite/`;
`tools/path-rewrite.sh --undo` puts them back. Files (under `out/harness/`): aquifer/run-gate.sh,
arith/run-gate.sh, flatten/{census,env,gate}.sh, interp/{card,gate,gate-asan}.sh,
link/{build-so,card,env,gate}.sh, replay/sensitivity.sh, surface/{env,genlayout}.sh,
terrain/{bench,run-gate}.sh.

## Not proven or not restored

- `docs/INDEX.md`: 5,319 lines against 5,770 recorded. The 189 source sections and the first 225
  lines match; the 451 missing lines are file-table rows for untracked derived files this restore
  does not hold.
- `out/llvm/X86ISelLowering.cpp.0018`: not restorable (copied from an LLVM build tree that no longer
  exists). `out/llvm/X86InstrKNCGeneric.td.0018`: derived from the 0018 patch, unverified.
- `out/harness/interp/card-proof.txt`: not restorable; only its first 6 lines were ever printed.
- javap dumps of game classes: excluded (game code), ignored.
- Logs: 173 not restorable, each listed in `logs-not-restorable.tsv` with its creating event and the
  known key lines; 13 restored whole (`logs-restored/`).
- Card worker: built with another install of the same compiler (`phiclang`) it gives 380,144 B, md5
  f3867d96..., against the deployed 376,048 B, md5 f8f90014...; 0 x87 instructions, but vector
  instruction counts differ in 7 objects while the same sources give an identical host `libdp.so`,
  so the compiler differs. Not verified on the card.
- `src/host/dpjobs.c`: its only recorded build line predates the terrain job and no longer links;
  it builds cleanly with the terrain sources added. That was the original state.

# restore/: how the 0.6.x tree was rebuilt from the recorded sessions

The working tree of Intel Phi Offload as it stood at the end of 2026-11-15 (mod 0.6.1) was never
committed and was lost. It was rebuilt here, on a clone of commit 4686700 (0.5.2), by replaying
every recorded file change of the coordinator session 03028c86 and its 14 agents between
2026-11-15T05:54:37Z and 16:00:00Z. Results: `REPORT.md`; one row a file: `MANIFEST.tsv`;
the change as one binary-safe patch: `delta-vs-4686700.patch`.

## Tools (`tools/`)

| File | What it does |
| --- | --- |
| `extract.sh` | jq: every tool call of the 15 transcripts in the window, joined with its result and the transcript's structured result (Edit/Write `originalFile`, Read `file`), time-ordered into `stream/events.jsonl` |
| `shfilter.c` | parses a recorded shell command (never runs it) and keeps only cd, assignments, control flow and whitelisted file and text tools; every other simple command becomes `:` (or `false` with `-f N`); prints a report a command. `tcc -Wall -Werror` |
| `sandbox.sh` | runs one skeleton in its own user, mount and network namespace: the recorded root is the virtual tree, the session scratch dir is the virtual scratch, every other mount is read-only; zsh with the shell snapshot, as the tool shell ran it; `date` answers with the event's time; `rm` moves files aside; a trace of failed reads and write steps |
| `replay.sh` | the event-sourced replay: Write, Edit (`strrepl.c`, exact, unique), Bash (shfilter + sandbox), checkpoints (Edit/Write `originalFile`, full and partial Reads, Claude file-history backups), log stand-ins, per-event overrides (`overrides/`) |
| `strrepl.c` | one Edit event, exactly as the Edit tool applies it |
| `mkbin.sh` | the sandbox PATH: links to the whitelisted tools only |
| `logspec.tsv`, `logrestore.sh` | the logs whose whole text a recorded result shows, and their extraction |
| `assemble.sh` | puts the replayed state into the restore root (plus regenerated and derived files) |
| `oldroot-run.sh` | runs a command with the recorded root bound to a given tree (used to regenerate the census files before the path step) |
| `path-rewrite.sh` | the one content change: the recorded root becomes this root in 17 harness scripts (`--undo` restores the byte-faithful originals from `attic/pre-rewrite/`) |
| `compile-check.sh` | compiles every host C source with its recorded flags, zero diagnostics required |
| `manifest.sh`, `manifest-notes.tsv` | `MANIFEST.tsv` |

## Re-running

```
bash tools/extract.sh          # stream/events.jsonl from the transcripts
bash tools/replay.sh           # vtree/ and vscratch/ from the clone at 4686700 (about 1 minute)
bash tools/logrestore.sh       # logs-restored/
bash tools/assemble.sh         # into the restore root
bash tools/manifest.sh         # MANIFEST.tsv
```

`overrides/` holds every hand decision of the replay (each one is explained in `REPORT.md`).
Working state that must never be committed (it holds transcript text and copies) is ignored:
`stream/`, `ops/`, `vtree/`, `vscratch/`, `build/`, `oracle/`, `attic/`, `bin/`.

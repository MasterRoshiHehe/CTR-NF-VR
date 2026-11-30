# CTR NF VR: log, marks and crash recorder

Code: `src/runtime_vr_log.c` (`runtime_vr_log.h`). Started first thing in `main` (`src/probe.c`).

## Files (in `vr\logs\` beside the port, i.e. the folder above `bin\`; `VR_LOG_DIR` moves it)

| File | What |
|---|---|
| `vr.log` | `[hh:mm:ss.mmm] [tag] text`, local time, flushed per line. Previous sessions: `vr_prev.log`, `vr_prev2.log`. Every line is also in `last_run_<user>.log` as `VR: ...`. |
| `crash.txt` | At start: a sentinel line (`session started; no exception recorded yet`). After a fatal exception: code, place as module+offset (or guest offset), registers, memory around pointers, code addresses on the stack, how long ago each VR hook last ran, last decisions. A game that died while the file still holds the sentinel was killed without an exception. |
| `crash_prev.txt` | The previous recorded crash (moved at the next start, as players relaunch before reporting). |
| `mark_log_context.txt` | Written by `tools/vr/mark_context.py`: each mark with the 7 s before and 3 s after. Read this first. |

Windows itself also keeps a full dump per crash in `%LOCALAPPDATA%\CrashDumps\sacredfire.exe.<pid>.dmp`.

## Writing log lines

- `runtime_vr_log("Camera: ...")`: the tag is the text before the first `": "`, lowercased (`camera`).
  `runtime_vr_logt("tag", ...)` names it.
- Write sentences about the player's world and the decision with its reason, including "no", with the numbers.
- `runtime_vr_why(...)`: a decision; the last five go with every mark and crash report.
- Log state transitions, not states; periodic summaries every 10-30 s; rate-limit repeating lines.
- `runtime_vr_activity(VR_ACT_...)`: each VR hook stamps its slot, so a crash report says whether VR code ran just before.

## Marks

F8 (no modifiers) for now; a controller click once VR input exists. A beep confirms. The log line:
`Mark N: by F8 | local YYYY-MM-DD HH:MM:SS | m:ss into the session | <game state> | why: <last decisions>`.
The game state follows the game's own `LOADING LEVEL` lines (`loading t111_crash_cove`, then `in t111_crash_cove`).

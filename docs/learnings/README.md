# docs/learnings

Hints that working sessions wrote down about how the phone, iOS, the port and the tools behave, one file per topic.
They are **not** verified documentation: each entry says what was seen, on which image, the evidence (a command
or log) and how sure the author was (`observed`, `inferred`, `guess`). Use them to save time, check them before
relying on them, and add `confirmed` or `CONTRADICTED` under an entry instead of editing it.

- Read: `pa learnings` (compact topic index with highlights, mirrored in `docs/learnings/INDEX.md`), `pa learnings TOPIC`, or `pa learnings --grep RE`. Target only the relevant topic — do not read every file.
- Write: `pa learn TOPIC "what you found" --evidence "command or log path" [--status inferred|guess]`;
  `pa learn TOPIC --confirm N`, `pa learn TOPIC --contradict N "why"`. Each change is its own commit on main.
- Worth writing: anything you had to find out that the next session would otherwise rediscover (tool quirks, device
  behaviour, a log line that means something, a dead end). Not: task progress (that is `pa checkpoint`).
- Confirmed entries get folded into the real docs from time to time; contradicted ones get removed.

# tasks/

The one place that says what is being worked on, what is done and what is next. One file per work item:
`tasks/<ID>.md`. Nothing else tracks status (the old `agent/briefs/`, `results/`, `STATUS-*`, `claude-docs` and
`KNOWN-GOOD.txt` are retired; their content moved here on 2026-11-30).

- `INDEX.md`: every task in one table, grouped by state. Generated on every state change; do not edit it.
- `pa tasks` (`--all` to include done ones): the live view, with last activity, uncommitted files and `STALE`.

## A task file

1. Header table: `State` (`todo`, `doing`, `blocked` = waiting for the owner, `paused`, `done`), `Owner` (the session
   working on it, `TASK/agent`), `Branch` (`task/<ID>`, worktree `~/wt/<ID>`), priority, value/complexity, phone use,
   owner needed, dependencies, related tasks, kernel changes.
2. The brief: problem, goal, steps, "done when", "stop and report if".
3. `## Result log`: dated lines, newest last, appended by `pa checkpoint`. Longer reports go under it as
   `### Report` sections.

## Working a task

- New task: `pa newtask ID "title"` (template, state `todo`), then fill in the brief. IDs: area + number
  (`TEL-12`, `PWR-07`); see INDEX.md for the next free number in an area.
- Take it: `git -C ~/ios-redfin worktree add ~/wt/<ID> -b task/<ID> main`, then
  `pa checkpoint <ID> "starting: plan" --state doing` (sets you as owner).
- Kernel changes are commits in `xnu/src` on `task/<ID>`. No patch numbers or number ranges any more.
- Checkpoint at every milestone (`pa checkpoint <ID> "what is done, what is next"`) and commit work in progress on
  the branch: a session can stop at any moment, and the next one continues from the log.
- Waiting on the owner (test call, tag, unplugged run): finish everything else, then
  `pa checkpoint <ID> "OWNER ACTION: exactly what to do, how long, what to watch" --state blocked`.
- Finish: the last checkpoint is the result. It says what changed (branch, commits, `kern.sweet_*` switches and
  defaults, phone files), how it was verified (commands and the numbers they gave), what is left on the phone (temp
  overrides, files, or "none") and what is still open. Then `--state done`; the branch merges into main after its check.

## Old briefs (migrated 2026-11-30)

The briefs written on 2026-11-26 were moved here unchanged except for the header. Some of their text is out of date:
"Gemini owns CPU/GPU/Metal" and `NEEDS GEMINI` (there are no domain owners any more: ownership is per task),
`pa lock` (now `pa start`/`pa end`), reserved patch ranges (gone), "boot images RAM-only" (the boot slot may be
flashed with the owner's approval), and `claude/*.md` doc references (claude.ai Project docs, moving to `docs/`).
AGENTS.md wins where they disagree.

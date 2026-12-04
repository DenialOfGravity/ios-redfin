# Learnings: tooling

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn tooling --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
state ops are 'python3 tools/agent/state.py apply|diff ...' (there is NO ~/bin/state wrapper). 'pa build xnu <ref>' fetches <ref> from the LOCAL repo (REPO_URL defaults to $HOME/ios-redfin), so a COMMITTED local task branch (e.g. task/STR-03) builds directly without pushing; for an unpushed commit use ref 'NAME.bundle/BRANCH' (a git bundle under PF). 'pa build xnu' alone defaults to branch redfin-qol.
Evidence: 2026-12-04: ~/bin/state 'No such file or directory'; build.sh env.sh REPO_URL=$HOME/ios-redfin; built task/STR-03 + task/STR-07 directly

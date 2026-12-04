# Learnings: tooling

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa learn tooling --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
state ops are 'python3 tools/agent/state.py apply|diff ...' (there is NO ~/bin/state wrapper). 'pa build xnu <ref>' fetches <ref> from the LOCAL repo (REPO_URL defaults to $HOME/ios-redfin), so a COMMITTED local task branch (e.g. task/STR-03) builds directly without pushing; for an unpushed commit use ref 'NAME.bundle/BRANCH' (a git bundle under PF). 'pa build xnu' alone defaults to branch redfin-qol.
Evidence: 2026-12-04: ~/bin/state 'No such file or directory'; build.sh env.sh REPO_URL=$HOME/ios-redfin; built task/STR-03 + task/STR-07 directly

### L2 · 2026-12-04 10:45 · STR-07/claude · rstr07b (046A6151) · observed
state apply will NOT overwrite a path that was previously placed by 'pa put' - it treats it as unmanaged ('unexpected (not in the manifest)', 'manifest None, by pa ...') even when the path IS now in the manifest, and lists it MANUAL instead of installing. Re-'pa put' the new bytes to force it. Also: editing a shared PF staged file (state/files/<task>/X) during one task makes ANOTHER task branch's manifest sha for X stale -> that branch's state apply would try to revert X; sync the sha. 'pa get LOCAL REMOTE' requires LOCAL to be inside PF (the project folder).
Evidence: STR-07 2026-12-04: manifest had /var/local/lib/mishook.dylib but apply skipped it (old pa-put file); appleid-construct sha drift between task/STR-10 and task/STR-07; pa get to /tmp refused

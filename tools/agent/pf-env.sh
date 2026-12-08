#!/bin/sh
# Source optional local workspace config (~/.config/ios-redfin/env) without overriding env vars.
if [ -f "$HOME/.config/ios-redfin/env" ]; then
    while IFS='=' read -r _k _v; do
        case "$_k" in ''|'#'*) continue;; esac
        _v=${_v%\"}; _v=${_v#\"}; _v=${_v%\'}; _v=${_v#\'}
        eval "if [ -z \"\${${_k}:-}\" ]; then ${_k}=\$_v; export ${_k}; fi"
    done < "$HOME/.config/ios-redfin/env"
fi
PF=${PF:-${P:-$HOME/ios-redfin-data}}
P=${P:-$PF}
export PF P

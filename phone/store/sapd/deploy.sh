#!/bin/bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../../.." && pwd)/tools/agent/localbuild/env.sh"
export PATH="$LBIN:$PATH"

SRC_DIR="$(cd "$(dirname "$0")" && pwd)"
STAGE="${STAGE:-${PF:-$HOME/redfin-build}/builds/sapd}"
SSH_OPTS="${SSH_KEY:+-i "$SSH_KEY"} -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10"
PHONE="${PHONE:-root@192.168.7.2}"

mkdir -p "$STAGE"
ios-cc -dynamiclib -O2 -Wall -fobjc-arc -framework Foundation -framework Security -lz "$SRC_DIR/libmescal.m" -o "$STAGE/libmescal.dylib" 2>&1 | grep -v "stack_protector_ignore\|expanded from macro\|os/log.h\|os/trace_base.h" || true
codesign -f -s - "$STAGE/libmescal.dylib"

cat "$STAGE/libmescal.dylib" | ssh $SSH_OPTS "$PHONE" 'mkdir -p /var/local/sapd && cat > /var/local/sapd/libmescal.dylib.st-new && chmod 755 /var/local/sapd/libmescal.dylib.st-new && mv /var/local/sapd/libmescal.dylib.st-new /var/local/sapd/libmescal.dylib'

ssh $SSH_OPTS "$PHONE" '
# Clean temporary debug logs and one-shot probe flags
rm -f /var/mobile/sweet-mescal-buy.log \
      /var/local/scratch/sapd/probe_buy_variants \
      /var/local/scratch/sapd/*.log

# Respawn accountsd and appstored.real to pick up clean merged libmescal.dylib
for p in accountsd appstored.real; do
    PID=$(/var/local/bin/psx | grep " ${p}$" | while read pid rest; do echo $pid; done)
    if [ -n "$PID" ]; then kill -9 $PID 2>/dev/null || true; fi
done
sleep 1.5

echo "=== Installed user apps ==="
for d in /var/containers/Bundle/Application/*; do
    for a in "$d"/*.app; do
        [ -d "$a" ] && echo "  $(du -sh "$d" | cut -f1)  $a"
    done
done
echo "=== Running daemons ==="
/var/local/bin/psx | grep -E "sapd-ios|accountsd|appstored|AppStore|Discord" || true
' </dev/null

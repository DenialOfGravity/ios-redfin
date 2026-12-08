#!/bin/bash
set -euo pipefail
ASSETS="$HOME/redfin-build/work/sapd/out/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2"
STAGE="${STAGE:-${PF:-$HOME/redfin-build}/builds/sapd}"
SSH_OPTS="${SSH_KEY:+-i "$SSH_KEY"} -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=10"
PHONE="${PHONE:-root@192.168.7.2}"

put_file() {
    local src=$1 dst=$2 mode=$3
    cat "$src" | ssh $SSH_OPTS "$PHONE" "cat > '${dst}.st-new' && chmod ${mode} '${dst}.st-new' && mv '${dst}.st-new' '${dst}'"
}

echo "=== Prepare persistent /var/local/sapd on phone ==="
ssh $SSH_OPTS "$PHONE" 'mkdir -p /var/local/sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2 && chmod 755 /var/local/sapd /var/local/sapd/sapd-home /var/local/sapd/sapd-home/Library /var/local/sapd/sapd-home/Library/Caches /var/local/sapd/sapd-home/Library/Caches/ipatool /var/local/sapd/sapd-home/Library/Caches/ipatool/sap /var/local/sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2'

echo "=== Upload sapd-ios.real + libmescal.dylib (atomic .st-new -> mv) ==="
put_file "$STAGE/sapd-ios" "/var/local/sapd/sapd-ios.real" 755
put_file "$STAGE/libmescal.dylib" "/var/local/sapd/libmescal.dylib" 755

echo "=== Upload 4 verified Apple assets (37 MB over USB Ethernet) ==="
for f in CommerceCore CommerceKit CoreFP CoreFP.icxs; do
    echo "  uploading $f..."
    put_file "$ASSETS/$f" "/var/local/sapd/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2/$f" 644
done

echo "=== Check /var/local/lib ==="
ssh $SSH_OPTS "$PHONE" 'ls -ld /var/local/lib /var/local/lib/* 2>&1 || true'

echo "=== Launch sapd-ios on phone ==="
ssh $SSH_OPTS "$PHONE" '
/var/local/bin/psx -k sapd-ios 2>/dev/null || true
sleep 0.5
rm -f /var/local/scratch/sapd.log
SAPD_HOME=/var/local/sapd/sapd-home /var/local/sapd/sapd-ios serve >/var/local/scratch/sapd.log 2>&1 </dev/null &
sleep 3
/var/local/bin/psx | grep sapd-ios || true
cat /var/local/scratch/sapd.log
'

echo "=== Verify on-device /healthz, /readyz, and /sign via SSH port forward ==="
ssh $SSH_OPTS -f -N -L 18099:127.0.0.1:8099 "$PHONE"
FWD_PID=$(pgrep -n -f "18099:127.0.0.1:8099" || true)
trap 'kill $FWD_PID 2>/dev/null || true' EXIT
sleep 1
echo "healthz: $(curl -fsS http://127.0.0.1:18099/healthz)"
for i in $(seq 1 40); do
    if curl -fsS http://127.0.0.1:18099/readyz >/dev/null 2>&1; then
        echo "readyz: $(curl -fsS http://127.0.0.1:18099/readyz)"
        break
    fi
    sleep 1
done
SIGLEN=$(printf 'hello-pixel5-mescal!' | curl -fsS -X POST --data-binary @- http://127.0.0.1:18099/sign | wc -c)
echo "PIXEL 5 ON-DEVICE SIGN LENGTH: $SIGLEN bytes"
ssh $SSH_OPTS "$PHONE" 'cat /var/local/scratch/sapd.log'
test "$SIGLEN" -ge 400
echo "=== PIXEL 5 SAPD-IOS LIVE VERIFICATION PASSED ==="

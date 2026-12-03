#!/usr/bin/env bash
# WireGuard tunnel tests: the app's tunnel (lwIP + wireguard-lwip, built for
# the desktop) against wireguard-go, the reference WireGuard, with a mock
# peer-to-file server behind it. Needs Go, Node 20+, python3-cryptography.
#   tests/wg/run.sh
set -u
cd "$(dirname "$0")/../.."
OUT=build/host-test
T=$(mktemp -d)
TOKEN=p2f_testtoken
SRV_PORT=18765
WG_PORT=51999
PASS=0; FAIL=0
ok()  { echo "PASS  $1"; PASS=$((PASS+1)); }
bad() { echo "FAIL  $1"; FAIL=$((FAIL+1)); }

make -s -f tests/wg/Makefile >/dev/null || exit 1
(cd tests/wg/peer && go build -o "../../../$OUT/wgpeer" .) || exit 1

keypair() { python3 -I -c '
import base64
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey
from cryptography.hazmat.primitives import serialization as s
k = X25519PrivateKey.generate()
raw = lambda b: base64.b64encode(b).decode()
print(raw(k.private_bytes(s.Encoding.Raw, s.PrivateFormat.Raw, s.NoEncryption())),
      raw(k.public_key().public_bytes(s.Encoding.Raw, s.PublicFormat.Raw)))'; }
read -r C_PRIV C_PUB <<< "$(keypair)"
read -r S_PRIV S_PUB <<< "$(keypair)"
read -r PSK _ <<< "$(keypair)"
read -r _ WRONG_PUB <<< "$(keypair)"

mkdir -p "$T/root/dir"
head -c 20971520 /dev/urandom > "$T/root/big.bin"
head -c 1000     /dev/urandom > "$T/root/dir/a.bin"
echo hi > "$T/root/dir/b.txt"

node p2f-lib/tools/mock_server.mjs "$T/root" $SRV_PORT $TOKEN >/dev/null 2>&1 & SRV=$!
PEER=
start_peer() { "$OUT/wgpeer" -private "$S_PRIV" -peer "$C_PUB" -listen $WG_PORT \
                 -forward 127.0.0.1:$SRV_PORT "$@" > "$T/peer.log" 2>&1 & PEER=$!; sleep 0.5; }
stop_peer()  { if [ -n "$PEER" ]; then kill $PEER 2>/dev/null; wait $PEER 2>/dev/null; fi; PEER=; }
trap 'stop_peer; kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
sleep 0.5

conf() { # extra [Peer] lines on stdin
  cat > "$T/wg.conf" <<CONF
[Interface]
PrivateKey = $C_PRIV
Address = 10.66.0.2/32, fd00::2/128
DNS = 10.66.0.1

[Peer]
PublicKey = ${PEER_PUB:-$S_PUB}
Endpoint = 127.0.0.1:$WG_PORT
AllowedIPs = 10.66.0.0/24, ::/0
$(cat)
CONF
}
dl() { "$OUT/wg_download" "$T/wg.conf" "$@" > "$T/out.log" 2>&1; }

# 1. Big file through the tunnel, server by tunnel IP.
start_peer
conf < /dev/null
dl http://10.66.0.1:8000 $TOKEN big.bin "$T/o1" && cmp -s "$T/root/big.bin" "$T/o1/big.bin" \
  && ok "20 MB through the tunnel ($(grep -o 'in [0-9]* ms' "$T/out.log"))" || { bad "20 MB through the tunnel"; cat "$T/out.log"; }
grep -q "WireGuard up" "$T/out.log" && ok "status shows the tunnel up" || bad "status ($(head -1 "$T/out.log"))"

# 2. Server by name, resolved by the DNS inside the tunnel. A folder.
dl http://files.wg:8000 $TOKEN dir "$T/o2" && diff -r "$T/root/dir" "$T/o2/dir" >/dev/null \
  && ok "host name via tunnel DNS, folder" || { bad "tunnel DNS"; cat "$T/out.log"; }

# 3. An address outside AllowedIPs uses the normal network.
dl http://127.0.0.1:$SRV_PORT $TOKEN dir/b.txt "$T/o3" && cmp -s "$T/root/dir/b.txt" "$T/o3/b.txt" \
  && ok "address outside AllowedIPs goes direct" || { bad "outside AllowedIPs"; cat "$T/out.log"; }
stop_peer

# 4. Preshared key and PersistentKeepalive.
start_peer -psk "$PSK"
printf 'PresharedKey = %s\nPersistentKeepalive = 25\n' "$PSK" | conf
dl http://10.66.0.1:8000 $TOKEN dir/a.bin "$T/o4" && cmp -s "$T/root/dir/a.bin" "$T/o4/a.bin" \
  && ok "preshared key" || { bad "preshared key"; cat "$T/out.log"; }

# 5. The wrong peer key: no handshake, a clear error.
PEER_PUB=$WRONG_PUB conf < /dev/null
dl http://10.66.0.1:8000 $TOKEN dir/a.bin "$T/o5"
grep -q "no WireGuard handshake" "$T/out.log" && ok "wrong key -> no handshake error" || { bad "wrong key"; cat "$T/out.log"; }
stop_peer

# 6. Bad config files.
printf '[Interface]\nPrivateKey = x\n' > "$T/bad.conf"
"$OUT/wg_download" "$T/bad.conf" http://10.66.0.1:8000 $TOKEN x "$T/o6" 2>&1 | grep -q "no IPv4 Address" \
  && ok "bad config is reported" || bad "bad config"

echo "$PASS passed, $FAIL failed"
[ $FAIL -eq 0 ]

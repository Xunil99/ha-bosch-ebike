#!/usr/bin/env bash
# Host test of the bond sync between eBike bridges (esphome/components/*/bond_sync_*.h).
#
#   tests/esphome/run_bond_sync_test.sh
#
# Needs g++ (C++17), the OpenSSL development headers and, for the cross-check of
# the wire format, Python with the `cryptography` package (skipped without it).
# The PSA crypto calls of ESP-IDF's mbedTLS are replaced by an OpenSSL-backed
# stand-in (psa_shim/), so the wire format is the real one, the crypto library is
# not. Build files go to $BOND_SYNC_TEST_BUILD (default: tests/esphome/.build);
# extra compiler flags, e.g. -fsanitize=address,undefined, go in $BOND_SYNC_TEST_CXXFLAGS.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
comp="$here/../../esphome/components"
build="${BOND_SYNC_TEST_BUILD:-$here/.build}"
mkdir -p "$build"

# The single- and dual-bike components each carry their own copy of the sync
# headers (a component cannot include another one's files). They must stay the
# same apart from the namespace, the USE_ define and which kind the sync headers
# announce, or a fix lands in one component only.
for f in bond_sync_proto.h bond_sync_core.h bond_sync.h bond_sync.cpp; do
  kind_d='' kind_s=''
  if [ "$f" = bond_sync.h ]; then kind_d='s/= KIND_DUAL;/= KIND;/'; kind_s='s/= KIND_SINGLE;/= KIND;/'; fi
  diff <(sed "s/bosch_ebike_ldi_dual/X/g; s/BOSCH_EBIKE_LDI_DUAL_SYNC/Y/g; $kind_d" "$comp/bosch_ebike_ldi_dual/$f") \
       <(sed "s/bosch_ebike_ldi/X/g; s/BOSCH_EBIKE_LDI_SYNC/Y/g; $kind_s" "$comp/bosch_ebike_ldi/$f") >/dev/null \
    || { echo "FAIL: $f differs between bosch_ebike_ldi and bosch_ebike_ldi_dual"; exit 1; }
done
echo "component copies identical"

py_ok=0
if python3 -c 'import cryptography.hazmat.primitives.ciphers.aead' 2>/dev/null; then py_ok=1; fi

if [ "$py_ok" = 1 ]; then
  BUILD="$build" python3 - <<'PY'
import os, struct
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
# A datagram made by Python, to be opened by the C++ code; same fixture entries as in the test.
key = bytes(range(1, 33)); mac = bytes([0x24, 0x6f, 0x28, 0, 0, 2]); clock = 0x01020304; nonce = bytes(range(0xd0, 0xdc))
def rec(gen, origin, slot, a1, fill):
    peer = bytearray([fill] * 71); our = bytearray([fill ^ 0x5a] * 71); peer[0] = 0; peer[1:7] = bytes([a1] * 6); our[:7] = peer[:7]
    return struct.pack("<I", gen) + origin + b"\x00" + bytes(peer[:7]) + bytes([slot]) + bytes(peer) + bytes(our)
def tomb(gen, origin, a1):
    peer = bytearray([1] * 71); peer[0] = 0; peer[1:7] = bytes([a1] * 6)
    return struct.pack("<I", gen) + origin + b"\x01" + bytes(peer[:7])
A = bytes([0x24, 0x6f, 0x28, 0, 0, 1]); B = bytes([0x24, 0x6f, 0x28, 0, 0, 2]); C = bytes([0x24, 0x6f, 0x28, 0, 0, 3])
payload = bytes([3]) + rec(3, A, 0, 0x10, 0xa1) + rec(5, B, 1, 0x20, 0xb2) + tomb(4, C, 0x30)
# version 3, kind 2 = dual, flags 0; session, counter, token, echo as in the test
hdr = b"EBS1" + bytes([3, 2, 0]) + mac + struct.pack("<I", clock) + struct.pack("<Q", 0x1122334455667788) + struct.pack("<I", 0xa1b2c3d4) + struct.pack("<Q", 0x0102030405060708) + struct.pack("<Q", 0xf1f2f3f4f5f6f7f8) + nonce
open(os.environ["BUILD"] + "/fixture_py.bin", "wb").write(hdr + AESGCM(key).encrypt(nonce, payload, hdr))
PY
fi

g++ -std=c++17 -O1 -Wall -Wextra -Werror ${BOND_SYNC_TEST_CXXFLAGS:-} -I"$here/psa_shim" -I"$comp" -o "$build/bond_sync_test" "$here/bond_sync_test.cpp" -lcrypto
if [ "$py_ok" = 1 ]; then
  "$build/bond_sync_test" "$build/fixture_py.bin" "$build/cpp_packet.bin"
  BUILD="$build" python3 - <<'PY'
import os
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
key = bytes(range(1, 33)); d = open(os.environ["BUILD"] + "/cpp_packet.bin", "rb").read()
hdr, ct = d[:57], d[57:]
pt = AESGCM(key).decrypt(hdr[45:57], ct, hdr)   # raises if the C++ packet is not valid AES-GCM
assert pt[0] == 3 and len(pt) == 1 + 2 * 161 + 18 and hdr[:7] == b"EBS1\x03\x02\x00"
print("python decrypts the C++ packet: ok")
PY
else
  "$build/bond_sync_test"
  echo "(Python 'cryptography' not installed: cross-check of the wire format skipped)"
fi

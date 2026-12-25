#!/bin/sh
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
node="$root/components/sparkplug_node"
mkdir -p "$root/build"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -DPB_FIELD_32BIT=1 -DPB_VALIDATE_UTF8=1 \
    -I"$node" -I"$node/include" -I"$node/vendor/nanopb" -I"$node/vendor/eclipse_tahu" \
    "$root/tests/sparkplug_test.c" "$node/sparkplug_control.c" "$node/sparkplug_payloads.c" \
    "$node/sparkplug_node.c" "$node/sparkplug_decode.c" "$node/vendor/eclipse_tahu/sparkplug_b.pb.c" \
    "$node"/vendor/nanopb/pb_*.c -o "$root/build/sparkplug_test"
"$root/build/sparkplug_test"

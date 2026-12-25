#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
node="$root/components/sparkplug_node"
out="$root/build/tck"
mkdir -p "$out/freertos" "$out/driver" "$out/esp_adc"
# The adapter supplies these ESP-IDF interfaces in linux-types.h.
for header in esp_timer esp_event wifi_manager mqtt_client esp_system esp_check esp_attr esp_log \
    freertos/queue freertos/FreeRTOS freertos/task freertos/portmacro time_sync driver/gpio esp_adc/adc_oneshot; do
    touch "$out/$header.h"
done
"${CC:-cc}" -std=gnu11 -O2 -Wall -Werror -DPB_FIELD_32BIT=1 -DPB_VALIDATE_UTF8=1 \
    -I"$root/tests/tck" -I"$out" -I"$node" -I"$node/include" -I"$root/components/app_config/include" \
    -I"$root/components/sensor_tmp36/include" -I"$node/vendor/eclipse_tahu" -I"$node/vendor/nanopb" \
    "$root/tests/tck/linux-node.c" "$node/sparkplug_control.c" "$node/sparkplug_payloads.c" \
    "$node/sparkplug_node.c" "$node/sparkplug_decode.c" "$node/vendor/eclipse_tahu/sparkplug_b.pb.c" \
    "$node"/vendor/nanopb/pb_*.c -lm -lmosquitto -o "$out/linux-node"

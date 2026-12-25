/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool online;
    int64_t timestamp;
} sparkplug_host_state_t;

typedef enum {
    CONTROL_NONE,
    CONTROL_STATE,
    CONTROL_NCMD,
    CONTROL_DCMD,
} sparkplug_control_kind_t;

typedef struct {
    sparkplug_control_kind_t kind;
    size_t total;
    size_t used;
    uint8_t data[4096];
} sparkplug_control_t;

bool sparkplug_decode_state(const uint8_t *data, size_t size, sparkplug_host_state_t *state);
bool sparkplug_append_fragment(sparkplug_control_t *message, sparkplug_control_kind_t kind,
                               size_t total, size_t offset, const char *data, size_t size);

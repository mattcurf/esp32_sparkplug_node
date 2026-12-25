/* SPDX-License-Identifier: Apache-2.0 */
#include "sparkplug_control.h"

#include <string.h>

typedef struct {
    const uint8_t *next;
    size_t left;
} json_cursor_t;

static void skip_space(json_cursor_t *cursor)
{
    while (cursor->left && (*cursor->next == ' ' || *cursor->next == '\r' ||
                            *cursor->next == '\n' || *cursor->next == '\t')) {
        cursor->next++;
        cursor->left--;
    }
}

static bool consume(json_cursor_t *cursor, const char *token)
{
    skip_space(cursor);
    size_t length = strlen(token);
    if (cursor->left < length || memcmp(cursor->next, token, length) != 0) {
        return false;
    }
    cursor->next += length;
    cursor->left -= length;
    return true;
}

// STATE has two scalar fields. Read the integer directly to preserve millisecond precision.
bool sparkplug_decode_state(const uint8_t *data, size_t size, sparkplug_host_state_t *state)
{
    json_cursor_t cursor = {data, size};
    bool have_online = false;
    bool have_timestamp = false;
    sparkplug_host_state_t parsed = {0};

    if (!consume(&cursor, "{")) {
        return false;
    }
    do {
        if (!have_online && consume(&cursor, "\"online\"")) {
            if (!consume(&cursor, ":")) {
                return false;
            }
            parsed.online = consume(&cursor, "true");
            if (!parsed.online && !consume(&cursor, "false")) {
                return false;
            }
            have_online = true;
        } else if (!have_timestamp && consume(&cursor, "\"timestamp\"") && consume(&cursor, ":")) {
            skip_space(&cursor);
            size_t digits = 0;
            while (cursor.left && *cursor.next >= '0' && *cursor.next <= '9') {
                int digit = *cursor.next++ - '0';
                cursor.left--;
                if ((digits && parsed.timestamp == 0) || parsed.timestamp > (INT64_MAX - digit) / 10) {
                    return false;
                }
                parsed.timestamp = parsed.timestamp * 10 + digit;
                digits++;
            }
            if (!digits) {
                return false;
            }
            have_timestamp = true;
        } else {
            return false;
        }
    } while (consume(&cursor, ","));

    if (!have_online || !have_timestamp || !consume(&cursor, "}")) {
        return false;
    }
    skip_space(&cursor);
    if (cursor.left) {
        return false;
    }
    *state = parsed;
    return true;
}

bool sparkplug_append_fragment(sparkplug_control_t *message, sparkplug_control_kind_t kind,
                               size_t total, size_t offset, const char *data, size_t size)
{
    if (offset == 0) {
        message->kind = kind;
        message->used = 0;
        message->total = total;
    }
    if (!data || !size || message->kind == CONTROL_NONE || total > sizeof(message->data) ||
        total != message->total || offset != message->used || offset > total || size > total - offset) {
        message->kind = CONTROL_NONE;
        return false;
    }
    memcpy(message->data + offset, data, size);
    message->used += size;
    return message->used == total;
}

/*
 * SPDX-FileCopyrightText: 2026 Matt Curfman
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sparkplug_node.h"

#include <stddef.h>
#include <string.h>

#include "pb_decode.h"
#include "sparkplug_node_internal.h"

typedef struct {
    bool device;
    bool found;
    bool value;
    bool conflicting;
} command_decode_t;

typedef struct {
    const char *expected;
    bool present;
    bool matches;
} command_name_t;

static bool decode_command_name(pb_istream_t *stream, const pb_field_t *field, void **arg)
{
    command_name_t *name = *arg;
    size_t length = strlen(name->expected);
    uint8_t bytes[sizeof(SPARKPLUG_NODE_METRIC_NAME_NODE_CONTROL_REBIRTH)];
    (void)field;

    name->present = true;
    if (stream->bytes_left != length || length > sizeof(bytes)) {
        return pb_read(stream, NULL, stream->bytes_left);
    }
    if (!pb_read(stream, bytes, length)) {
        return false;
    }
    name->matches = memcmp(bytes, name->expected, length) == 0;
    return true;
}

// Protobuf normally keeps the last scalar or oneof value. Don't act on ambiguous commands.
static bool unambiguous_command(pb_istream_t stream)
{
    uint32_t seen = 0;
    while (stream.bytes_left) {
        pb_wire_type_t wire;
        uint32_t tag;
        bool eof;
        if (!pb_decode_tag(&stream, &wire, &tag, &eof) || !pb_skip_field(&stream, wire)) {
            return false;
        }
        if (tag >= org_eclipse_tahu_protobuf_Payload_Metric_int_value_tag &&
            tag <= org_eclipse_tahu_protobuf_Payload_Metric_extension_value_tag) {
            tag = org_eclipse_tahu_protobuf_Payload_Metric_int_value_tag;
        }
        if (tag <= org_eclipse_tahu_protobuf_Payload_Metric_int_value_tag) {
            if (seen & (1U << tag)) {
                return false;
            }
            seen |= 1U << tag;
        }
    }
    return true;
}

static bool sparkplug_node_decode_metric(pb_istream_t *stream, const pb_field_t *field, void **arg)
{
    command_decode_t *state = *arg;
    pb_istream_t original = *stream;
    org_eclipse_tahu_protobuf_Payload_Metric metric = org_eclipse_tahu_protobuf_Payload_Metric_init_zero;
    command_name_t name = {.expected = state->device ? SPARKPLUG_DEVICE_NAME_REPORTING
                                                    : SPARKPLUG_NODE_METRIC_NAME_NODE_CONTROL_REBIRTH};
    (void)field;

    metric.name.funcs.decode = decode_command_name;
    metric.name.arg = &name;

    if (!pb_decode(stream, org_eclipse_tahu_protobuf_Payload_Metric_fields, &metric)) {
        return false;
    }

    const bool alias_matches = state->device && metric.has_alias && metric.alias == SPARKPLUG_DEVICE_ALIAS_REPORTING;
    if (name.matches || alias_matches) {
        if ((!name.present || name.matches) && (!metric.has_alias || alias_matches)
            && !metric.is_null && !metric.is_historical
            && (!metric.has_datatype || metric.datatype == org_eclipse_tahu_protobuf_DataType_Boolean)
            && metric.which_value == org_eclipse_tahu_protobuf_Payload_Metric_boolean_value_tag
            && (!state->found || state->value == metric.value.boolean_value) && unambiguous_command(original)) {
            state->found = true;
            state->value = metric.value.boolean_value;
        } else {
            state->conflicting = true;
        }
    }

    return true;
}

static esp_err_t decode_command(const uint8_t *buffer, size_t buffer_size, command_decode_t *state)
{
    org_eclipse_tahu_protobuf_Payload payload = org_eclipse_tahu_protobuf_Payload_init_zero;
    pb_istream_t stream;

    if (buffer == NULL || buffer_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    payload.metrics.funcs.decode = sparkplug_node_decode_metric;
    payload.metrics.arg = state;
    stream = pb_istream_from_buffer(buffer, buffer_size);

    if (!pb_decode(&stream, org_eclipse_tahu_protobuf_Payload_fields, &payload)) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t sparkplug_node_decode_ncmd(const uint8_t *buffer, size_t buffer_size, sparkplug_node_ncmd_t *command)
{
    if (!command) {
        return ESP_ERR_INVALID_ARG;
    }
    command_decode_t state = {0};
    esp_err_t err = decode_command(buffer, buffer_size, &state);
    command->rebirth_requested = err == ESP_OK && state.found && state.value && !state.conflicting;
    return err;
}

esp_err_t sparkplug_node_decode_dcmd(const uint8_t *buffer, size_t buffer_size, sparkplug_device_dcmd_t *command)
{
    if (!command) {
        return ESP_ERR_INVALID_ARG;
    }
    command_decode_t state = {.device = true};
    esp_err_t err = decode_command(buffer, buffer_size, &state);
    command->has_reporting_enabled = err == ESP_OK && state.found && !state.conflicting;
    command->reporting_enabled = command->has_reporting_enabled && state.value;
    return err;
}

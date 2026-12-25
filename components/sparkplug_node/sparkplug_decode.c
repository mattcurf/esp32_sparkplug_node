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
    bool requested;
    bool conflicting;
} sparkplug_node_ncmd_decode_t;

static bool decode_rebirth_name(pb_istream_t *stream, const pb_field_t *field, void **arg)
{
    bool *matches = *arg;
    uint8_t name[sizeof(SPARKPLUG_NODE_METRIC_NAME_NODE_CONTROL_REBIRTH) - 1];
    (void)field;

    if (stream->bytes_left != sizeof(name)) {
        return pb_read(stream, NULL, stream->bytes_left);
    }
    if (!pb_read(stream, name, sizeof(name))) {
        return false;
    }
    *matches = memcmp(name, SPARKPLUG_NODE_METRIC_NAME_NODE_CONTROL_REBIRTH, sizeof(name)) == 0;
    return true;
}

// Protobuf normally keeps the last scalar or oneof value. Don't act on ambiguous commands.
static bool unambiguous_rebirth(pb_istream_t stream)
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
    sparkplug_node_ncmd_decode_t *state = (sparkplug_node_ncmd_decode_t *)(*arg);
    pb_istream_t original = *stream;
    org_eclipse_tahu_protobuf_Payload_Metric metric = org_eclipse_tahu_protobuf_Payload_Metric_init_zero;
    bool matches_rebirth = false;
    (void)field;

    metric.name.funcs.decode = decode_rebirth_name;
    metric.name.arg = &matches_rebirth;

    if (!pb_decode(stream, org_eclipse_tahu_protobuf_Payload_Metric_fields, &metric)) {
        return false;
    }

    if (matches_rebirth) {
        if (!metric.has_alias && !metric.is_null && !metric.is_historical
            && (!metric.has_datatype || metric.datatype == org_eclipse_tahu_protobuf_DataType_Boolean)
            && metric.which_value == org_eclipse_tahu_protobuf_Payload_Metric_boolean_value_tag
            && metric.value.boolean_value && unambiguous_rebirth(original)) {
            state->requested = true;
        } else {
            state->conflicting = true;
        }
    }

    return true;
}

esp_err_t sparkplug_node_decode_ncmd(
    const uint8_t *buffer,
    size_t buffer_size,
    sparkplug_node_ncmd_t *command)
{
    org_eclipse_tahu_protobuf_Payload payload = org_eclipse_tahu_protobuf_Payload_init_zero;
    sparkplug_node_ncmd_decode_t state = {0};
    pb_istream_t stream;

    if (buffer == NULL || buffer_size == 0U || command == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    command->rebirth_requested = false;
    payload.metrics.funcs.decode = sparkplug_node_decode_metric;
    payload.metrics.arg = &state;
    stream = pb_istream_from_buffer(buffer, buffer_size);

    if (!pb_decode(&stream, org_eclipse_tahu_protobuf_Payload_fields, &payload)) {
        return ESP_FAIL;
    }
    command->rebirth_requested = state.requested && !state.conflicting;
    return ESP_OK;
}

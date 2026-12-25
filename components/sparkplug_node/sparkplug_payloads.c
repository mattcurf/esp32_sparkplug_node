/*
 * SPDX-FileCopyrightText: 2026 Matt Curfman
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sparkplug_node.h"

#include <math.h>
#include <string.h>

#include "pb_encode.h"
#include "sparkplug_node_internal.h"

static bool sparkplug_node_encode_string(pb_ostream_t *stream, const pb_field_t *field, void * const *arg)
{
    const char *value = (const char *)(*arg);

    if (value == NULL) {
        return true;
    }

    if (!pb_encode_tag_for_field(stream, field)) {
        return false;
    }

    return pb_encode_string(stream, (const pb_byte_t *)value, strlen(value));
}

static bool sparkplug_node_encode_metric(
    pb_ostream_t *stream,
    const sparkplug_node_metric_descriptor_t *descriptor)
{
    org_eclipse_tahu_protobuf_Payload_Metric metric = org_eclipse_tahu_protobuf_Payload_Metric_init_zero;

    if (descriptor->name != NULL) {
        metric.name.funcs.encode = sparkplug_node_encode_string;
        metric.name.arg = (void *)descriptor->name;
    }
    if (descriptor->has_alias) {
        metric.has_alias = true;
        metric.alias = descriptor->alias;
    }
    if (descriptor->has_timestamp) {
        metric.has_timestamp = true;
        metric.timestamp = descriptor->timestamp_ms;
    }
    if (descriptor->has_datatype) {
        metric.has_datatype = true;
        metric.datatype = descriptor->datatype;
    }

    switch (descriptor->value_type) {
    case SPARKPLUG_NODE_VALUE_UINT64:
        metric.which_value = org_eclipse_tahu_protobuf_Payload_Metric_long_value_tag;
        metric.value.long_value = descriptor->value.uint64_value;
        break;
    case SPARKPLUG_NODE_VALUE_INT64:
        metric.which_value = org_eclipse_tahu_protobuf_Payload_Metric_long_value_tag;
        metric.value.long_value = descriptor->value.int64_value;
        break;
    case SPARKPLUG_NODE_VALUE_BOOL:
        metric.which_value = org_eclipse_tahu_protobuf_Payload_Metric_boolean_value_tag;
        metric.value.boolean_value = descriptor->value.bool_value;
        break;
    case SPARKPLUG_NODE_VALUE_FLOAT:
        metric.which_value = org_eclipse_tahu_protobuf_Payload_Metric_float_value_tag;
        metric.value.float_value = descriptor->value.float_value;
        break;
    default:
        return false;
    }

    return pb_encode_submessage(stream, org_eclipse_tahu_protobuf_Payload_Metric_fields, &metric);
}

static bool sparkplug_node_encode_metrics(pb_ostream_t *stream, const pb_field_t *field, void * const *arg)
{
    const sparkplug_node_metric_list_t *metric_list = (const sparkplug_node_metric_list_t *)(*arg);

    if (metric_list == NULL) {
        return true;
    }

    for (size_t i = 0; i < metric_list->metric_count; ++i) {
        if (!pb_encode_tag_for_field(stream, field)) {
            return false;
        }
        if (!sparkplug_node_encode_metric(stream, &metric_list->metrics[i])) {
            return false;
        }
    }

    return true;
}

bool sparkplug_node_encode_payload(
    const org_eclipse_tahu_protobuf_Payload *payload,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size)
{
    pb_ostream_t stream;

    if (payload == NULL || buffer == NULL || buffer_size == 0U || encoded_size == NULL) {
        return false;
    }

    stream = pb_ostream_from_buffer(buffer, buffer_size);
    if (!pb_encode(&stream, org_eclipse_tahu_protobuf_Payload_fields, payload)) {
        return false;
    }

    *encoded_size = stream.bytes_written;
    return true;
}

void sparkplug_node_prepare_metric_callback(
    org_eclipse_tahu_protobuf_Payload *payload,
    const sparkplug_node_metric_list_t *metric_list)
{
    payload->metrics.funcs.encode = sparkplug_node_encode_metrics;
    payload->metrics.arg = (void *)metric_list;
}

esp_err_t sparkplug_node_encode_nbirth(
    const sparkplug_node_birth_payload_t *payload,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size)
{
    org_eclipse_tahu_protobuf_Payload message = org_eclipse_tahu_protobuf_Payload_init_zero;
    const sparkplug_node_metric_descriptor_t metrics[] = {
        {
            .name = SPARKPLUG_NODE_METRIC_NAME_BDSEQ,
            .has_timestamp = true,
            .timestamp_ms = payload != NULL ? payload->timestamp_ms : 0U,
            .has_datatype = true,
            .datatype = org_eclipse_tahu_protobuf_DataType_Int64,
            .value_type = SPARKPLUG_NODE_VALUE_INT64,
            .value.int64_value = payload != NULL ? (int64_t)payload->bdseq : 0,
        },
        {
            .name = SPARKPLUG_NODE_METRIC_NAME_NODE_CONTROL_REBIRTH,
            .has_timestamp = true,
            .timestamp_ms = payload != NULL ? payload->timestamp_ms : 0U,
            .has_datatype = true,
            .datatype = org_eclipse_tahu_protobuf_DataType_Boolean,
            .value_type = SPARKPLUG_NODE_VALUE_BOOL,
            .value.bool_value = false,
        },
        {
            .name = SPARKPLUG_NODE_METRIC_NAME_TEMPERATURE_C,
            .has_alias = true,
            .alias = SPARKPLUG_NODE_METRIC_ALIAS_TEMPERATURE_C,
            .has_timestamp = true,
            .timestamp_ms = payload != NULL ? payload->timestamp_ms : 0U,
            .has_datatype = true,
            .datatype = org_eclipse_tahu_protobuf_DataType_Float,
            .value_type = SPARKPLUG_NODE_VALUE_FLOAT,
            .value.float_value = payload != NULL ? payload->temperature_c : 0.0f,
        },
        {
            .name = SPARKPLUG_NODE_METRIC_NAME_SYNTHETIC_SINEWAVE,
            .has_alias = true,
            .alias = SPARKPLUG_NODE_METRIC_ALIAS_SYNTHETIC_SINEWAVE,
            .has_timestamp = true,
            .timestamp_ms = payload != NULL ? payload->timestamp_ms : 0U,
            .has_datatype = true,
            .datatype = org_eclipse_tahu_protobuf_DataType_Float,
            .value_type = SPARKPLUG_NODE_VALUE_FLOAT,
            .value.float_value = payload != NULL ? payload->synthetic_sinewave : 0.0f,
        },
    };
    const sparkplug_node_metric_list_t metric_list = {
        .metrics = metrics,
        .metric_count = sizeof(metrics) / sizeof(metrics[0]),
    };

    if (payload == NULL || buffer == NULL || encoded_size == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    message.has_timestamp = true;
    message.timestamp = payload->timestamp_ms;
    message.has_seq = true;
    message.seq = 0U;
    sparkplug_node_prepare_metric_callback(&message, &metric_list);

    return sparkplug_node_encode_payload(&message, buffer, buffer_size, encoded_size) ? ESP_OK : ESP_FAIL;
}

esp_err_t sparkplug_node_encode_ndata(
    const sparkplug_node_data_payload_t *payload,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size)
{
    return sparkplug_node_encode_sample(payload, DATA_BOTH, payload ? payload->timestamp_ms : 0,
                                        buffer, buffer_size, encoded_size);
}

sparkplug_data_fields_t sparkplug_node_changed_fields(const sparkplug_node_data_payload_t *sample,
                                                      float published_temperature, float published_sinewave,
                                                      float deadband, bool force)
{
    if (force) {
        return DATA_BOTH;
    }
    sparkplug_data_fields_t fields = 0;
    float delta = fabsf(sample->temperature_c - published_temperature);
    if (delta > 0 && delta >= deadband) {
        fields |= DATA_TEMPERATURE;
    }
    if (sample->synthetic_sinewave != published_sinewave) {
        fields |= DATA_SINEWAVE;
    }
    return fields;
}

esp_err_t sparkplug_node_encode_sample(
    const sparkplug_node_data_payload_t *payload,
    sparkplug_data_fields_t fields,
    uint64_t sample_time_ms,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size)
{
    org_eclipse_tahu_protobuf_Payload message = org_eclipse_tahu_protobuf_Payload_init_zero;
    if (!fields || (fields & ~DATA_BOTH) || !payload || !buffer || !encoded_size) {
        return ESP_ERR_INVALID_ARG;
    }

    sparkplug_node_metric_descriptor_t metrics[2];
    size_t count = 0;
    if (fields & DATA_TEMPERATURE) {
        metrics[count++] = (sparkplug_node_metric_descriptor_t){
            .has_alias = true,
            .alias = SPARKPLUG_NODE_METRIC_ALIAS_TEMPERATURE_C,
            .has_timestamp = true,
            .timestamp_ms = sample_time_ms,
            .value_type = SPARKPLUG_NODE_VALUE_FLOAT,
            .value.float_value = payload->temperature_c,
        };
    }
    if (fields & DATA_SINEWAVE) {
        metrics[count++] = (sparkplug_node_metric_descriptor_t){
            .has_alias = true,
            .alias = SPARKPLUG_NODE_METRIC_ALIAS_SYNTHETIC_SINEWAVE,
            .has_timestamp = true,
            .timestamp_ms = payload->timestamp_ms,
            .value_type = SPARKPLUG_NODE_VALUE_FLOAT,
            .value.float_value = payload->synthetic_sinewave,
        };
    }
    const sparkplug_node_metric_list_t metric_list = {
        .metrics = metrics,
        .metric_count = count,
    };

    message.has_timestamp = true;
    message.timestamp = payload->timestamp_ms;
    message.has_seq = true;
    message.seq = payload->seq;
    sparkplug_node_prepare_metric_callback(&message, &metric_list);

    return sparkplug_node_encode_payload(&message, buffer, buffer_size, encoded_size) ? ESP_OK : ESP_FAIL;
}

esp_err_t sparkplug_node_encode_device(sparkplug_node_topic_type_t type,
                                       const sparkplug_device_payload_t *payload,
                                       uint8_t *buffer, size_t buffer_size, size_t *encoded_size)
{
    const bool birth = type == SPARKPLUG_NODE_TOPIC_DBIRTH;
    const bool data = type == SPARKPLUG_NODE_TOPIC_DDATA;
    if (!payload || !buffer || !encoded_size || (!birth && !data && type != SPARKPLUG_NODE_TOPIC_DDEATH)
        || (data && !payload->reporting_enabled && !payload->reporting_changed)) {
        return ESP_ERR_INVALID_ARG;
    }

    org_eclipse_tahu_protobuf_Payload message = org_eclipse_tahu_protobuf_Payload_init_zero;
    message.has_timestamp = true;
    message.timestamp = payload->timestamp_ms;
    message.has_seq = true;
    message.seq = payload->seq;

    sparkplug_node_metric_descriptor_t metrics[2];
    sparkplug_node_metric_list_t list = {.metrics = metrics};
    if (birth || (data && payload->reporting_enabled)) {
        metrics[list.metric_count++] = (sparkplug_node_metric_descriptor_t){
            .name = birth ? SPARKPLUG_DEVICE_NAME_TEMPERATURE_F : NULL,
            .has_alias = true,
            .alias = SPARKPLUG_DEVICE_ALIAS_TEMPERATURE_F,
            .has_timestamp = true,
            .timestamp_ms = birth ? payload->timestamp_ms : payload->sample_time_ms,
            .has_datatype = birth,
            .datatype = org_eclipse_tahu_protobuf_DataType_Float,
            .value_type = SPARKPLUG_NODE_VALUE_FLOAT,
            .value.float_value = payload->temperature_c * 1.8f + 32.0f,
        };
    }
    if (birth || (data && payload->reporting_changed)) {
        metrics[list.metric_count++] = (sparkplug_node_metric_descriptor_t){
            .name = birth ? SPARKPLUG_DEVICE_NAME_REPORTING : NULL,
            .has_alias = true,
            .alias = SPARKPLUG_DEVICE_ALIAS_REPORTING,
            .has_timestamp = true,
            .timestamp_ms = payload->timestamp_ms,
            .has_datatype = birth,
            .datatype = org_eclipse_tahu_protobuf_DataType_Boolean,
            .value_type = SPARKPLUG_NODE_VALUE_BOOL,
            .value.bool_value = payload->reporting_enabled,
        };
    }
    sparkplug_node_prepare_metric_callback(&message, &list);
    return sparkplug_node_encode_payload(&message, buffer, buffer_size, encoded_size) ? ESP_OK : ESP_FAIL;
}

esp_err_t sparkplug_node_encode_ndeath(
    const sparkplug_node_death_payload_t *payload,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size)
{
    org_eclipse_tahu_protobuf_Payload message = org_eclipse_tahu_protobuf_Payload_init_zero;
    const sparkplug_node_metric_descriptor_t metrics[] = {
        {
            .name = SPARKPLUG_NODE_METRIC_NAME_BDSEQ,
            .has_datatype = true,
            .datatype = org_eclipse_tahu_protobuf_DataType_Int64,
            .value_type = SPARKPLUG_NODE_VALUE_INT64,
            .value.int64_value = payload != NULL ? (int64_t)payload->bdseq : 0,
        },
    };
    const sparkplug_node_metric_list_t metric_list = {
        .metrics = metrics,
        .metric_count = sizeof(metrics) / sizeof(metrics[0]),
    };

    if (payload == NULL || buffer == NULL || encoded_size == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    message.has_timestamp = true;
    message.timestamp = payload->timestamp_ms;
    sparkplug_node_prepare_metric_callback(&message, &metric_list);

    return sparkplug_node_encode_payload(&message, buffer, buffer_size, encoded_size) ? ESP_OK : ESP_FAIL;
}

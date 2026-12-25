/*
 * SPDX-FileCopyrightText: 2026 Matt Curfman
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pb.h"
#include "sparkplug_b.pb.h"
#include "sparkplug_node.h"

typedef enum {
    DATA_TEMPERATURE = 1,
    DATA_SINEWAVE = 2,
    DATA_BOTH = DATA_TEMPERATURE | DATA_SINEWAVE,
} sparkplug_data_fields_t;

sparkplug_data_fields_t sparkplug_node_changed_fields(const sparkplug_node_data_payload_t *sample,
                                                      float published_temperature, float published_sinewave,
                                                      float deadband, bool force);

esp_err_t sparkplug_node_encode_sample(const sparkplug_node_data_payload_t *payload,
                                       sparkplug_data_fields_t fields,
                                       uint64_t sample_time_ms, uint8_t *buffer,
                                       size_t buffer_size, size_t *encoded_size);

typedef enum {
    SPARKPLUG_NODE_VALUE_UINT64 = 0,
    SPARKPLUG_NODE_VALUE_INT64,
    SPARKPLUG_NODE_VALUE_BOOL,
    SPARKPLUG_NODE_VALUE_FLOAT,
    SPARKPLUG_NODE_VALUE_TEMPLATE,
    SPARKPLUG_NODE_VALUE_DATASET,
} sparkplug_node_metric_value_type_t;

typedef struct {
    const char *name;
    bool has_alias;
    uint64_t alias;
    bool has_timestamp;
    uint64_t timestamp_ms;
    bool has_datatype;
    uint32_t datatype;
    sparkplug_node_metric_value_type_t value_type;
    union {
        uint64_t uint64_value;
        int64_t int64_value;
        bool bool_value;
        float float_value;
        const sparkplug_device_payload_t *device; // NULL for the NBIRTH definition.
    } value;
} sparkplug_node_metric_descriptor_t;

typedef struct {
    const sparkplug_node_metric_descriptor_t *metrics;
    size_t metric_count;
} sparkplug_node_metric_list_t;

bool sparkplug_node_encode_payload(
    const org_eclipse_tahu_protobuf_Payload *payload,
    uint8_t *buffer,
    size_t buffer_size,
    size_t *encoded_size);

void sparkplug_node_prepare_metric_callback(
    org_eclipse_tahu_protobuf_Payload *payload,
    const sparkplug_node_metric_list_t *metric_list);

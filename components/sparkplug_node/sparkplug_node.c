/*
 * SPDX-FileCopyrightText: 2026 Matt Curfman
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sparkplug_node.h"

#include <stdio.h>
#include <string.h>

#include "pb_common.h"

static bool valid_topic_id(const char *id)
{
    return id && *id && !strpbrk(id, "+/#") && pb_validate_utf8(id);
}

static const char *sparkplug_node_topic_type_suffix(sparkplug_node_topic_type_t topic_type)
{
    switch (topic_type) {
    case SPARKPLUG_NODE_TOPIC_NBIRTH:
        return "NBIRTH";
    case SPARKPLUG_NODE_TOPIC_NDATA:
        return "NDATA";
    case SPARKPLUG_NODE_TOPIC_NDEATH:
        return "NDEATH";
    case SPARKPLUG_NODE_TOPIC_NCMD:
        return "NCMD";
    case SPARKPLUG_NODE_TOPIC_DBIRTH:
        return "DBIRTH";
    case SPARKPLUG_NODE_TOPIC_DDATA:
        return "DDATA";
    case SPARKPLUG_NODE_TOPIC_DDEATH:
        return "DDEATH";
    case SPARKPLUG_NODE_TOPIC_DCMD:
        return "DCMD";
    default:
        return NULL;
    }
}

esp_err_t sparkplug_node_build_topic(
    const sparkplug_node_topic_config_t *config,
    sparkplug_node_topic_type_t topic_type,
    char *buffer,
    size_t buffer_size)
{
    const char *suffix = NULL;
    int written = 0;

    if (config == NULL || !valid_topic_id(config->group_id) || !valid_topic_id(config->node_id)
        || buffer == NULL || buffer_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    suffix = sparkplug_node_topic_type_suffix(topic_type);
    const bool device = topic_type >= SPARKPLUG_NODE_TOPIC_DBIRTH;
    if (suffix == NULL || (device && !valid_topic_id(config->device_id))) {
        return ESP_ERR_INVALID_ARG;
    }

    written = snprintf(
        buffer,
        buffer_size,
        "%s/%s/%s/%s%s%s",
        SPARKPLUG_NODE_TOPIC_NAMESPACE,
        config->group_id,
        suffix,
        config->node_id,
        device ? "/" : "",
        device ? config->device_id : "");
    if (written < 0) {
        return ESP_FAIL;
    }
    if ((size_t)written >= buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

esp_err_t sparkplug_node_build_state_topic(
    const char *host_id,
    char *buffer,
    size_t buffer_size)
{
    int written = 0;

    if (!valid_topic_id(host_id) || buffer == NULL || buffer_size == 0U) {
        return ESP_ERR_INVALID_ARG;
    }

    written = snprintf(buffer, buffer_size, "%s/STATE/%s", SPARKPLUG_NODE_TOPIC_NAMESPACE, host_id);
    if (written < 0) {
        return ESP_FAIL;
    }
    if ((size_t)written >= buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
typedef int gpio_num_t, adc_unit_t, adc_channel_t, adc_atten_t, adc_bitwidth_t;
#include "app_config.h"
static app_config_t config;
const app_config_t *app_config_get(void) { return &config; }
#define RTC_NOINIT_ATTR
#define esp_reset_reason() ESP_RST_SW
#define ESP_RST_SW 1
typedef void *esp_transport_handle_t, *esp_event_base_t, *esp_mqtt_client_handle_t, *QueueHandle_t,
    *TaskHandle_t;
typedef unsigned TickType_t, portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(x) (x)
#define pdTRUE 1
#define pdPASS 1
#define xTaskCreate(...) 1
#define xQueueCreate(...) ((void *)1)
#define vQueueDelete(x)
#define ESP_RETURN_ON_ERROR(x, ...)                                                                          \
    do {                                                                                                     \
        int rc = (x);                                                                                        \
        if (rc)                                                                                              \
            return rc;                                                                                       \
    } while (0)
#define wifi_manager_has_ip() 1
#define wifi_manager_resume_simulated_disconnect() 0
#define wifi_manager_simulate_disconnect(x) 0
#define MQTT_OVER_SSL_SCHEME "mqtts"
#define MQTT_OVER_WSS_SCHEME "wss"
#define MQTT_PROTOCOL_V_3_1_1 4
#define CONFIG_MQTT_PROTOCOL_5 1
#define MQTT_PROTOCOL_V_5 5
typedef struct {
    uint8_t disconnect_reason;
} esp_mqtt5_disconnect_property_config_t;
typedef enum {
    MQTT_EVENT_CONNECTED,
    MQTT_EVENT_BEFORE_CONNECT,
    MQTT_EVENT_DISCONNECTED,
    MQTT_EVENT_SUBSCRIBED,
    MQTT_EVENT_DATA
} esp_mqtt_event_id_t;
typedef struct {
    void *client;
    int msg_id, data_len, topic_len, current_data_offset, total_data_len;
    char *topic, *data;
} Event, *esp_mqtt_event_handle_t;
typedef struct {
    struct {
        struct {
            const char *uri;
        } address;
        struct {
            const char *certificate;
        } verification;
    } broker;
    struct {
        const char *username;
        struct {
            const char *password;
        } authentication;
    } credentials;
    struct {
        int protocol_ver, disable_clean_session, keepalive;
        struct {
            const char *topic, *msg;
            int msg_len, qos, retain;
        } last_will;
    } session;
    struct {
        int disable_auto_reconnect;
    } network;
} esp_mqtt_client_config_t;

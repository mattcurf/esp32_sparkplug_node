/*
 * SPDX-FileCopyrightText: 2026 Matt Curfman
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sparkplug_session.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "sparkplug_control.h"
#include "sparkplug_node_internal.h"
#include "time_sync.h"
#include "wifi_manager.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#define SPARKPLUG_SESSION_QUEUE_LEN 16
#define SPARKPLUG_SESSION_TASK_STACK_SIZE 8192
#define SPARKPLUG_SESSION_TASK_PRIORITY 6
#define SPARKPLUG_SESSION_TOPIC_MAX_LEN 64
#define SPARKPLUG_SESSION_PAYLOAD_MAX_LEN 512
#define SPARKPLUG_SESSION_SYNTHETIC_MIN_VALUE 0.0f
#define SPARKPLUG_SESSION_SYNTHETIC_MAX_VALUE 100.0f
#define SPARKPLUG_SESSION_SYNTHETIC_PERIOD_MS 20000LL
#define SPARKPLUG_SESSION_SYNTHETIC_TWO_PI 6.28318530718f
#define SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS 180000LL
#define SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS 90000U

typedef enum {
    SPARKPLUG_SESSION_CMD_START = 0,
    SPARKPLUG_SESSION_CMD_STOP,
    SPARKPLUG_SESSION_CMD_RESTART,
    SPARKPLUG_SESSION_CMD_SENSOR_SAMPLE,
    SPARKPLUG_SESSION_CMD_FORCE_PUBLISH,
    SPARKPLUG_SESSION_CMD_FORCE_REBIRTH,
    SPARKPLUG_SESSION_CMD_MQTT_CONNECTED,
    SPARKPLUG_SESSION_CMD_MQTT_DISCONNECTED,
    SPARKPLUG_SESSION_CMD_MQTT_SUBSCRIBED,
    SPARKPLUG_SESSION_CMD_MQTT_REBIRTH_REQUEST,
    SPARKPLUG_SESSION_CMD_MQTT_DEVICE_REPORTING,
    SPARKPLUG_SESSION_CMD_SET_DISCONNECT_SIM_ENABLED,
    SPARKPLUG_SESSION_CMD_PRIMARY_HOST_STATE,
} sparkplug_session_cmd_type_t;

typedef struct {
    sparkplug_session_cmd_type_t type;
    uint32_t generation;
    int msg_id;
    sparkplug_host_state_t host;
    sensor_tmp36_reading_t reading;
    int64_t sample_time_ms;
    bool enabled;
} sparkplug_session_cmd_t;

typedef struct {
    QueueHandle_t queue;
    TaskHandle_t task;
    esp_mqtt_client_handle_t client;
    uint32_t generation;
    atomic_bool overflow;
    sparkplug_control_t control;
    sparkplug_session_status_callback_t status_callback;
    void *status_callback_ctx;
    bool initialized;
    bool reconnect_enabled;
    bool mqtt_configured;
    bool mqtt_started;
    bool mqtt_connected;
    bool ncmd_subscribed;
    bool device_configured;
    bool dcmd_subscribed;
    bool reporting_enabled;
    bool session_active;
    bool birth_complete;
    bool rebirth_pending;
    bool has_temperature;
    bool disconnect_sim_enabled;
    bool disconnect_sim_active;
    uint8_t next_bdseq;
    bool primary_host_configured;
    bool primary_host_online;
    bool state_subscribed;
    size_t broker_index;
    size_t broker_count;
    int64_t primary_host_last_timestamp[APP_CONFIG_MAX_BROKERS];
    int64_t startup_deadline_ms;
    uint32_t mqtt_reconnect_count;
    uint64_t bdseq;
    uint8_t seq;
    float last_temperature_c;
    float last_published_temperature_c;
    float last_published_sinewave;
    int64_t last_sample_ms;
    int64_t last_publish_ms;
    int64_t reconnect_attempt_due_ms;
    int64_t disconnect_sim_next_transition_ms;
    char last_message[SPARKPLUG_SESSION_LAST_MESSAGE_MAX_LEN + 1];
    char topic_nbirth[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_ndata[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_ndeath[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_ncmd[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_dbirth[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_ddata[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_ddeath[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_dcmd[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    char topic_state[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    uint8_t will_payload[SPARKPLUG_SESSION_PAYLOAD_MAX_LEN];
    size_t will_payload_len;
    int ncmd_subscribe_msg_id;
    int dcmd_subscribe_msg_id;
    int state_subscribe_msg_id;
    sparkplug_session_status_t status_snapshot;
} sparkplug_session_state_t;

static const char *TAG = "sparkplug_session";
static sparkplug_session_state_t s_state;
static portMUX_TYPE s_status_lock = portMUX_INITIALIZER_UNLOCKED;

// Carry the next number through a console restart without writing flash on every reconnect.
static RTC_NOINIT_ATTR struct {
    char topic[SPARKPLUG_SESSION_TOPIC_MAX_LEN];
    uint8_t next_bdseq;
} s_restart;

// ESP-MQTT reports neither CONNECT completion nor a missing CONNACK after a successful write.
// Only the MQTT task arms the first write. Only the session task can suppress a clean stop.
static _Thread_local esp_transport_handle_t awaiting_connect;
static _Thread_local bool preserve_will;
static atomic_bool connect_sent;

int __real_esp_transport_write(esp_transport_handle_t transport, const char *data, int len, int timeout);

int __wrap_esp_transport_write(esp_transport_handle_t transport, const char *data, int len, int timeout)
{
    // ESP-MQTT stop sends a two-byte v3 DISCONNECT or a v5 packet with a reason and properties.
    if (preserve_will && len >= 2 && (uint8_t)data[0] == 0xe0) {
        return -1;
    }
    int written = __real_esp_transport_write(transport, data, len, timeout);
    if (transport == awaiting_connect && written == len && len > 0) {
        connect_sent = true;
        awaiting_connect = NULL;
    }
    return written;
}

extern const uint8_t mqtt_broker_ca_chain_cert_pem_start[] asm("_binary_ca_chain_cert_pem_start");

static bool sparkplug_session_queue_command(const sparkplug_session_cmd_t *cmd, TickType_t timeout_ticks);
static void sparkplug_session_refresh_status(void);
static esp_err_t sparkplug_session_start_client(void);
static void sparkplug_session_mqtt_event_handler(void *handler_args,
                                                 esp_event_base_t base,
                                                 int32_t event_id,
                                                 void *event_data);
static void sparkplug_session_handle_reconnect_transition(void);
static void sparkplug_session_handle_disconnect_sim_transition(void);
static TickType_t sparkplug_session_next_wait_ticks(void);

static int64_t sparkplug_session_monotonic_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static float sparkplug_session_synthetic_sinewave_at_ms(int64_t timestamp_ms)
{
    const float midpoint = (SPARKPLUG_SESSION_SYNTHETIC_MIN_VALUE + SPARKPLUG_SESSION_SYNTHETIC_MAX_VALUE) * 0.5f;
    const float amplitude = (SPARKPLUG_SESSION_SYNTHETIC_MAX_VALUE - SPARKPLUG_SESSION_SYNTHETIC_MIN_VALUE) * 0.5f;
    int64_t phase_ms = timestamp_ms;

    if (phase_ms < 0) {
        phase_ms = 0;
    }
    phase_ms %= SPARKPLUG_SESSION_SYNTHETIC_PERIOD_MS;

    return midpoint
           + (amplitude * sinf((SPARKPLUG_SESSION_SYNTHETIC_TWO_PI * (float)phase_ms)
                               / (float)SPARKPLUG_SESSION_SYNTHETIC_PERIOD_MS));
}

static bool sparkplug_session_queue_command(const sparkplug_session_cmd_t *cmd, TickType_t timeout_ticks)
{
    if (s_state.queue == NULL || cmd == NULL) {
        return false;
    }

    return xQueueSend(s_state.queue, cmd, timeout_ticks) == pdTRUE;
}

static void sparkplug_session_set_last_message(const char *message)
{
    snprintf(s_state.last_message, sizeof(s_state.last_message), "%s", message != NULL ? message : "");
}

static void sparkplug_session_refresh_status(void)
{
    sparkplug_session_status_t status_snapshot = {0};
    sparkplug_session_status_callback_t status_callback;
    void *status_callback_ctx;

    const char *uri = app_config_get()->sparkplug.broker_uris[s_state.broker_index];
    portENTER_CRITICAL(&s_status_lock);
    s_state.status_snapshot.broker_uri = uri;
    s_state.status_snapshot.mqtt_configured = s_state.mqtt_configured;
    s_state.status_snapshot.mqtt_started = s_state.mqtt_started;
    s_state.status_snapshot.mqtt_connected = s_state.mqtt_connected;
    s_state.status_snapshot.ncmd_subscribed = s_state.ncmd_subscribed;
    s_state.status_snapshot.session_active = s_state.session_active;
    s_state.status_snapshot.birth_complete = s_state.birth_complete;
    s_state.status_snapshot.rebirth_pending = s_state.rebirth_pending;
    s_state.status_snapshot.has_temperature = s_state.has_temperature;
    s_state.status_snapshot.disconnect_sim_enabled = s_state.disconnect_sim_enabled;
    s_state.status_snapshot.disconnect_sim_active = s_state.disconnect_sim_active;
    s_state.status_snapshot.disconnect_sim_interval_ms = SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS;
    s_state.status_snapshot.disconnect_sim_duration_ms = SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS;
    s_state.status_snapshot.primary_host_configured = s_state.primary_host_configured;
    s_state.status_snapshot.primary_host_online = s_state.primary_host_online;
    s_state.status_snapshot.mqtt_reconnect_count = s_state.mqtt_reconnect_count;
    s_state.status_snapshot.bdseq = s_state.bdseq;
    s_state.status_snapshot.seq = s_state.seq;
    s_state.status_snapshot.last_temperature_c = s_state.last_temperature_c;
    s_state.status_snapshot.last_sample_ms = s_state.last_sample_ms;
    s_state.status_snapshot.last_publish_ms = s_state.last_publish_ms;
    memcpy(s_state.status_snapshot.last_message,
           s_state.last_message,
           sizeof(s_state.status_snapshot.last_message));
    status_snapshot = s_state.status_snapshot;
    status_callback = s_state.status_callback;
    status_callback_ctx = s_state.status_callback_ctx;
    portEXIT_CRITICAL(&s_status_lock);

    if (status_callback != NULL) {
        status_callback(&status_snapshot, status_callback_ctx);
    }
}

static void sparkplug_session_schedule_disconnect_sim(int64_t delay_ms)
{
    if (!s_state.disconnect_sim_enabled || !s_state.reconnect_enabled) {
        s_state.disconnect_sim_next_transition_ms = 0;
        return;
    }

    s_state.disconnect_sim_next_transition_ms = sparkplug_session_monotonic_ms() + delay_ms;
}

static void sparkplug_session_schedule_next_broker(void)
{
    s_state.startup_deadline_ms = 0;
    if (!s_state.reconnect_enabled) {
        s_state.reconnect_attempt_due_ms = 0;
        return;
    }

    s_state.broker_index = (s_state.broker_index + 1) % s_state.broker_count;
    s_state.reconnect_attempt_due_ms = sparkplug_session_monotonic_ms() + 1000;
    sparkplug_session_refresh_status();
}

static void sparkplug_session_set_disconnect_sim_enabled_internal(bool enabled)
{
    esp_err_t err;

    if (enabled == s_state.disconnect_sim_enabled) {
        if (enabled && s_state.reconnect_enabled && s_state.disconnect_sim_next_transition_ms == 0) {
            sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS);
            sparkplug_session_refresh_status();
        }
        return;
    }

    s_state.disconnect_sim_enabled = enabled;
    if (!enabled) {
        if (s_state.disconnect_sim_active) {
            err = wifi_manager_resume_simulated_disconnect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "failed to resume Wi-Fi after disabling disconnect simulator: %s", esp_err_to_name(err));
            }
        }
        s_state.disconnect_sim_active = false;
        s_state.disconnect_sim_next_transition_ms = 0;
        ESP_LOGI(TAG, "disconnect simulator disabled");
    } else {
        s_state.disconnect_sim_active = false;
        sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS);
        ESP_LOGI(TAG,
                 "disconnect simulator enabled: disconnect every %lld ms for %u ms",
                 (long long)SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS,
                 SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS);
    }

    sparkplug_session_refresh_status();
}

static void sparkplug_session_store_sample(const sensor_tmp36_reading_t *reading, int64_t sample_time_ms)
{
    if (reading == NULL || !reading->valid) {
        return;
    }

    s_state.has_temperature = true;
    s_state.last_temperature_c = reading->temperature_c;
    s_state.last_sample_ms = sample_time_ms;
    sparkplug_session_refresh_status();
}

static esp_err_t sparkplug_session_publish_bytes(const char *topic,
                                                 const uint8_t *payload,
                                                 size_t payload_len)
{
    int msg_id;

    if (s_state.client == NULL || topic == NULL || payload == NULL || payload_len == 0U) {
        return ESP_ERR_INVALID_STATE;
    }

    msg_id = esp_mqtt_client_publish(s_state.client, topic, (const char *)payload, (int)payload_len, 0, 0);
    return msg_id >= 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t sparkplug_session_publish_device(sparkplug_node_topic_type_t type, bool reporting_changed)
{
    const int64_t now = time_sync_now_ms();
    const sparkplug_device_payload_t payload = {
        .timestamp_ms = now,
        .sample_time_ms = s_state.last_sample_ms > 0 ? s_state.last_sample_ms : now,
        .seq = (uint8_t)(s_state.seq + 1U),
        .temperature_c = s_state.last_temperature_c,
        .reporting_enabled = s_state.reporting_enabled,
        .reporting_changed = reporting_changed,
        .complex_metrics = app_config_get()->sparkplug.complex_metrics,
        .deadband_c = app_config_get()->temperature.publish_deadband_c,
    };
    uint8_t buffer[SPARKPLUG_SESSION_PAYLOAD_MAX_LEN];
    size_t size;
    esp_err_t err = sparkplug_node_encode_device(type, &payload, buffer, sizeof(buffer), &size);
    if (err != ESP_OK) {
        return err;
    }
    const char *topic = type == SPARKPLUG_NODE_TOPIC_DBIRTH ? s_state.topic_dbirth :
                        type == SPARKPLUG_NODE_TOPIC_DDATA ? s_state.topic_ddata : s_state.topic_ddeath;
    err = sparkplug_session_publish_bytes(topic, buffer, size);
    if (err == ESP_OK) {
        s_state.seq = payload.seq;
        s_state.last_publish_ms = now;
        sparkplug_session_set_last_message(type == SPARKPLUG_NODE_TOPIC_DBIRTH ? "DBIRTH" :
                                           type == SPARKPLUG_NODE_TOPIC_DDATA ? "DDATA" : "DDEATH");
        ESP_LOGI(TAG, "published %s seq=%u", s_state.last_message, s_state.seq);
    }
    return err;
}

static esp_err_t sparkplug_session_publish_birth(void)
{
    const int64_t publish_time_ms = time_sync_now_ms();
    sparkplug_node_birth_payload_t payload = {
        .timestamp_ms = (uint64_t)publish_time_ms,
        .bdseq = s_state.bdseq,
        .temperature_c = s_state.last_temperature_c,
        .synthetic_sinewave = sparkplug_session_synthetic_sinewave_at_ms(publish_time_ms),
        .complex_metrics = s_state.device_configured && app_config_get()->sparkplug.complex_metrics,
    };
    uint8_t buffer[SPARKPLUG_SESSION_PAYLOAD_MAX_LEN] = {0};
    size_t encoded_size = 0;
    esp_err_t err;

    if (!s_state.has_temperature) {
        return ESP_ERR_INVALID_STATE;
    }

    err = sparkplug_node_encode_nbirth(&payload, buffer, sizeof(buffer), &encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    err = sparkplug_session_publish_bytes(s_state.topic_nbirth, buffer, encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    s_state.seq = 0U;
    s_state.last_publish_ms = (int64_t)payload.timestamp_ms;
    s_state.last_published_temperature_c = payload.temperature_c;
    s_state.last_published_sinewave = payload.synthetic_sinewave;
    sparkplug_session_set_last_message("NBIRTH");
    ESP_LOGI(TAG,
             "published NBIRTH bdSeq=%llu temperature=%.2fC synthetic=%.2f",
             (unsigned long long)s_state.bdseq,
             (double)s_state.last_temperature_c,
             (double)payload.synthetic_sinewave);
    if (s_state.device_configured) {
        s_state.birth_complete = false;
        s_state.session_active = false;
        err = sparkplug_session_publish_device(SPARKPLUG_NODE_TOPIC_DBIRTH, false);
        if (err != ESP_OK) {
            return err;
        }
    }
    s_state.birth_complete = true;
    s_state.rebirth_pending = false;
    s_state.session_active = true;
    sparkplug_session_refresh_status();
    return ESP_OK;
}

static esp_err_t sparkplug_session_publish_data(bool force)
{
    const int64_t publish_time_ms = time_sync_now_ms();
    sparkplug_node_data_payload_t payload = {
        .timestamp_ms = (uint64_t)publish_time_ms,
        .seq = (uint64_t)((uint8_t)(s_state.seq + 1U)),
        .temperature_c = s_state.last_temperature_c,
        .synthetic_sinewave = sparkplug_session_synthetic_sinewave_at_ms(publish_time_ms),
    };
    const app_config_temperature_t *temperature = &app_config_get()->temperature;
    const bool refresh = temperature->max_publish_interval_ms != 0 &&
                         publish_time_ms - s_state.last_publish_ms >= temperature->max_publish_interval_ms;
    const sparkplug_data_fields_t fields = sparkplug_node_changed_fields(
        &payload, s_state.last_published_temperature_c, s_state.last_published_sinewave,
        temperature->publish_deadband_c, force || refresh);
    if (!fields) {
        return ESP_OK;
    }
    uint8_t buffer[SPARKPLUG_SESSION_PAYLOAD_MAX_LEN] = {0};
    size_t encoded_size = 0;
    const int64_t sample_ms = s_state.last_sample_ms > 0 ? s_state.last_sample_ms : publish_time_ms;
    esp_err_t err = sparkplug_node_encode_sample(&payload, fields, sample_ms, buffer, sizeof(buffer), &encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    err = sparkplug_session_publish_bytes(s_state.topic_ndata, buffer, encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    s_state.seq = (uint8_t)payload.seq;
    s_state.last_publish_ms = (int64_t)payload.timestamp_ms;
    if (fields & DATA_TEMPERATURE) {
        s_state.last_published_temperature_c = payload.temperature_c;
    }
    if (fields & DATA_SINEWAVE) {
        s_state.last_published_sinewave = payload.synthetic_sinewave;
    }
    sparkplug_session_set_last_message("NDATA");
    sparkplug_session_refresh_status();
    ESP_LOGI(TAG, "published NDATA seq=%u%s%s", s_state.seq,
             fields & DATA_TEMPERATURE ? " temperature" : "", fields & DATA_SINEWAVE ? " synthetic" : "");
    if (s_state.device_configured && s_state.reporting_enabled && (fields & DATA_TEMPERATURE)) {
        return sparkplug_session_publish_device(SPARKPLUG_NODE_TOPIC_DDATA, false);
    }
    return ESP_OK;
}

static esp_err_t sparkplug_session_publish_death(void)
{
    if (s_state.device_configured && s_state.birth_complete &&
        sparkplug_session_publish_device(SPARKPLUG_NODE_TOPIC_DDEATH, false) != ESP_OK) {
        ESP_LOGW(TAG, "DDEATH failed, proceeding with NDEATH");
    }
    sparkplug_node_death_payload_t payload = {
        .timestamp_ms = (uint64_t)time_sync_now_ms(),
        .bdseq = s_state.bdseq,
    };
    uint8_t buffer[SPARKPLUG_SESSION_PAYLOAD_MAX_LEN] = {0};
    size_t encoded_size = 0;
    esp_err_t err = sparkplug_node_encode_ndeath(&payload, buffer, sizeof(buffer), &encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    err = sparkplug_session_publish_bytes(s_state.topic_ndeath, buffer, encoded_size);
    if (err != ESP_OK) {
        return err;
    }

    s_state.last_publish_ms = (int64_t)payload.timestamp_ms;
    sparkplug_session_set_last_message("NDEATH");
    sparkplug_session_refresh_status();
    ESP_LOGI(TAG, "published explicit NDEATH bdSeq=%llu", (unsigned long long)s_state.bdseq);
#ifdef CONFIG_MQTT_PROTOCOL_5
    if (app_config_get()->sparkplug.mqtt5) {
        // Sparkplug requires both the explicit death and Disconnect with Will Message.
        const esp_mqtt5_disconnect_property_config_t properties = {.disconnect_reason = 0x04};
        return esp_mqtt5_client_set_disconnect_property(s_state.client, &properties);
    }
#endif
    return ESP_OK;
}

static esp_err_t sparkplug_session_prepare_topics(void)
{
    sparkplug_node_topic_config_t topic_config = {
        .group_id = app_config_get()->sparkplug.group_id,
        .node_id = app_config_get()->sparkplug.node_id,
        .device_id = app_config_get()->sparkplug.device_id,
    };
    esp_err_t err;

    err = sparkplug_node_build_topic(&topic_config,
                                     SPARKPLUG_NODE_TOPIC_NBIRTH,
                                     s_state.topic_nbirth,
                                     sizeof(s_state.topic_nbirth));
    if (err != ESP_OK) {
        return err;
    }
    err = sparkplug_node_build_topic(&topic_config,
                                     SPARKPLUG_NODE_TOPIC_NDATA,
                                     s_state.topic_ndata,
                                     sizeof(s_state.topic_ndata));
    if (err != ESP_OK) {
        return err;
    }
    err = sparkplug_node_build_topic(&topic_config,
                                     SPARKPLUG_NODE_TOPIC_NDEATH,
                                     s_state.topic_ndeath,
                                     sizeof(s_state.topic_ndeath));
    if (err != ESP_OK) {
        return err;
    }
    err = sparkplug_node_build_topic(&topic_config,
                                     SPARKPLUG_NODE_TOPIC_NCMD,
                                     s_state.topic_ncmd,
                                     sizeof(s_state.topic_ncmd));
    if (err != ESP_OK) {
        return err;
    }

    s_state.device_configured = topic_config.device_id != NULL;
    if (s_state.device_configured) {
        ESP_RETURN_ON_ERROR(sparkplug_node_build_topic(&topic_config, SPARKPLUG_NODE_TOPIC_DBIRTH,
                            s_state.topic_dbirth, sizeof(s_state.topic_dbirth)), TAG, "invalid DBIRTH topic");
        ESP_RETURN_ON_ERROR(sparkplug_node_build_topic(&topic_config, SPARKPLUG_NODE_TOPIC_DDATA,
                            s_state.topic_ddata, sizeof(s_state.topic_ddata)), TAG, "invalid DDATA topic");
        ESP_RETURN_ON_ERROR(sparkplug_node_build_topic(&topic_config, SPARKPLUG_NODE_TOPIC_DDEATH,
                            s_state.topic_ddeath, sizeof(s_state.topic_ddeath)), TAG, "invalid DDEATH topic");
        ESP_RETURN_ON_ERROR(sparkplug_node_build_topic(&topic_config, SPARKPLUG_NODE_TOPIC_DCMD,
                            s_state.topic_dcmd, sizeof(s_state.topic_dcmd)), TAG, "invalid DCMD topic");
    }

    const char *primary_host_id = app_config_get()->sparkplug.primary_host_id;
    s_state.primary_host_configured = primary_host_id != NULL;
    if (s_state.primary_host_configured) {
        err = sparkplug_node_build_state_topic(primary_host_id,
                                               s_state.topic_state,
                                               sizeof(s_state.topic_state));
        if (err != ESP_OK) {
            return err;
        }
    } else {
        s_state.topic_state[0] = '\0';
    }

    return ESP_OK;
}

static esp_err_t sparkplug_session_prepare_will_payload(uint64_t bdseq)
{
    sparkplug_node_death_payload_t will_payload = {
        .timestamp_ms = (uint64_t)time_sync_now_ms(),
        .bdseq = bdseq,
    };
    return sparkplug_node_encode_ndeath(&will_payload,
                                        s_state.will_payload,
                                        sizeof(s_state.will_payload),
                                        &s_state.will_payload_len);
}

static void sparkplug_session_close(bool intentional)
{
    if (s_state.client == NULL) {
        return;
    }

    preserve_will = true;
    if (intentional && s_state.mqtt_connected) {
        preserve_will = false;
        if (sparkplug_session_publish_death() != ESP_OK) {
            ESP_LOGW(TAG, "shutdown failed, keeping the broker Will active");
            preserve_will = true;
        }
    }
    (void)esp_mqtt_client_stop(s_state.client);
    preserve_will = false;
    esp_mqtt_client_destroy(s_state.client);
    if (atomic_exchange(&connect_sent, false)) {
        s_state.next_bdseq++;
    }
    s_state.generation++;
    s_state.overflow = false;
    s_state.control.kind = CONTROL_NONE;
    s_state.client = NULL;
    s_state.primary_host_online = false;
    s_state.mqtt_configured = false;
    s_state.mqtt_started = false;
    s_state.mqtt_connected = false;
    s_state.ncmd_subscribed = false;
    s_state.dcmd_subscribed = false;
    s_state.state_subscribed = false;
    s_state.birth_complete = false;
    s_state.session_active = false;
    sparkplug_session_schedule_next_broker();
}

static void sparkplug_session_handle_disconnect_sim_transition(void)
{
    esp_err_t err;

    if (!s_state.disconnect_sim_enabled || !s_state.reconnect_enabled || s_state.disconnect_sim_next_transition_ms == 0) {
        return;
    }
    if (sparkplug_session_monotonic_ms() < s_state.disconnect_sim_next_transition_ms) {
        return;
    }

    if (!s_state.disconnect_sim_active) {
        err = wifi_manager_simulate_disconnect(SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to start simulated disconnect: %s", esp_err_to_name(err));
            sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS);
        } else {
            s_state.disconnect_sim_active = true;
            sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS);
            ESP_LOGW(TAG,
                     "simulating Sparkplug disconnect for %u ms to exercise primary host death handling",
                     SPARKPLUG_SESSION_DISCONNECT_SIM_DURATION_MS);
        }
    } else {
        s_state.disconnect_sim_active = false;
        sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS);
        ESP_LOGI(TAG, "simulated Sparkplug disconnect window ended");
    }

    sparkplug_session_refresh_status();
}

static void sparkplug_session_handle_reconnect_transition(void)
{
    esp_err_t err;

    if (s_state.startup_deadline_ms && sparkplug_session_monotonic_ms() >= s_state.startup_deadline_ms) {
        ESP_LOGW(TAG, "broker startup timed out waiting for connection, subscriptions or Primary Host STATE");
        sparkplug_session_close(true);
        return;
    }
    if (!s_state.reconnect_enabled || s_state.client != NULL || s_state.reconnect_attempt_due_ms == 0) {
        return;
    }
    if (sparkplug_session_monotonic_ms() < s_state.reconnect_attempt_due_ms) {
        return;
    }
    if (!wifi_manager_has_ip()) {
        s_state.reconnect_attempt_due_ms = sparkplug_session_monotonic_ms() + 1000;
        return;
    }

    err = sparkplug_session_start_client();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to restart MQTT session: %s", esp_err_to_name(err));
        sparkplug_session_schedule_next_broker();
    }
}

static TickType_t sparkplug_session_next_wait_ticks(void)
{
    int64_t now_ms = sparkplug_session_monotonic_ms();
    int64_t wait_ms = 0;
    TickType_t wait_ticks;
    int64_t candidate_ms;
    bool has_pending_timer = false;

    if (s_state.disconnect_sim_enabled && s_state.reconnect_enabled && s_state.disconnect_sim_next_transition_ms != 0) {
        candidate_ms = s_state.disconnect_sim_next_transition_ms - now_ms;
        wait_ms = candidate_ms;
        has_pending_timer = true;
    }

    int64_t mqtt_due_ms = s_state.client ? s_state.startup_deadline_ms : s_state.reconnect_attempt_due_ms;
    if (s_state.reconnect_enabled && mqtt_due_ms != 0) {
        candidate_ms = mqtt_due_ms - now_ms;
        if (!has_pending_timer || candidate_ms < wait_ms) {
            wait_ms = candidate_ms;
        }
        has_pending_timer = true;
    }

    if (!has_pending_timer) {
        return portMAX_DELAY;
    }
    if (wait_ms <= 0) {
        return 0;
    }
    if (wait_ms > (int64_t)UINT32_MAX) {
        wait_ms = (int64_t)UINT32_MAX;
    }

    wait_ticks = pdMS_TO_TICKS((uint32_t)wait_ms);
    return wait_ticks == 0 ? 1 : wait_ticks;
}

static esp_err_t sparkplug_session_start_client(void)
{
    esp_mqtt_client_config_t mqtt_config = {0};
    const char *broker_uri = app_config_get()->sparkplug.broker_uris[s_state.broker_index];
    const bool uses_tls = broker_uri != NULL
                          && (strncmp(broker_uri, MQTT_OVER_SSL_SCHEME "://", strlen(MQTT_OVER_SSL_SCHEME "://")) == 0
                              || strncmp(broker_uri, MQTT_OVER_WSS_SCHEME "://", strlen(MQTT_OVER_WSS_SCHEME "://")) == 0);

    s_state.seq = 0U;
    s_state.birth_complete = false;
    s_state.ncmd_subscribed = false;
    s_state.state_subscribed = false;
    s_state.session_active = false;
    s_state.primary_host_online = false;
    s_state.ncmd_subscribe_msg_id = -1;
    s_state.dcmd_subscribe_msg_id = -1;
    s_state.state_subscribe_msg_id = -1;
    sparkplug_session_set_last_message("");

    ESP_RETURN_ON_ERROR(sparkplug_session_prepare_topics(), TAG, "failed to build Sparkplug topics");
    ESP_RETURN_ON_ERROR(sparkplug_session_prepare_will_payload(s_state.next_bdseq), TAG, "failed to encode NDEATH will payload");

    mqtt_config.broker.address.uri = broker_uri;
    if (uses_tls) {
        mqtt_config.broker.verification.certificate = (const char *)mqtt_broker_ca_chain_cert_pem_start;
    }
    mqtt_config.credentials.username = app_config_get()->sparkplug.username;
    mqtt_config.credentials.authentication.password = app_config_get()->sparkplug.password;
    mqtt_config.session.protocol_ver = app_config_get()->sparkplug.mqtt5 ? MQTT_PROTOCOL_V_5 : MQTT_PROTOCOL_V_3_1_1;
    // Clean Start in v5. An omitted Session Expiry Interval defaults to zero.
    mqtt_config.session.disable_clean_session = false;
    mqtt_config.session.keepalive = 60;
    mqtt_config.session.last_will.topic = s_state.topic_ndeath;
    mqtt_config.session.last_will.msg = (const char *)s_state.will_payload;
    mqtt_config.session.last_will.msg_len = (int)s_state.will_payload_len;
    mqtt_config.session.last_will.qos = 1;
    mqtt_config.session.last_will.retain = false;
    mqtt_config.network.disable_auto_reconnect = true;

    s_state.client = esp_mqtt_client_init(&mqtt_config);
    if (s_state.client == NULL) {
        return ESP_FAIL;
    }

    esp_err_t err = esp_mqtt_client_register_event(s_state.client, ESP_EVENT_ANY_ID,
                                                   sparkplug_session_mqtt_event_handler, NULL);
    if (err == ESP_OK) {
        err = esp_mqtt_client_start(s_state.client);
    }
    if (err != ESP_OK) {
        esp_mqtt_client_destroy(s_state.client);
        s_state.client = NULL;
        return err;
    }

    s_state.reconnect_attempt_due_ms = 0;
    if (s_state.broker_count > 1) {
        s_state.startup_deadline_ms = sparkplug_session_monotonic_ms() + 15000;
    }
    s_state.bdseq = s_state.next_bdseq;
    s_state.mqtt_configured = true;
    s_state.mqtt_started = true;
    sparkplug_session_refresh_status();
    ESP_LOGI(TAG, "started MQTT client for bdSeq=%llu", (unsigned long long)s_state.bdseq);
    return ESP_OK;
}

static bool sparkplug_session_primary_host_ready(void)
{
    return !s_state.primary_host_configured || (s_state.state_subscribed && s_state.primary_host_online);
}

static void sparkplug_session_maybe_publish(sparkplug_session_cmd_type_t trigger)
{
    esp_err_t err;

    if (!s_state.mqtt_connected || !s_state.ncmd_subscribed
        || (s_state.device_configured && !s_state.dcmd_subscribed)
        || !sparkplug_session_primary_host_ready()) {
        return;
    }
    s_state.startup_deadline_ms = 0;
    if (!s_state.has_temperature) {
        return;
    }
    if (!s_state.birth_complete || s_state.rebirth_pending) {
        err = sparkplug_session_publish_birth();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to publish birth sequence: %s", esp_err_to_name(err));
        }
    } else if (trigger == SPARKPLUG_SESSION_CMD_SENSOR_SAMPLE || trigger == SPARKPLUG_SESSION_CMD_FORCE_PUBLISH) {
        err = sparkplug_session_publish_data(trigger == SPARKPLUG_SESSION_CMD_FORCE_PUBLISH);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to publish data: %s", esp_err_to_name(err));
            if (s_state.device_configured) {
                s_state.rebirth_pending = true;
            }
        }
    }
}

static void sparkplug_session_handle_command(const sparkplug_session_cmd_t *cmd)
{
    esp_err_t err;

    if (cmd->generation && (cmd->generation != s_state.generation || !s_state.client)) {
        return;
    }
    switch (cmd->type) {
    case SPARKPLUG_SESSION_CMD_START:
        s_state.reconnect_enabled = true;
        if (s_state.disconnect_sim_enabled && s_state.disconnect_sim_next_transition_ms == 0) {
            sparkplug_session_schedule_disconnect_sim(SPARKPLUG_SESSION_DISCONNECT_SIM_INTERVAL_MS);
        }
        if (s_state.client == NULL) {
            err = sparkplug_session_start_client();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "failed to start MQTT session: %s", esp_err_to_name(err));
                sparkplug_session_schedule_next_broker();
            }
        }
        break;
    case SPARKPLUG_SESSION_CMD_STOP:
    case SPARKPLUG_SESSION_CMD_RESTART:
        s_state.reconnect_enabled = false;
        s_state.reconnect_attempt_due_ms = 0;
        s_state.disconnect_sim_next_transition_ms = 0;
        if (s_state.disconnect_sim_active) {
            err = wifi_manager_resume_simulated_disconnect();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "failed to resume Wi-Fi during stop: %s", esp_err_to_name(err));
            }
            s_state.disconnect_sim_active = false;
        }
        sparkplug_session_close(true);
        if (cmd->type == SPARKPLUG_SESSION_CMD_RESTART) {
            memcpy(s_restart.topic, s_state.topic_ndeath, sizeof(s_restart.topic));
            s_restart.next_bdseq = s_state.next_bdseq;
            esp_restart();
        }
        break;
    case SPARKPLUG_SESSION_CMD_SENSOR_SAMPLE:
        if (cmd->reading.valid) {
            sparkplug_session_store_sample(&cmd->reading, cmd->sample_time_ms);
            sparkplug_session_maybe_publish(cmd->type);
        }
        break;
    case SPARKPLUG_SESSION_CMD_FORCE_PUBLISH:
        sparkplug_session_maybe_publish(cmd->type);
        break;
    case SPARKPLUG_SESSION_CMD_FORCE_REBIRTH:
    case SPARKPLUG_SESSION_CMD_MQTT_REBIRTH_REQUEST:
        s_state.rebirth_pending = true;
        sparkplug_session_refresh_status();
        sparkplug_session_maybe_publish(cmd->type);
        break;
    case SPARKPLUG_SESSION_CMD_SET_DISCONNECT_SIM_ENABLED:
        sparkplug_session_set_disconnect_sim_enabled_internal(cmd->enabled);
        break;
    case SPARKPLUG_SESSION_CMD_MQTT_DEVICE_REPORTING:
        if (s_state.birth_complete && !s_state.rebirth_pending && s_state.dcmd_subscribed &&
            s_state.reporting_enabled != cmd->enabled) {
            s_state.reporting_enabled = cmd->enabled;
            if (sparkplug_session_publish_device(SPARKPLUG_NODE_TOPIC_DDATA, true) != ESP_OK) {
                s_state.rebirth_pending = true;
            }
        }
        break;
    case SPARKPLUG_SESSION_CMD_MQTT_CONNECTED:
        s_state.mqtt_connected = true;
        if (s_state.broker_count > 1) {
            s_state.startup_deadline_ms = sparkplug_session_monotonic_ms() + 5000;
        }
        s_state.ncmd_subscribe_msg_id = esp_mqtt_client_subscribe(s_state.client, s_state.topic_ncmd, 1);
        sparkplug_session_refresh_status();
        if (s_state.ncmd_subscribe_msg_id < 0) {
            ESP_LOGE(TAG, "failed to subscribe to NCMD topic");
            sparkplug_session_close(true);
            break;
        } else {
            ESP_LOGI(TAG, "subscribed to %s msg_id=%d", s_state.topic_ncmd, s_state.ncmd_subscribe_msg_id);
        }
        if (s_state.device_configured) {
            s_state.dcmd_subscribe_msg_id = esp_mqtt_client_subscribe(s_state.client, s_state.topic_dcmd, 1);
            if (s_state.dcmd_subscribe_msg_id < 0) {
                ESP_LOGE(TAG, "failed to subscribe to DCMD topic");
                sparkplug_session_close(true);
                break;
            }
        }
        if (s_state.primary_host_configured) {
            s_state.state_subscribe_msg_id = esp_mqtt_client_subscribe(s_state.client, s_state.topic_state, 1);
            if (s_state.state_subscribe_msg_id < 0) {
                ESP_LOGE(TAG, "failed to subscribe to STATE topic");
                sparkplug_session_close(true);
            } else {
                ESP_LOGI(TAG, "subscribed to %s msg_id=%d", s_state.topic_state, s_state.state_subscribe_msg_id);
            }
        }
        break;
    case SPARKPLUG_SESSION_CMD_MQTT_SUBSCRIBED:
        if (cmd->msg_id <= 0 || (cmd->msg_id != s_state.ncmd_subscribe_msg_id &&
                                 cmd->msg_id != s_state.dcmd_subscribe_msg_id &&
                                 cmd->msg_id != s_state.state_subscribe_msg_id)) {
            break;
        }
        if (!cmd->enabled) {
            ESP_LOGE(TAG, "broker did not grant QoS 1 for subscription %d", cmd->msg_id);
            sparkplug_session_close(true);
            break;
        }
        if (cmd->msg_id == s_state.ncmd_subscribe_msg_id) {
            s_state.ncmd_subscribed = true;
        } else if (cmd->msg_id == s_state.dcmd_subscribe_msg_id) {
            s_state.dcmd_subscribed = true;
        } else {
            s_state.state_subscribed = true;
        }
        sparkplug_session_refresh_status();
        sparkplug_session_maybe_publish(cmd->type);
        break;
    case SPARKPLUG_SESSION_CMD_MQTT_DISCONNECTED:
        s_state.mqtt_reconnect_count++;
        sparkplug_session_close(false);
        break;
    case SPARKPLUG_SESSION_CMD_PRIMARY_HOST_STATE:
        // Each broker retains a different host session, possibly older than its peer's.
        if (cmd->host.timestamp < s_state.primary_host_last_timestamp[s_state.broker_index]) {
            break;
        }
        s_state.primary_host_last_timestamp[s_state.broker_index] = cmd->host.timestamp;
        s_state.primary_host_online = cmd->host.online;
        if (s_state.primary_host_online) {
            sparkplug_session_maybe_publish(cmd->type);
        } else {
            sparkplug_session_close(true);
        }
        break;
    default:
        break;
    }

    sparkplug_session_refresh_status();
}

static void sparkplug_session_task(void *arg)
{
    sparkplug_session_cmd_t cmd = {0};
    (void)arg;

    while (true) {
        if (xQueueReceive(s_state.queue, &cmd, sparkplug_session_next_wait_ticks()) == pdTRUE) {
            if (s_state.overflow) {
                ESP_LOGW(TAG, "MQTT event queue overflow, resetting session");
                sparkplug_session_close(true);
            }
            sparkplug_session_handle_command(&cmd);
        }
        sparkplug_session_handle_reconnect_transition();
        sparkplug_session_handle_disconnect_sim_transition();
    }
}

static void sparkplug_session_mqtt_event_handler(void *handler_args,
                                                 esp_event_base_t base,
                                                 int32_t event_id,
                                                 void *event_data)
{
    const esp_mqtt_event_handle_t event = event_data;
    sparkplug_session_cmd_t cmd = {.generation = s_state.generation};
    (void)handler_args;
    (void)base;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_BEFORE_CONNECT: {
        // WebSocket handshakes use the parent transport, not the MQTT transport.
        char scheme[sizeof("mqtts")];
        const char *uri = app_config_get()->sparkplug.broker_uris[s_state.broker_index];
        size_t len = strcspn(uri, ":");
        if (len < sizeof(scheme)) {
            memcpy(scheme, uri, len);
            scheme[len] = '\0';
            awaiting_connect = esp_mqtt_client_get_transport(event->client, scheme);
        }
        return;
    }
    case MQTT_EVENT_CONNECTED:
        connect_sent = true;
        cmd.type = SPARKPLUG_SESSION_CMD_MQTT_CONNECTED;
        break;
    case MQTT_EVENT_DISCONNECTED:
        cmd.type = SPARKPLUG_SESSION_CMD_MQTT_DISCONNECTED;
        break;
    case MQTT_EVENT_SUBSCRIBED:
        cmd.type = SPARKPLUG_SESSION_CMD_MQTT_SUBSCRIBED;
        cmd.msg_id = event->msg_id;
        cmd.enabled = event->data_len == 1 && event->data && event->data[0] == 1;
        break;
    case MQTT_EVENT_DATA: {
        sparkplug_control_kind_t kind = CONTROL_NONE;
        sparkplug_control_t *message = &s_state.control;
        if (event->current_data_offset == 0 && event->topic) {
            if (event->topic_len == strlen(s_state.topic_ncmd) &&
                memcmp(event->topic, s_state.topic_ncmd, event->topic_len) == 0) {
                kind = CONTROL_NCMD;
            } else if (s_state.device_configured && event->topic_len == strlen(s_state.topic_dcmd) &&
                       memcmp(event->topic, s_state.topic_dcmd, event->topic_len) == 0) {
                kind = CONTROL_DCMD;
            } else if (s_state.primary_host_configured && event->topic_len == strlen(s_state.topic_state) &&
                       memcmp(event->topic, s_state.topic_state, event->topic_len) == 0) {
                kind = CONTROL_STATE;
            }
        }
        if (!sparkplug_append_fragment(message, kind, event->total_data_len, event->current_data_offset,
                                       event->data, event->data_len)) {
            return;
        }
        if (message->kind == CONTROL_NCMD) {
            sparkplug_node_ncmd_t decoded = {0};
            if (sparkplug_node_decode_ncmd(message->data, message->used, &decoded) != ESP_OK ||
                !decoded.rebirth_requested) {
                return;
            }
            cmd.type = SPARKPLUG_SESSION_CMD_MQTT_REBIRTH_REQUEST;
        } else if (message->kind == CONTROL_DCMD) {
            sparkplug_device_dcmd_t decoded;
            if (sparkplug_node_decode_dcmd(message->data, message->used, &decoded) != ESP_OK ||
                !decoded.has_reporting_enabled) {
                return;
            }
            cmd.type = SPARKPLUG_SESSION_CMD_MQTT_DEVICE_REPORTING;
            cmd.enabled = decoded.reporting_enabled;
        } else if (sparkplug_decode_state(message->data, message->used, &cmd.host)) {
            cmd.type = SPARKPLUG_SESSION_CMD_PRIMARY_HOST_STATE;
        } else {
            return;
        }
        break;
    }
    default:
        return;
    }

    if (!sparkplug_session_queue_command(&cmd, 0)) {
        // The worker may have drained the queue since the failed send. Wake it in that case.
        s_state.overflow = true;
        (void)sparkplug_session_queue_command(&cmd, 0);
    }
}

esp_err_t sparkplug_session_init(void)
{
    if (s_state.initialized) {
        return ESP_OK;
    }

    s_state.broker_count = 0;
    for (size_t i = 0; i < APP_CONFIG_MAX_BROKERS; ++i) {
        const char *uri = app_config_get()->sparkplug.broker_uris[i];
        if (uri) {
            if (!*uri || i != s_state.broker_count) {
                return ESP_ERR_INVALID_ARG;
            }
            s_state.broker_count++;
        }
    }
    if (!s_state.broker_count) {
        return ESP_ERR_INVALID_ARG;
    }
    ESP_RETURN_ON_ERROR(sparkplug_session_prepare_topics(), TAG, "failed to build Sparkplug topics");
    if (esp_reset_reason() == ESP_RST_SW &&
        strncmp(s_restart.topic, s_state.topic_ndeath, sizeof(s_restart.topic)) == 0) {
        s_state.next_bdseq = s_restart.next_bdseq;
    }
    s_restart.topic[0] = '\0';
    s_state.generation = 1;
    s_state.queue = xQueueCreate(SPARKPLUG_SESSION_QUEUE_LEN, sizeof(sparkplug_session_cmd_t));
    if (s_state.queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(sparkplug_session_task,
                    "sparkplug_session",
                    SPARKPLUG_SESSION_TASK_STACK_SIZE,
                    NULL,
                    SPARKPLUG_SESSION_TASK_PRIORITY,
                    &s_state.task) != pdPASS) {
        vQueueDelete(s_state.queue);
        s_state.queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_state.initialized = true;
    s_state.reporting_enabled = true;
    s_state.disconnect_sim_enabled = true;
    memset(&s_state.status_snapshot, 0, sizeof(s_state.status_snapshot));
    sparkplug_session_set_last_message("");
    sparkplug_session_refresh_status();
    return ESP_OK;
}

esp_err_t sparkplug_session_start(void)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_START,
    };

    ESP_RETURN_ON_ERROR(sparkplug_session_init(), TAG, "failed to initialize session");
    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_request_restart(void)
{
    sparkplug_session_cmd_t cmd = {.type = SPARKPLUG_SESSION_CMD_RESTART};
    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_stop(void)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_STOP,
    };

    if (!s_state.initialized) {
        return ESP_OK;
    }

    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_submit_temperature(const sensor_tmp36_reading_t *reading, int64_t sample_time_ms)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_SENSOR_SAMPLE,
        .sample_time_ms = sample_time_ms,
    };

    if (reading == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_state.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    cmd.reading = *reading;
    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_request_publish(void)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_FORCE_PUBLISH,
    };

    if (!s_state.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_request_rebirth(void)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_FORCE_REBIRTH,
    };

    if (!s_state.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_set_disconnect_sim_enabled(bool enabled)
{
    sparkplug_session_cmd_t cmd = {
        .type = SPARKPLUG_SESSION_CMD_SET_DISCONNECT_SIM_ENABLED,
        .enabled = enabled,
    };

    if (!s_state.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    return sparkplug_session_queue_command(&cmd, pdMS_TO_TICKS(100)) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t sparkplug_session_set_status_callback(sparkplug_session_status_callback_t callback, void *ctx)
{
    sparkplug_session_status_t status_snapshot = {0};

    portENTER_CRITICAL(&s_status_lock);
    s_state.status_callback = callback;
    s_state.status_callback_ctx = ctx;
    status_snapshot = s_state.status_snapshot;
    portEXIT_CRITICAL(&s_status_lock);

    if (callback != NULL) {
        callback(&status_snapshot, ctx);
    }

    return ESP_OK;
}

esp_err_t sparkplug_session_get_status(sparkplug_session_status_t *status)
{
    if (status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(status, 0, sizeof(*status));
    portENTER_CRITICAL(&s_status_lock);
    *status = s_state.status_snapshot;
    portEXIT_CRITICAL(&s_status_lock);
    return ESP_OK;
}

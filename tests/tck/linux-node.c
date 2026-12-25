// SPDX-License-Identifier: Apache-2.0
#include "linux-types.h"
#include <mosquitto.h>
#include <time.h>
#include <signal.h>
#include <stdlib.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "%s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
#define esp_err_to_name(x) ((x) == -1 ? "ESP_FAIL" : "ESP error")
static int64_t micros(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t))
        abort();
    return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}
#define esp_timer_get_time() micros(CLOCK_MONOTONIC)
#define time_sync_now_ms() (micros(CLOCK_REALTIME) / 1000)
#define esp_restart() abort()
#define ESP_EVENT_ANY_ID -1
#define esp_mqtt_client_get_transport(c, s) NULL
#define esp_mqtt_client_destroy mosquitto_destroy
#define xQueueSend(q, c, t) enqueue(c)
#define xQueueReceive(q, c, t) receive(c, t)
static int enqueue(const void *cmd);
static int receive(void *cmd, TickType_t timeout);
typedef void (*handler_t)(void *, esp_event_base_t, int32_t, void *);
static void *esp_mqtt_client_init(const esp_mqtt_client_config_t *cfg);
static int esp_mqtt_client_register_event(void *, int, handler_t, void *);
static int esp_mqtt_client_start(void *);
static int esp_mqtt_client_stop(void *);
static int esp_mqtt5_client_set_disconnect_property(void *, const esp_mqtt5_disconnect_property_config_t *);
static int esp_mqtt_client_publish(void *, const char *, const char *, int, int, int);
static int esp_mqtt_client_subscribe(void *, const char *, int);
const uint8_t cert[] asm("_binary_ca_chain_cert_pem_start") = {0};
#include "sparkplug_session.c"
int __real_esp_transport_write(void *t, const char *d, int len, int timeout) { abort(); }

static int port, keepalive;
static uint8_t disconnect_reason;
static int sequence_fd;
// Save the next sequence before processing traffic. SIGKILL cannot run a shutdown hook.
static void record_connect(void)
{
    if (connect_sent)
        return;
    uint8_t next = s_state.next_bdseq + 1;
    if (pwrite(sequence_fd, &next, 1, 0) != 1 || fdatasync(sequence_fd)) {
        perror("save bdSeq");
        exit(1);
    }
    connect_sent = true;
}
static handler_t handler;
static bool lost, stopping;
static volatile sig_atomic_t quit;
static void interrupt(int sig) { quit = 1; }
static void disconnected(struct mosquitto *m, void *u, int rc)
{
    if (lost || !rc)
        return;
    lost = true;
    fprintf(stderr, "Disconnected: %s\n", mosquitto_strerror(rc));
    handler(NULL, NULL, MQTT_EVENT_DISCONNECTED, &(Event){.client = m});
}
static void connected(struct mosquitto *m, void *u, int rc)
{
    record_connect();
    fprintf(stderr, "CONNACK: %s\n", config.sparkplug.mqtt5 ? mosquitto_reason_string(rc) : mosquitto_connack_string(rc));
    if (rc)
        disconnected(m, u, MOSQ_ERR_CONN_REFUSED);
    else
        handler(NULL, NULL, MQTT_EVENT_CONNECTED, &(Event){.client = m});
}
static void subscribed(struct mosquitto *m, void *u, int mid, int n, const int *grant)
{
    char qos = n == 1 ? grant[0] : -1;
    fprintf(stderr, "SUBACK %d qos=%d\n", mid, (unsigned char)qos);
    handler(NULL, NULL, MQTT_EVENT_SUBSCRIBED,
            &(Event){.client = m, .msg_id = mid, .data = &qos, .data_len = n});
}
static void message(struct mosquitto *m, void *u, const struct mosquitto_message *msg)
{
    fprintf(stderr, "RX %s (%d bytes)\n", msg->topic, msg->payloadlen);
    handler(NULL, NULL, MQTT_EVENT_DATA,
            &(Event){.client = m,
                     .topic = msg->topic,
                     .topic_len = strlen(msg->topic),
                     .data = msg->payload,
                     .data_len = msg->payloadlen,
                     .total_data_len = msg->payloadlen});
}
static void *esp_mqtt_client_init(const esp_mqtt_client_config_t *cfg)
{
    if (sscanf(cfg->broker.address.uri, "mqtt://127.0.0.1:%d", &port) != 1)
        return NULL;
    struct mosquitto *m = mosquitto_new(config.sparkplug.node_id, !cfg->session.disable_clean_session, NULL);
    if (!m)
        return NULL;
    const typeof(cfg->session.last_will) *w = &cfg->session.last_will;
    if (mosquitto_int_option(m, MOSQ_OPT_PROTOCOL_VERSION, cfg->session.protocol_ver) ||
        mosquitto_will_set(m, w->topic, w->msg_len, w->msg, w->qos, w->retain)) {
        mosquitto_destroy(m);
        return NULL;
    }
    keepalive = cfg->session.keepalive;
    disconnect_reason = 0;
    lost = false;
    return m;
}
static int esp_mqtt_client_register_event(void *m, int id, handler_t fn, void *arg)
{
    handler = fn;
    mosquitto_connect_callback_set(m, connected);
    mosquitto_disconnect_callback_set(m, disconnected);
    mosquitto_subscribe_callback_set(m, subscribed);
    mosquitto_message_callback_set(m, message);
    return ESP_OK;
}
static int esp_mqtt_client_start(void *m)
{
    handler(NULL, NULL, MQTT_EVENT_BEFORE_CONNECT, &(Event){.client = m});
    int rc = mosquitto_connect(m, "127.0.0.1", port, keepalive);
    if (rc) {
        fprintf(stderr, "Connect: %s\n", mosquitto_strerror(rc));
        return ESP_FAIL;
    }
    if (!mosquitto_want_write(m))
        record_connect();
    return ESP_OK;
}
static int esp_mqtt5_client_set_disconnect_property(void *m, const esp_mqtt5_disconnect_property_config_t *properties)
{
    disconnect_reason = properties->disconnect_reason;
    return ESP_OK;
}
static int esp_mqtt_client_stop(void *m)
{
    if (preserve_will)
        return ESP_OK; // destroy closes TCP without DISCONNECT
    int rc = config.sparkplug.mqtt5 ? mosquitto_disconnect_v5(m, disconnect_reason, NULL) : mosquitto_disconnect(m);
    if (rc || mosquitto_want_write(m)) {
        fprintf(stderr, "DISCONNECT not flushed\n");
        return ESP_FAIL;
    }
    return ESP_OK;
}
static int esp_mqtt_client_publish(void *m, const char *topic, const char *data, int len, int qos, int retain)
{
    int mid;
    return mosquitto_publish(m, &mid, topic, len, data, qos, retain) ? -1 : mid;
}
static int esp_mqtt_client_subscribe(void *m, const char *topic, int qos)
{
    int mid;
    return mosquitto_subscribe(m, &mid, topic, qos) ? -1 : mid;
}

// Run the session task and MQTT callbacks cooperatively on the same thread.
static sparkplug_session_cmd_t queue[SPARKPLUG_SESSION_QUEUE_LEN];
static unsigned head, count;
static int enqueue(const void *cmd)
{
    if (count == SPARKPLUG_SESSION_QUEUE_LEN)
        return 0;
    memcpy(&queue[(head + count++) % SPARKPLUG_SESSION_QUEUE_LEN], cmd, sizeof(queue[0]));
    return pdTRUE;
}
static int receive(void *cmd, TickType_t timeout)
{
    static int64_t next;
    if (!count) {
        if (stopping) {
            mosquitto_lib_cleanup();
            exit(0);
        }
        int64_t now = sparkplug_session_monotonic_ms();
        if (quit) {
            if (sparkplug_session_stop() != ESP_OK)
                abort();
            stopping = true;
        } else if (now >= next) {
            sensor_tmp36_reading_t sample = {.valid = true, .temperature_c = 22 + 2 * sin(now * 0.00031)};
            if (sparkplug_session_submit_temperature(&sample, time_sync_now_ms()) != ESP_OK)
                abort();
            next = next && now - next < 1000 ? next + 1000 : now + 1000;
        } else {
            int wait = timeout < 50 ? timeout : 50;
            if (next - now < wait)
                wait = next - now;
            if (s_state.client) {
                int rc = mosquitto_loop(s_state.client, wait, 1);
                if (!rc && !mosquitto_want_write(s_state.client))
                    record_connect();
                if (rc)
                    disconnected(s_state.client, NULL, rc);
            } else
                poll(NULL, 0, wait);
        }
    }
    if (!count)
        return 0;
    memcpy(cmd, &queue[head], sizeof(queue[0]));
    head = (head + 1) % SPARKPLUG_SESSION_QUEUE_LEN;
    count--;
    return pdTRUE;
}
int main(int argc, char **argv)
{
    bool mqtt5 = argc > 1 && !strcmp(argv[1], "--mqtt5");
    if (mqtt5) {
        argv++;
        argc--;
    }
    if (argc > 5)
        return 2;
    config.sparkplug = (app_config_sparkplug_t){.group_id = "home",
                                                .mqtt5 = mqtt5,
                                                .node_id = argc >= 3 ? argv[2] : "sensor",
                                                .primary_host_id = argc == 5 ? argv[4] : NULL,
                                                .complex_metrics = argc >= 4,
                                                .device_id = argc >= 4 ? argv[3] : NULL};
    char uris[APP_CONFIG_MAX_BROKERS][32];
    const char *ports = argc >= 2 ? argv[1] : "1883";
    const char *p = ports;
    int first_port = 0;
    for (size_t i = 0; ; ++i) {
        if (i == APP_CONFIG_MAX_BROKERS || *p < '0' || *p > '9')
            return 2;
        char *end;
        long n = strtol(p, &end, 10);
        if ((*end && *end != ',') || n < 1 || n > 65535)
            return 2;
        if (!i)
            first_port = n;
        snprintf(uris[i], sizeof(uris[i]), "mqtt://127.0.0.1:%ld", n);
        config.sparkplug.broker_uris[i] = uris[i];
        if (!*end)
            break;
        p = end + 1;
    }
    config.temperature.publish_deadband_c = 0.2f;
    char filename[128];
    if (sparkplug_session_prepare_topics() != ESP_OK)
        return 2;
    snprintf(filename, sizeof(filename), ".bdseq-%d-%s", first_port, config.sparkplug.node_id);
    sequence_fd = open(filename, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (sequence_fd < 0 || flock(sequence_fd, LOCK_EX | LOCK_NB)) {
        perror("lock bdSeq");
        return 1;
    }
    uint8_t bytes[2];
    ssize_t len = read(sequence_fd, bytes, sizeof(bytes));
    if (len < 0 || len > 1) {
        fprintf(stderr, "invalid bdSeq file\n");
        return 1;
    }
    if (len == 1) {
        memcpy(s_restart.topic, s_state.topic_ndeath, sizeof(s_restart.topic));
        s_restart.next_bdseq = bytes[0];
    }
    fprintf(stderr, "home/%s primary=%s ports=%s\n", config.sparkplug.node_id,
            config.sparkplug.primary_host_id ?: "none", ports);
    signal(SIGINT, interrupt);
    signal(SIGTERM, interrupt);
    signal(SIGPIPE, SIG_IGN);
    if (mosquitto_lib_init() || sparkplug_session_init() ||
        sparkplug_session_set_disconnect_sim_enabled(false) || sparkplug_session_start())
        return 1;
    sparkplug_session_task(NULL);
}

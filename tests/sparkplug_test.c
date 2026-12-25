/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <string.h>

#include "pb_decode.h"
#include "sparkplug_control.h"
#include "sparkplug_node_internal.h"

typedef struct {
    size_t count;
    uint64_t timestamps[4];
    uint64_t aliases[4];
} metric_times_t;

static bool read_time(pb_istream_t *stream, const pb_field_t *field, void **arg)
{
    (void)field;
    metric_times_t *times = *arg;
    org_eclipse_tahu_protobuf_Payload_Metric metric = org_eclipse_tahu_protobuf_Payload_Metric_init_zero;
    assert(pb_decode(stream, org_eclipse_tahu_protobuf_Payload_Metric_fields, &metric));
    assert(metric.has_timestamp && times->count < 4);
    times->aliases[times->count] = metric.has_alias ? metric.alias : 0;
    times->timestamps[times->count++] = metric.timestamp;
    return true;
}

static metric_times_t read_times(const uint8_t *data, size_t size, uint64_t sent)
{
    metric_times_t times = {0};
    pb_istream_t stream = pb_istream_from_buffer(data, size);
    org_eclipse_tahu_protobuf_Payload message = org_eclipse_tahu_protobuf_Payload_init_zero;
    message.metrics.funcs.decode = read_time;
    message.metrics.arg = &times;
    assert(pb_decode(&stream, org_eclipse_tahu_protobuf_Payload_fields, &message));
    assert(message.has_timestamp && message.timestamp == sent);
    return times;
}

static void test_timestamps(void)
{
    uint8_t buffer[256];
    size_t size;
    sparkplug_node_birth_payload_t birth = {.timestamp_ms = 1700000000000ULL, .bdseq = 255};
    assert(sparkplug_node_encode_nbirth(&birth, buffer, sizeof(buffer), &size) == ESP_OK);
    metric_times_t times = read_times(buffer, size, birth.timestamp_ms);
    assert(times.count == 4);
    for (size_t i = 0; i < times.count; i++) {
        assert(times.timestamps[i] == birth.timestamp_ms);
    }

    sparkplug_node_data_payload_t data = {.timestamp_ms = birth.timestamp_ms + 5000, .seq = 1};
    assert(sparkplug_node_encode_sample(&data, DATA_BOTH, birth.timestamp_ms, buffer, sizeof(buffer), &size) == ESP_OK);
    times = read_times(buffer, size, data.timestamp_ms);
    assert(times.count == 2);
    assert(times.timestamps[0] == birth.timestamp_ms && times.timestamps[1] == data.timestamp_ms);
}

static void test_report_by_exception(void)
{
    uint8_t buffer[256];
    size_t size;
    sparkplug_node_data_payload_t sample = {.temperature_c = 20, .synthetic_sinewave = 50};
    assert(!sparkplug_node_changed_fields(&sample, 20, 50, 0, false));
    assert(sparkplug_node_encode_sample(&sample, 0, 0, buffer, sizeof(buffer), &size) == ESP_ERR_INVALID_ARG);
    for (int i = 1; i <= 65; i++) {
        sample.timestamp_ms = i * 1000;
        float previous = sample.synthetic_sinewave;
        sample.synthetic_sinewave = i % 2 ? 55 : 50;
        sparkplug_data_fields_t fields = sparkplug_node_changed_fields(&sample, 20, previous, 0.2f, false);
        assert(fields == DATA_SINEWAVE);
        assert(sparkplug_node_encode_sample(&sample, fields, 5, buffer, sizeof(buffer), &size) == ESP_OK);
        metric_times_t times = read_times(buffer, size, sample.timestamp_ms);
        assert(times.count == 1 && times.aliases[0] == 3 && times.timestamps[0] == sample.timestamp_ms);
    }
    sample.temperature_c = 20.125f;
    assert(!sparkplug_node_changed_fields(&sample, 20, 55, 0.25f, false));
    assert(sparkplug_node_changed_fields(&sample, 20, 50, 0.25f, false) == DATA_SINEWAVE);
    sample.temperature_c = 20.25f;
    sparkplug_data_fields_t fields = sparkplug_node_changed_fields(&sample, 20, 55, 0.25f, false);
    assert(fields == DATA_TEMPERATURE);
    assert(sparkplug_node_encode_sample(&sample, fields, 5, buffer, sizeof(buffer), &size) == ESP_OK);
    metric_times_t times = read_times(buffer, size, sample.timestamp_ms);
    assert(times.count == 1 && times.aliases[0] == 2 && times.timestamps[0] == 5);
    assert(sparkplug_node_changed_fields(&sample, 21, 50, 0.25f, false) == DATA_BOTH);
    assert(sparkplug_node_changed_fields(&sample, 20.25f, 55, 0.25f, true) == DATA_BOTH);
}

static void test_topic_ids(void)
{
    char topic[64];
    sparkplug_node_topic_config_t config = {.group_id = "工場", .node_id = "café"};
    assert(sparkplug_node_build_topic(&config, SPARKPLUG_NODE_TOPIC_NCMD, topic, sizeof(topic)) == ESP_OK);
    assert(!strcmp(topic, "spBv1.0/工場/NCMD/café"));
    assert(sparkplug_node_build_topic(&config, SPARKPLUG_NODE_TOPIC_NCMD, topic, 8) == ESP_ERR_INVALID_SIZE);
    assert(sparkplug_node_build_state_topic("主機", topic, sizeof(topic)) == ESP_OK);
    assert(!strcmp(topic, "spBv1.0/STATE/主機"));
    const char *invalid[] = {NULL, "", "g+", "a/b", "#", "\x80", "\xc0\xaf", "\xed\xa0\x80",
                             "\xf4\x90\x80\x80", "\xe2\x82"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        config.group_id = invalid[i];
        config.node_id = "node";
        assert(sparkplug_node_build_topic(&config, SPARKPLUG_NODE_TOPIC_NCMD, topic, sizeof(topic)) == ESP_ERR_INVALID_ARG);
        config.group_id = "group";
        config.node_id = invalid[i];
        assert(sparkplug_node_build_topic(&config, SPARKPLUG_NODE_TOPIC_NCMD, topic, sizeof(topic)) == ESP_ERR_INVALID_ARG);
        assert(sparkplug_node_build_state_topic(invalid[i], topic, sizeof(topic)) == ESP_ERR_INVALID_ARG);
    }
}

static void test_rebirth(void)
{
    // Wire-format fixtures include embedded NULs and repeated fields.
#define NAME "\x0a\x14Node Control/Rebirth"
#define TRUE_VALUE "\x70\x01"
#define CHECK_NCMD(bytes, expected) do { \
    sparkplug_node_ncmd_t cmd; \
    assert(sparkplug_node_decode_ncmd((const uint8_t *)(bytes), sizeof(bytes) - 1, &cmd) == ESP_OK); \
    assert(cmd.rebirth_requested == (expected)); \
} while (0)
    CHECK_NCMD("\x12\x18" NAME TRUE_VALUE, true);
    CHECK_NCMD("\x12\x1a" NAME "\x20\x0b" TRUE_VALUE, true);
    CHECK_NCMD("\x12\x04\x10\x01" TRUE_VALUE, false); // Alias only
    CHECK_NCMD("\x12\x1a" NAME "\x10\x02" TRUE_VALUE, false);
    CHECK_NCMD("\x12\x1a" NAME "\x20\x09" TRUE_VALUE, false); // Float datatype
    CHECK_NCMD("\x12\x1a" NAME "\x38\x01" TRUE_VALUE, false); // Null
    CHECK_NCMD("\x12\x18" NAME "\x50\x01", false); // Integer one
    CHECK_NCMD("\x12\x18" NAME "\x70\x00", false);
    CHECK_NCMD("\x12\x1a" NAME "\x70\x00" TRUE_VALUE, false);
    CHECK_NCMD("\x12\x18" NAME TRUE_VALUE "\x12\x18" NAME "\x70\x00", false);
    CHECK_NCMD("\x12\x19\x0a\x15Node Control/Rebirth\x00" TRUE_VALUE, false);
#undef CHECK_NCMD
#undef TRUE_VALUE
#undef NAME
}

static void test_control_messages(void)
{
    sparkplug_host_state_t state;
    sparkplug_control_t message = {0};
    const char json[] = "{\"timestamp\":1700000000001,\r\n\"online\" :\tfalse} ";
    size_t length = strlen(json);
    for (size_t i = 1; i < length; i++) {
        assert(!sparkplug_append_fragment(&message, CONTROL_STATE, length, 0, json, i));
        assert(sparkplug_append_fragment(&message, CONTROL_NONE, length, i, json + i, length - i));
        assert(message.kind == CONTROL_STATE);
        assert(sparkplug_decode_state(message.data, message.used, &state));
        assert(!state.online && state.timestamp == 1700000000001LL);
    }
    const char *invalid[] = {
        "{\"online\":trueINVALID,\"timestamp\":1}", "{\"online\":true,\"timestamp\":12.3}",
        "{\"online\":true,\"timestamp\":9223372036854775808}", "{\"online\":true,\"timestamp\":01}",
        "{\"online\":true,\"timestamp\":1}x", "{\"online\":true,\"timestamp\":1,\"online\":false}",
        "{\"online\":false,\"timestamp\":", "{\"online\" \"timestamp\":1,\"online\":true}",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        assert(!sparkplug_decode_state((const uint8_t *)invalid[i], strlen(invalid[i]), &state));
    }
    assert(!sparkplug_append_fragment(&message, CONTROL_NCMD, sizeof(message.data) + 1, 0, json, 1));
    assert(!sparkplug_append_fragment(&message, CONTROL_NCMD, 4, 0, json, 1));
    assert(!sparkplug_append_fragment(&message, CONTROL_NONE, 4, 2, json, 2));
    const char command[] = "\x12\x18\x0a\x14Node Control/Rebirth\x70\x01";
    length = sizeof(command) - 1;
    assert(!sparkplug_append_fragment(&message, CONTROL_NCMD, length, 0, command, 12));
    assert(sparkplug_append_fragment(&message, CONTROL_NONE, length, 12, command + 12, length - 12));
    sparkplug_node_ncmd_t decoded;
    assert(sparkplug_node_decode_ncmd(message.data, message.used, &decoded) == ESP_OK);
    assert(decoded.rebirth_requested);
}

int main(void)
{
    test_timestamps();
    test_report_by_exception();
    test_topic_ids();
    test_rebirth();
    test_control_messages();
}

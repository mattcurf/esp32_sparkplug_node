/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <string.h>

#include "pb_decode.h"
#include "sparkplug_control.h"
#include "sparkplug_node_internal.h"

typedef struct {
    size_t count;
    uint64_t timestamps[4];
} metric_times_t;

static bool read_time(pb_istream_t *stream, const pb_field_t *field, void **arg)
{
    (void)field;
    metric_times_t *times = *arg;
    org_eclipse_tahu_protobuf_Payload_Metric metric = org_eclipse_tahu_protobuf_Payload_Metric_init_zero;
    assert(pb_decode(stream, org_eclipse_tahu_protobuf_Payload_Metric_fields, &metric));
    assert(metric.has_timestamp && times->count < 4);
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
    assert(sparkplug_node_encode_sample(&data, birth.timestamp_ms, buffer, sizeof(buffer), &size) == ESP_OK);
    times = read_times(buffer, size, data.timestamp_ms);
    assert(times.count == 2);
    assert(times.timestamps[0] == birth.timestamp_ms && times.timestamps[1] == data.timestamp_ms);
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
    test_control_messages();
}

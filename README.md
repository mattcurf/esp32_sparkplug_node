[![Build](https://github.com/mattcurf/esp32_sparkplug/actions/workflows/build.yml/badge.svg)](https://github.com/mattcurf/esp32_sparkplug/actions/workflows/build.yml)

# Sparkplug B ESP32 Temperature Node
ESP-IDF firmware for a classic ESP32 Sparkplug B node that reads a TMP36 on `GPIO32` / `ADC1_CHANNEL_4`, converts the reading to Celsius, and publishes Sparkplug B protobuf payloads over MQTT alongside a synthetic sinewave metric.

For more information about Eclipse Sparkplug B, see https://github.com/eclipse-sparkplug/sparkplug  (Sparkplug®, Sparkplug Compatible, and the Sparkplug Logo are trademarks of the Eclipse Foundation.)

## Project Notes
This repo is a quick, fun embedded project of mine, not a polished production firmware baseline!
- expect some shortcuts and simplifications that keep the code easy to read and easy to hack on
- do not treat it as a definitive reference for ESP32 architecture, security hardening, fleet provisioning, or long-term maintainability best practices
- if you want to build something production-facing from it, plan to review the configuration, credential handling, dependency licensing, observability, testing, and operational failure paths carefully

## License Notes
The original project code in this repository is licensed under Apache 2.0. This repository also includes third-party code under other licenses, so the repo should be treated as mixed-license rather than "everything is Apache-2.0".

- see `LICENSE.txt` for the project license covering the original code in this repository
- see `THIRD_PARTY_NOTICES.md` for vendored and managed dependency license notes
- do not assume the vendored Sparkplug schema or nanopb runtime files are covered by Apache 2.0

## Implemented Scope
- `app_config`: fixed compile-time constants for Wi-Fi, MQTT, Sparkplug, ADC, and publish policy
- `sensor_tmp36`: ADC oneshot init, calibration, 32-sample averaging, millivolt conversion, Celsius conversion, and cached reading snapshots
- `wifi_manager`: station init/start, reconnect handling, and status queries
- `time_sync`: SNTP startup, valid-time gating, and time status queries
- `sparkplug_node`: vendored Sparkplug schema + nanopb runtime, topic building, payload encode/decode, MQTT session ownership, birth/death lifecycle, rebirth handling, publish policy, optional Primary Host Application (`PHID`) wait, and periodic disconnect simulation for Primary host death handling
- `app_console`: UART REPL with runtime diagnostics and manual publish/rebirth actions
- `app_main`: startup ordering, top-level wiring, and MQTT connection status LED updates

## Fixed Runtime Inputs
- Target: `esp32`
- Sensor: `TMP36` on `GPIO32` / `ADC1_CHANNEL_4`
- MQTT status LED default: `GPIO2`, active-high
- Broker default: `mqtt://broker.example.com:1883`
- Sparkplug group ID: `home`
- Sparkplug node ID: generated as `node-xxxxxxxx` on first boot and stored in NVS unless configured explicitly
- Publish unit: `Celsius`

## Local Configuration
Before flashing real hardware, update the placeholder connection settings in [components/app_config/app_config.c](components/app_config/app_config.c):

- set `.wifi.ssid` to your Wi-Fi network name
- set `.wifi.password` to your Wi-Fi password
- set `.sparkplug.broker_uris` to an ordered list of one to eight broker URIs, for example `.broker_uris = {"mqtt://a.example.com:1883", "mqtt://b.example.com:1883"}`
- if your broker requires authentication, set `.sparkplug.username` and `.sparkplug.password`
- if your broker does not require authentication, leave `.sparkplug.username` and `.sparkplug.password` as `NULL`
- if your board uses a different LED pin or LED polarity, update `.status_led.gpio_num` and `.status_led.active_high`
- to enable Primary Host Application wait, set `.sparkplug.primary_host_id` to the host application ID (for example `"scada_host"`); leave it as `NULL` to publish NBIRTH immediately without waiting for a host

MQTT 3.1.1 is the default. To use MQTT 5, run `idf.py menuconfig`, enable **Component config → ESP-MQTT Configurations → Enable MQTT protocol 5.0** (`CONFIG_MQTT_PROTOCOL_5=y`), save and rebuild. This selects MQTT 5 for the node; the broker must support it. The node uses Clean Start with zero Session Expiry (the MQTT 5 default when omitted).

Group, node and configured Primary Host IDs must be nonempty UTF-8 strings without `+`, `/` or `#`. The firmware rejects invalid IDs and topics longer than 63 bytes at session initialization. Ensure each `group_id/node_id` pair is unique across your MQTT infrastructure. The node cannot check deployment-wide uniqueness; verify generated IDs and avoid cloning a provisioned NVS partition onto other boards.

For TLS brokers, use an `mqtts://` endpoint such as `mqtts://broker-host-or-ip:8883` and replace the embedded CA chain in [components/sparkplug_node/certs/ca-chain.cert.pem](components/sparkplug_node/certs/ca-chain.cert.pem) with the PEM chain that signs your broker certificate. All brokers share credentials, CA chain and protocol version.

The repository intentionally ships with placeholders for Wi-Fi and MQTT connection details so it can be published safely as open source.

The status LED is driven from the connection state:

- off while booting or whenever Wi-Fi does not yet have an IP address
- brief pulse every `0.5 s` while Wi-Fi is up but MQTT is not yet connected
- slow blink (`1 s` on / `1 s` off) while MQTT is connected but waiting for a configured Primary Host to come online
- solid on while the node is connected to the MQTT broker and the Primary Host is online (or no Primary Host is configured)

## Published Metrics
The node publishes these Sparkplug metrics:

- `bdSeq`
- `Node Control/Rebirth` by name, without an alias
- `temperature_c` with alias `2`
- `synthetic_sinewave` with alias `3`

`NBIRTH` establishes the current values. Each subsequent sample reports only changes in `NDATA`. Temperature must change by at least `.temperature.publish_deadband_c` (default `0.2 °C`) from its last published value. The `0..100` synthetic sine wave has a 20-second period and normally changes every second, so a steady temperature produces sine-only messages. If neither metric qualifies, the node sends nothing. The console `publish` command explicitly sends both values in an active session.

The default `.temperature.max_publish_interval_ms` of zero disables periodic refresh. A nonzero interval forces both values on the first sample after that much time without a publication.

## Sparkplug Topics
With the default group, the firmware uses these topics:

- `spBv1.0/home/NBIRTH/<node_id>`
- `spBv1.0/home/NDATA/<node_id>`
- `spBv1.0/home/NDEATH/<node_id>`
- subscribes to `spBv1.0/home/NCMD/<node_id>`
- subscribes to `spBv1.0/STATE/<primary_host_id>` when a Primary Host is configured

Implemented message types:

- `NBIRTH`
- `NDATA`
- `NDEATH`
- `NCMD` rebirth requires the exact name `Node Control/Rebirth`, no alias and a Boolean value of `true`. Omit the datatype or specify `Boolean`. Null, historical and conflicting rebirth commands are ignored.

## Optional TMP36 device

Leave `.sparkplug.device_id = NULL` for node-only operation (the default). Set it to `"dev"` in `components/app_config/app_config.c` to expose one logical device backed by the same TMP36. The device ID follows the same validation rules as the node ID, and the complete topic must fit in 63 bytes.

The node subscribes to `spBv1.0/home/DCMD/<node_id>/dev` and waits for its QoS 1 grant alongside the other required subscriptions. On connection and every node rebirth, it sends `NBIRTH` (seq 0) followed by `DBIRTH` (seq 1) before any data. Device publications use `spBv1.0/home/<DBIRTH|DDATA|DDEATH>/<node_id>/dev`, QoS 0, no retain, and the same wrapping 0–255 sequence as node data. An intentional shutdown of an active session sends `DDEATH` before `NDEATH`; on connection loss the broker's `NDEATH` Will covers both.

`DBIRTH` declares two metrics:

- `temperature_f` (Float, alias `4`) converts the sample to Fahrenheit. `DDATA` follows the node's temperature deadband and forced publishes, not sine-only updates.
- `reporting_enabled` (Boolean, alias `5`) starts true. Send a Boolean `DCMD` by name or alias to pause or resume device temperature updates without affecting node data. A change produces `DDATA` with the new setting and, when resuming, the latest temperature. The setting survives rebirth and reconnect but resets on reboot. Null, historical, mistyped and conflicting writes are ignored.

### Optional complex device metrics

For firmware, set both `.device_id = "dev"` and `.complex_metrics = true` in the `sparkplug` initializer in `components/app_config/app_config.c` and rebuild. The default is off. A node without a device always publishes only scalar metrics. The Linux runner enables this profile whenever a device ID is supplied, e.g. `build/tck/linux-node 1883 lab dev`.

- Each `NBIRTH` adds the `TMP36` Template definition (version `1.0`). `DBIRTH` adds `sensor` (alias `6`), a complete instance with `temperature_c` (Float), `reporting_enabled` (Boolean), and a Float `deadband_c` parameter set to the configured publish deadband (definition default `0`).
- `DBIRTH` also adds `sample` (alias `7`), a one-row DataSet with `sample_ms` (UInt64, Unix milliseconds at acquisition) and `temperature_c` (Float). Each reported temperature replaces the row.
- `DDATA` uses the birth aliases and datatypes. Merge named Template members into the last instance: ordinary samples update temperature only, pausing updates only the reporting flag and omits the DataSet, and resuming sends both members and the latest row. The new metrics are read-only. Use the existing `reporting_enabled` scalar for commands. No extra messages or sequence numbers are needed.

## Linux TCK runner

Install `libmosquitto-dev` (1.6 or newer) on Linux. Run `tests/tck/build.sh` from the repository root. To check both protocol versions with a loopback peer and no TCK, run `python3 tests/tck/test_mqtt.py`. For TCK runs, start the Eclipse Sparkplug 3.0.0 TCK broker on the same machine.

Run `build/tck/linux-node 1883 lab dev host-1` for the primary host test. Use group `home`, node `lab`, device `dev` and host `host-1` in the TCK console. Omit `host-1` for the receive command test, which runs without a primary host. Omit both trailing IDs for a node without a device or primary host.

The runner defaults to MQTT 3.1.1 independently of the firmware configuration. Put `--mqtt5` before the port to use MQTT 5, for example `build/tck/linux-node --mqtt5 1883 lab dev host-1`.

For multiple loopback brokers, replace the port with a comma-separated list: `build/tck/linux-node 1883,1884 lab dev host-1` or `build/tck/linux-node --mqtt5 1883,1884 lab dev host-1`.

Use Ctrl+C for a deliberate shutdown. Keep the same working directory and first port across runs. The runner stores the next `bdSeq` in `.bdseq-<first-port>-<node>` and locks that single file across all broker changes.

The runner uses the firmware session and codec with simulated temperatures, Linux clocks, a single-threaded queue and libmosquitto. It does not test ESP-MQTT, FreeRTOS, the sensor or ESP32 reset behavior.

## Primary Host Application (PHID)

When `.sparkplug.primary_host_id` is set to a non-`NULL` string, the edge node subscribes to the `spBv1.0/STATE/<primary_host_id>` topic after connecting to the MQTT broker and gates its `NBIRTH` until the Primary Host publishes a `STATE` message with `{"online":true, "timestamp":...}`. Per the Sparkplug 3.0 specification:

- The node waits for QoS 1 grants on `NCMD` and the configured `STATE` topic before `NBIRTH`.
- The node validates the `online` Boolean and integer `timestamp`. It ignores older timestamps across reconnects to the same broker, tracking each broker separately.
- A valid offline `STATE` triggers `NDEATH` and a reconnect, even before the first online message.
- Set `primary_host_id` to `NULL` to require only the `NCMD` grant.

With multiple brokers the node starts at the first URI and keeps only one session open. On offline `STATE`, connection loss or startup failure, it closes the current client and tries the next URI after one second, wrapping back to the first. The node allows 15 seconds for connection and then five seconds for subscription grants and, if configured, an online `STATE`. A single broker has no added startup deadline and waits indefinitely for `STATE`. Each new session must pass the birth gates again; `bdSeq` advances across brokers, not separately for each one. A healthy session stays on its current broker even if an earlier one recovers.

The node assembles fragmented control messages up to 4096 bytes. A full MQTT event queue triggers a new session.
On deliberate shutdown (including `restart`), the node publishes `NDEATH` before DISCONNECT. MQTT 5 also requires Disconnect with Will Message (reason `0x04`). Subscribers can receive a second `NDEATH` with the same `bdSeq` from the broker. If the explicit publish or reason setup fails, the node leaves the broker Will active.

The firmware tracks completed MQTT CONNECT writes to advance `bdSeq`, even when the broker sends no CONNACK.
The console restart preserves the next number for the same node. A cold boot starts at zero.
ESP-MQTT does not expose this event. The linker wraps `esp_transport_write` to observe the selected transport and protect the Will during shutdown.

## Disconnect Simulation

By default, the node periodically simulates an ungraceful network loss to exercise Sparkplug B Primary host death handling:

- enabled by default at boot
- disconnects every `3 minutes`
- each disconnect lasts `90 seconds`
- uses a temporary Wi-Fi drop so the MQTT session ends ungracefully and the broker can publish the node death certificate / last will behavior
- after Wi-Fi returns and the station has an IP again, the node reconnects, republishes `NBIRTH`, and resumes normal `NDATA`

This behavior is intended for validation and demo use, not for long-running stable operation.

## Console Commands

The UART console exposes:

- `status`
- `sensor`
- `wifi`
- `time`
- `mqtt`
- `sparkplug`
- `disconnect_sim [status|on|off]`
- `publish`
- `rebirth`
- `restart`

`disconnect_sim` control notes:

- `disconnect_sim` or `disconnect_sim status` shows whether the simulator is enabled and whether a simulated outage is active right now
- `disconnect_sim off` disables future simulated disconnects
- `disconnect_sim on` re-enables the default periodic disconnect behavior

## Pinned ESP-IDF Version

This repo is currently pinned to `ESP-IDF v6.0` for the documented host workflow and GitHub Actions builds.

## Supported Hosts

- Linux
- macOS

## Prerequisites

Install one local ESP-IDF environment and activate it in each shell before building. The recommended path is Espressif Installation Manager CLI, as described in the ESP-IDF setup docs:

- https://idf.espressif.com/
- https://docs.espressif.com/projects/esp-idf/en/v6.0/esp32/get-started/

The build uses the ESP-IDF component manager to pull `espressif/mqtt`, which is required on ESP-IDF 6 because MQTT is no longer provided as a built-in component.

Host tools expected by the wrapper scripts:

- `python3`
- `cmake`
- `ninja`
- `git`
- `idf.py`

Optional but recommended:

- `shellcheck`

If you keep a reusable shell loader such as `~/.esp_idf_env`, the wrapper scripts will try that path automatically when `idf.py` is not already on `PATH`.

## Bootstrap And Preflight

Run the bootstrap wrapper first:

```sh
./scripts/bootstrap.sh
```

The bootstrap script:

- checks that the host is Linux or macOS
- tries to locate or source ESP-IDF from common install paths
- verifies the common build tools are present after the ESP-IDF environment is available
- confirms `idf.py --version` runs successfully
- reports whether `shellcheck` is available

If preflight fails, activate the ESP-IDF environment in the current shell and rerun the script.

If ESP-IDF activation fails with missing tool errors such as `xtensa-esp-elf`, `openocd-esp32`, or `esp32ulp-elf`, install the managed ESP-IDF tools first:

```sh
"$HOME/.espressif/tools/python/v6.0/venv/bin/python" \
  "$HOME/.espressif/v6.0/esp-idf/tools/idf_tools.py" install
```

Then rerun:

```sh
./scripts/bootstrap.sh
```

## Build

Build the firmware with:

```sh
./scripts/build.sh
```

The wrapper builds from the repository root and uses the repo-local build directory at `build/`.

If you need to pass extra global `idf.py` arguments, place them after the wrapper name. Example:

```sh
./scripts/build.sh -v
```

## Flash

Flash the board with:

```sh
./scripts/flash.sh
```

The flash wrapper:

- uses `PORT` when explicitly provided
- otherwise tries to auto-detect a serial device on Linux or macOS
- uses `IDF_BAUD` if set, otherwise defaults to `460800`

Examples:

```sh
PORT=/dev/ttyUSB0 ./scripts/flash.sh
PORT=/dev/cu.usbmodem1101 IDF_BAUD=921600 ./scripts/flash.sh
```

Additional global `idf.py` arguments can also be forwarded:

```sh
PORT=/dev/ttyUSB0 ./scripts/flash.sh -v
```

## Monitor

Open the serial monitor with:

```sh
./scripts/monitor.sh
```

Examples:

```sh
PORT=/dev/ttyUSB0 ./scripts/monitor.sh
PORT=/dev/cu.usbmodem1101 ./scripts/monitor.sh
```

Exit the ESP-IDF monitor with `Ctrl-]`.

## CI

GitHub Actions runs the build on both:

- `ubuntu-latest`
- `macos-latest`

The workflow runs `./scripts/test.sh` with the host C compiler. It then installs ESP-IDF v6.0 and runs the bootstrap and firmware build scripts.

## Validation Status

Validated locally in an ESP-IDF 6.0 environment with:

- `./scripts/bootstrap.sh`
- `./scripts/build.sh`
- `sh -n scripts/bootstrap.sh scripts/build.sh scripts/flash.sh scripts/monitor.sh scripts/common.sh`

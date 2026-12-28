#pragma once
#include "esp_err.h"

// MQTT publish + Home Assistant discovery, the C3 port's equivalent of the
// ESP8266 build's PubSubClient integration. Runs as its own task; esp-mqtt's
// client itself is also event-driven internally, but the periodic state
// publish and the reconnect-on-config-change check need a beat of their own.
//
// Same rule as everywhere else in this port: no shared state. Every publish
// reads a fresh copy via config_get()/net_get_status(),
// and command topics apply changes through the same http_apply_config_json()
// the REST API uses, so there is exactly one place that interprets a config
// JSON blob.

#ifdef __cplusplus
extern "C" {
#endif

// No-ops (successfully) if mqtt_host is empty -- a clock with no broker
// configured is still a clock, same principle as net_init().
esp_err_t mqtt_init(void);

// For /api/state's "mqttConnected". False when no broker is configured.
bool mqtt_is_connected(void);

#ifdef __cplusplus
}
#endif

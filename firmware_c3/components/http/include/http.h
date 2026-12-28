#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "cJSON.h"

// REST API, the C3 port's equivalent of the ESP8266 build's ESPAsyncWebServer
// routes. Built on esp_http_server, which already runs its own task(s) and
// dispatches each connection independently -- so unlike the display/net
// components there is no task created here for the caller to manage.
//
// Every handler goes through config_get()/net_get_status()/etc rather than
// touching any shared state directly, same rule as the rest of this port.

#ifdef __cplusplus
extern "C" {
#endif

// Starts the server and registers every route. Call after config_init() (it
// reads api_token) and net_init() (handlers query both).
esp_err_t http_init(void);

// True for the duration of an OTA upload (POST /update writing to flash).
// Flash writes on this chip briefly stall interrupts long enough that the
// WiFi radio can miss a beacon and the stack reports a real disconnect --
// not a bug, just how the hardware behaves during a write -- which without
// this looked exactly like the router going down: the display's normal
// "no Con" notice would flash up mid-flash for a device that in a few
// seconds will be back online with no actual outage to report. The display
// task checks this and shows "OtA" instead while it's true.
bool http_ota_in_progress(void);


#ifdef __cplusplus
}
#endif

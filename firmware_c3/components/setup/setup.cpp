#include "setup.h"
#include "setup_page.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "esp_http_client.h"
#include "cJSON.h"
#include "lwip/sockets.h"

#include "config.h"
#include "evlog.h"
#include "display.h"
#include "clockrtc.h"
#include <time.h>
#include <ctype.h>

static const char *TAG = "setup";

#define AP_SSID       "Clockwise"
#define JOIN_TIMEOUT_MS 12000
#define SHOW_RESULT_MS  4000

typedef enum { PHASE_IDLE, PHASE_TRYING, PHASE_OK, PHASE_FAIL } phase_t;

static volatile phase_t s_phase = PHASE_IDLE;
static int64_t s_try_start_us = 0;

// Held between /connect and the join result. Nothing here reaches flash unless
// the join actually works -- a typo must not be able to leave the clock with
// credentials that will never connect.
static char s_ssid[33], s_pass[65], s_pin[17], s_tz[48];
static bool s_geo_ok = false;
static char s_city[48];

static esp_netif_t *s_ap_netif = nullptr;
static volatile bool s_dns_stop = false;

// ---------------------------------------------------------------------------
// Time straight from the phone's browser, which already knows it accurately
// and immediately -- no WiFi join needed at all, unlike NTP. The portal page
// POSTs here itself, on load, before the user has even picked a network --
// see setup_page.h's sendClientTime() and h_clienttime_post() below. Goes
// straight to the RTC on arrival; nothing here keeps its own copy of it --
// an earlier version did, to drive a live-ticking preview on the setup
// display, but that produced two competing "reveal" moments back to back
// with the real boot animation after reboot (live-tested, read as glitchy)
// and was removed. clockrtc_read() is the source of truth for "what time
// is it" anywhere that still needs to ask, same as everywhere else in the
// firmware.
//
// Location is deliberately NOT requested from the browser -- tried
// (navigator.geolocation) and reverted; see setup_page.h's own comment on
// why. Location still comes from the existing IP-geolocation fallback
// below, same as the ESP8266 build.

// Pulls one integer form field out of a application/x-www-form-urlencoded
// body. Simpler than setup.cpp's existing form_field() (declared further
// down, string-valued) since every field this endpoint reads is a plain
// integer -- no percent-decoding needed.
static bool form_int(const char *body, const char *key, int *out)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            bool neg = (*p == '-');
            if (neg) p++;
            if (!isdigit((unsigned char)*p)) return false;
            int v = 0;
            while (isdigit((unsigned char)*p)) { v = v * 10 + (*p - '0'); p++; }
            *out = neg ? -v : v;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

// ---------------------------------------------------------------------------
// A minimal DNS server. Every question, whatever it asks, is answered with the
// AP's own address, so the phone's captive-portal probe resolves to us and the
// setup page opens by itself instead of the user having to find an IP.
//
// ESP-IDF has no DNS server component, so this is a small hand-rolled one:
// copy the query, flip it to a response, and append one A record.
// ---------------------------------------------------------------------------
static void dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) { ESP_LOGE(TAG, "dns socket failed"); vTaskDelete(nullptr); return; }

    struct sockaddr_in server = {};
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = htonl(INADDR_ANY);
    server.sin_port = htons(53);
    if (bind(sock, (struct sockaddr *)&server, sizeof(server)) < 0) {
        ESP_LOGE(TAG, "dns bind failed");
        close(sock);
        vTaskDelete(nullptr);
        return;
    }
    // So the loop can notice s_dns_stop instead of blocking in recvfrom forever.
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    esp_netif_ip_info_t ip;
    esp_netif_get_ip_info(s_ap_netif, &ip);

    uint8_t buf[512];
    while (!s_dns_stop) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (len < 12) continue;                    // shorter than a DNS header

        buf[2] |= 0x80;                            // QR = response
        buf[3] = 0x00;                             // no error, not authoritative
        buf[7] = 1;                                // exactly one answer
        buf[8] = buf[9] = buf[10] = buf[11] = 0;   // no authority/additional

        int out = len;
        if (out + 16 > (int)sizeof(buf)) continue;
        // Answer: pointer back to the question's name, A/IN, 60s TTL, 4 bytes.
        buf[out++] = 0xC0; buf[out++] = 0x0C;
        buf[out++] = 0x00; buf[out++] = 0x01;
        buf[out++] = 0x00; buf[out++] = 0x01;
        buf[out++] = 0x00; buf[out++] = 0x00; buf[out++] = 0x00; buf[out++] = 0x3C;
        buf[out++] = 0x00; buf[out++] = 0x04;
        memcpy(&buf[out], &ip.ip.addr, 4);
        out += 4;

        sendto(sock, buf, out, 0, (struct sockaddr *)&from, from_len);
    }
    close(sock);
    vTaskDelete(nullptr);
}

// ---------------------------------------------------------------------------
// Approximate location from the public IP, so sun mode is right out of the box
// anywhere in the world instead of sitting on the Greenwich placeholder. Best
// effort by design: setup never fails because this did, and the app's location
// banner catches it if it didn't land.
// ---------------------------------------------------------------------------
static bool geolocate_by_ip(float *lat, float *lon, char *city, size_t city_cap)
{
    esp_http_client_config_t cfg = {};
    cfg.url = "http://ip-api.com/json/?fields=status,lat,lon,city";
    cfg.timeout_ms = 4000;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return false;

    bool ok = false;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        char body[256] = {0};
        int n = esp_http_client_read(c, body, sizeof(body) - 1);
        if (n > 0) {
            cJSON *doc = cJSON_Parse(body);
            if (doc) {
                cJSON *st = cJSON_GetObjectItem(doc, "status");
                if (st && cJSON_IsString(st) && strcmp(st->valuestring, "success") == 0) {
                    cJSON *la = cJSON_GetObjectItem(doc, "lat");
                    cJSON *lo = cJSON_GetObjectItem(doc, "lon");
                    cJSON *ci = cJSON_GetObjectItem(doc, "city");
                    if (la && lo && cJSON_IsNumber(la) && cJSON_IsNumber(lo)) {
                        *lat = (float)la->valuedouble;
                        *lon = (float)lo->valuedouble;
                        if (ci && cJSON_IsString(ci)) strlcpy(city, ci->valuestring, city_cap);
                        ok = true;
                    }
                }
                cJSON_Delete(doc);
            }
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ok;
}

// ---------------------------------------------------------------------------
// Handlers. The page's JavaScript defines this contract exactly -- see
// setup_page.h.
// ---------------------------------------------------------------------------
static esp_err_t h_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, SETUP_PAGE);
}

// Answers {"scanning":true} until results exist; the page retries.
//
// The scan MUST be asynchronous. Written as a blocking scan first on the
// ESP8266, on the grounds that it is only about two seconds -- but it runs
// inside a server callback, where sitting for seconds trips the watchdog. The
// portal rebooted every single time the page loaded. Same trap here.
static esp_err_t h_scan(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);

    if (count == 0) {
        // esp_wifi_scan_start with block=false returns immediately; ESP_ERR_
        // WIFI_STATE means one is already running, which is equally "wait".
        wifi_scan_config_t sc = {};
        esp_wifi_scan_start(&sc, false);
        return httpd_resp_sendstr(req, "{\"scanning\":true}");
    }

    if (count > 20) count = 20;   // the list is for a phone screen, not a survey
    wifi_ap_record_t *recs = (wifi_ap_record_t *)calloc(count, sizeof(wifi_ap_record_t));
    if (!recs) return httpd_resp_sendstr(req, "[]");
    esp_wifi_scan_get_ap_records(&count, recs);

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        int rssi = recs[i].rssi;
        int bars = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -78 ? 2 : 1;
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "s", (const char *)recs[i].ssid);
        cJSON_AddNumberToObject(e, "b", bars);
        cJSON_AddNumberToObject(e, "l", recs[i].authmode == WIFI_AUTH_OPEN ? 0 : 1);
        cJSON_AddItemToArray(arr, e);
    }
    free(recs);

    char *out = cJSON_PrintUnformatted(arr);
    esp_err_t err = httpd_resp_sendstr(req, out ? out : "[]");
    cJSON_free(out);
    cJSON_Delete(arr);
    return err;
}

// Pulls one field out of an application/x-www-form-urlencoded body, decoding
// percent-escapes and '+'. The page posts SSIDs and passwords that routinely
// contain spaces and punctuation, so this cannot be skipped.
static void form_field(const char *body, const char *key, char *out, size_t cap)
{
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < cap) {
                if (*p == '+') { out[o++] = ' '; p++; }
                else if (*p == '%' && p[1] && p[2]) {
                    char hex[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hex, nullptr, 16);
                    p += 3;
                } else out[o++] = *p++;
            }
            out[o] = '\0';
            return;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
}

// POST /clienttime -- see the comment further up. Fired by the page itself
// on load, independent of and before the WiFi join flow; doesn't touch
// s_phase or config at all, only the RTC directly.
static esp_err_t h_clienttime_post(httpd_req_t *req)
{
    char body[256] = {0};
    int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, body + got, len - got);
        if (r <= 0) break;
        got += r;
    }
    body[got] = '\0';

    int yr, mo, dd, h, mi, se, dow;
    bool ok = form_int(body, "yr", &yr) && form_int(body, "mo", &mo) && form_int(body, "dd", &dd) &&
              form_int(body, "h", &h) && form_int(body, "mi", &mi) && form_int(body, "se", &se) &&
              form_int(body, "dow", &dow);
    if (ok && yr >= 2000 && yr <= 2099 && mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31 &&
        h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && se >= 0 && se <= 60 && dow >= 0 && dow <= 6) {
        struct tm tmv = {};
        tmv.tm_year = yr - 1900; tmv.tm_mon = mo - 1; tmv.tm_mday = dd;
        tmv.tm_hour = h; tmv.tm_min = mi; tmv.tm_sec = se; tmv.tm_wday = dow;

        // Applied to the RTC immediately -- this is genuinely the most
        // accurate time source available before WiFi is even joined, and
        // if the user never completes setup (times out, closes the tab)
        // the clock still ends up with a correct RTC instead of none.
        clockrtc_write(&tmv);
        clockrtc_sync_to_system();

        char tzbuf[48];
        form_field(body, "tz", tzbuf, sizeof(tzbuf));
        if (strlen(tzbuf) >= 3) { setenv("TZ", tzbuf, 1); tzset(); }

        evlog_add("Setup: got time from browser (%04d-%02d-%02d %02d:%02d)", yr, mo, dd, h, mi);
    }

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t h_connect(httpd_req_t *req)
{
    if (s_phase != PHASE_TRYING) {
        char body[512] = {0};
        int len = req->content_len < (int)sizeof(body) - 1 ? req->content_len : (int)sizeof(body) - 1;
        int got = 0;
        while (got < len) {
            int r = httpd_req_recv(req, body + got, len - got);
            if (r <= 0) break;
            got += r;
        }
        body[got] = '\0';

        form_field(body, "ssid", s_ssid, sizeof(s_ssid));
        form_field(body, "pass", s_pass, sizeof(s_pass));
        form_field(body, "pin",  s_pin,  sizeof(s_pin));
        form_field(body, "tz",   s_tz,   sizeof(s_tz));

        wifi_config_t wc = {};
        strlcpy((char *)wc.sta.ssid, s_ssid, sizeof(wc.sta.ssid));
        strlcpy((char *)wc.sta.password, s_pass, sizeof(wc.sta.password));
        wc.sta.threshold.authmode = WIFI_AUTH_OPEN;   // let the AP decide
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        esp_wifi_connect();

        s_try_start_us = esp_timer_get_time();
        s_phase = PHASE_TRYING;
        ESP_LOGI(TAG, "trying \"%s\"", s_ssid);
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"state\":\"trying\"}");
}

// Polled about once a second while the page shows "Connecting...".
static esp_err_t h_connectstatus(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    if (s_phase == PHASE_OK) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "state", "ok");
        cJSON_AddBoolToObject(d, "geo", s_geo_ok);
        if (s_geo_ok) cJSON_AddStringToObject(d, "city", s_city);
        char *out = cJSON_PrintUnformatted(d);
        esp_err_t err = httpd_resp_sendstr(req, out ? out : "{}");
        cJSON_free(out);
        cJSON_Delete(d);
        return err;
    }
    if (s_phase == PHASE_FAIL) return httpd_resp_sendstr(req, "{\"state\":\"fail\"}");
    return httpd_resp_sendstr(req, "{\"state\":\"trying\"}");
}

// Everything else -- including the phone's captive-portal probe -- goes to the
// page, which is what makes it pop up on its own.
static esp_err_t h_redirect(httpd_req_t *req)
{
    esp_netif_ip_info_t ip;
    esp_netif_get_ip_info(s_ap_netif, &ip);
    char loc[40];
    snprintf(loc, sizeof(loc), "http://" IPSTR "/", IP2STR(&ip.ip));
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    return httpd_resp_send(req, nullptr, 0);
}

// ---------------------------------------------------------------------------
// No shift-register chain output is ever latched on during setup -- not the
// "logo" bit (output 79, the one main.cpp's cfg->logo_on toggles), no digit
// segments, no sweep. The dividing-line LED that IS meant to pulsate here is
// a separate piece of hardware, wired directly across the OE-switched rail
// rather than through a shift-register output -- it lights whenever OE lets
// current through, with no chain bit involved at all. So the frame is left
// fully blank (nothing to latch) and only the shared OE duty is driven, in a
// slow sine wave -- driven from its own high-priority task because WiFi
// association work runs at a priority that can starve a low-priority loop
// for the better part of a second, and a breathing LED that visibly hitches
// mid-breath reads as broken the same way a paused digit sweep did.
static volatile bool s_setup_disp_stop = false;
static TaskHandle_t s_setup_disp_handle = nullptr;

static void setup_display_task(void *arg)
{
    int64_t start_us = esp_timer_get_time();
    const float lo = 0.12f, hi = 0.65f;          // per-mille fraction range
    const int64_t period_us = 2800000;           // one full breath cycle
    while (!s_setup_disp_stop) {
        int64_t t = esp_timer_get_time() - start_us;
        float phase = (sinf(2.0f * (float)M_PI * (float)(t % period_us) / (float)period_us) + 1.0f) / 2.0f;
        uint16_t per_mille = (uint16_t)((lo + phase * (hi - lo)) * 1000.0f);
        display_set_brightness(per_mille);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
    s_setup_disp_handle = nullptr;
    vTaskDelete(nullptr);
}
// ---------------------------------------------------------------------------
bool setup_run_portal(uint32_t timeout_sec)
{
    ESP_LOGI(TAG, "opening \"%s\" portal", AP_SSID);
    evlog_add("Setup portal opened");

    s_phase = PHASE_IDLE;
    s_geo_ok = false;
    s_city[0] = '\0';

    {
        uint8_t blank[DISPLAY_FRAME_LEN] = {0};
        display_write_frame(blank);
    }
    s_setup_disp_stop = false;
    xTaskCreate(setup_display_task, "setup_disp", 2048, nullptr, 6, &s_setup_disp_handle);

    // AP for the phone, STA so the join can be attempted without tearing the
    // portal down underneath the page that is still polling it.
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));

    // Wipe the STA config before starting, and keep the driver's storage in
    // RAM. Without this the driver joins a network out of its OWN NVS the
    // moment it starts -- observed on the first hardware run of this portal:
    // our config blob held no SSID, the portal opened correctly, and the clock
    // then silently associated with a network nobody had entered, ending up
    // "connected" while its own settings said otherwise.
    //
    // This is the ESP8266's shadow-credential bug (the one WIFI_STORAGE_RAM is
    // called out for in the README) arriving on the C3 by a different route:
    // there it survived a WiFi reset, here it survives having never been set
    // at all. The portal must start from a genuinely blank slate, because the
    // whole contract of this screen is that what you type is what it joins.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    wifi_config_t blank_sta = {};
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &blank_sta));

    wifi_config_t ap = {};
    strlcpy((char *)ap.ap.ssid, AP_SSID, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(AP_SSID);
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;   // no password: nothing secret is served here
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());
    // Belt and braces: if anything did kick off an association during start,
    // drop it so the first join attempt is the one the user actually asked for.
    esp_wifi_disconnect();

    s_dns_stop = false;
    xTaskCreate(dns_task, "portal_dns", 3072, nullptr, 4, nullptr);

    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    hcfg.max_uri_handlers = 8;
    hcfg.stack_size = 6144;         // the page is ~13 KB, sent from this stack
    hcfg.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t portal = nullptr;
    if (httpd_start(&portal, &hcfg) != ESP_OK) {
        ESP_LOGE(TAG, "portal server failed to start");
        return false;
    }
    const httpd_uri_t routes[] = {
        { "/",              HTTP_GET,  h_root,          nullptr },
        { "/scan",          HTTP_GET,  h_scan,          nullptr },
        { "/clienttime",    HTTP_POST, h_clienttime_post, nullptr },
        { "/connect",       HTTP_POST, h_connect,       nullptr },
        { "/connectstatus", HTTP_GET,  h_connectstatus, nullptr },
        { "/*",             HTTP_GET,  h_redirect,      nullptr },
    };
    for (auto &r : routes) httpd_register_uri_handler(portal, &r);

    int64_t start_us = esp_timer_get_time();
    int64_t ok_at_us = 0;


    while (timeout_sec == 0 ||
           (esp_timer_get_time() - start_us) < (int64_t)timeout_sec * 1000000LL) {

        if (s_phase == PHASE_TRYING) {
            wifi_ap_record_t rec;
            if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) {
                clock_config_t cfg;
                config_get(&cfg);
                strlcpy(cfg.wifi_ssid, s_ssid, sizeof(cfg.wifi_ssid));
                strlcpy(cfg.wifi_pass, s_pass, sizeof(cfg.wifi_pass));
                if (s_pin[0]) strlcpy(cfg.api_token, s_pin, sizeof(cfg.api_token));
                // A browser with scripting off posts this empty, and an empty
                // value must not wipe a good rule.
                if (strlen(s_tz) >= 3) strlcpy(cfg.tz_posix, s_tz, sizeof(cfg.tz_posix));

                // esp_wifi_sta_get_ap_info() succeeding only means Layer-2
                // association -- the STA netif (created earlier in
                // net_init(), reused here) still needs its DHCP client to
                // actually get an IP and a DNS server before any outbound
                // HTTP request, including the geolocation lookup below, has
                // anywhere to go. Association alone was being treated as
                // "ready", so geolocate_by_ip() was routinely firing before
                // DHCP had finished -- on essentially any real network,
                // reliably failing, not intermittently. Poll for a real IP
                // first, bounded so a genuinely stuck DHCP doesn't hang
                // setup -- WiFi/PIN/timezone still save either way; only the
                // location lookup depends on this.
                esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
                bool have_ip = false;
                for (int i = 0; i < 50 && !have_ip; i++) {   // up to ~5s, 100ms steps
                    esp_netif_ip_info_t ip = {};
                    if (sta_netif && esp_netif_get_ip_info(sta_netif, &ip) == ESP_OK && ip.ip.addr != 0) {
                        have_ip = true;
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(100));
                }

                float glat, glon;
                if (have_ip && geolocate_by_ip(&glat, &glon, s_city, sizeof(s_city))) {
                    cfg.lat = glat;
                    cfg.lon = glon;
                    s_geo_ok = true;
                } else if (!have_ip) {
                    ESP_LOGW(TAG, "no IP after join, skipping geolocation");
                }
                config_set(&cfg);
                config_flush();

                evlog_add("Setup complete: joined %s", s_ssid);
                s_phase = PHASE_OK;
                ok_at_us = esp_timer_get_time();
            } else if (esp_timer_get_time() - s_try_start_us > JOIN_TIMEOUT_MS * 1000LL) {
                ESP_LOGW(TAG, "join failed");
                s_phase = PHASE_FAIL;
                esp_wifi_disconnect();
            }
        }

        // Success: stay up long enough for the page to poll the result and show
        // "Connected", then REBOOT rather than dismantling the portal and
        // continuing into normal operation.
        //
        // Rebooting is the safer path, not the lazy one. Tearing down here
        // means stopping a live server while the phone is still polling
        // /connectstatus, with connections open against handlers owned by this
        // function's locals. On the ESP8266 exactly that produced a clock that
        // reported success, joined the network, and then served nothing at all
        // until it was power-cycled. A reboot re-enters the ordinary boot path
        // with saved credentials -- the path that runs on every power-on, and
        // therefore the best-tested code in the firmware rather than the least.
        if (s_phase == PHASE_OK && esp_timer_get_time() - ok_at_us > SHOW_RESULT_MS * 1000LL) {
            ESP_LOGI(TAG, "setup complete -- rebooting into normal mode");
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    // Only reached on timeout with nothing saved, so there is no live
    // connection worth preserving and an ordinary teardown is fine.
    ESP_LOGW(TAG, "portal timed out with no join");
    evlog_add("Setup portal timed out");
    // Must stop before returning: app_main() creates the REAL display_task
    // right after this function returns on this path, and two tasks both
    // touching OE/the frame would fight over the same hardware. (The
    // PHASE_OK path above never reaches here -- it reboots instead, which
    // tears this down for free.)
    s_setup_disp_stop = true;
    while (s_setup_disp_handle) vTaskDelay(pdMS_TO_TICKS(20));
    s_dns_stop = true;
    httpd_stop(portal);
    esp_wifi_set_mode(WIFI_MODE_STA);
    return false;
}

#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"

#include "esp_log.h"
#include "esp_err.h"
#include "nvs_flash.h"

#include "esp_netif.h"
#include "esp_event.h"
#include "esp_wifi.h"

#include "driver/gpio.h"
#include "esp_http_server.h"

static const char *TAG = "web_led_rtos";

// ====== CHANGE THESE ======
#define WIFI_SSID "1918"
#define WIFI_PASS "38Ym6aDE9EH"

// LED GPIO (change if needed)
#define LED_GPIO GPIO_NUM_2

// WiFi connected bit
#define WIFI_CONNECTED_BIT BIT0
static EventGroupHandle_t wifi_event_group;

// RTOS queue to send LED commands
typedef enum {
    LED_CMD_TOGGLE = 0,
    LED_CMD_ON,
    LED_CMD_OFF
} led_cmd_t;

static QueueHandle_t led_queue;

// ---------- LED TASK ----------
static void led_task(void *arg)
{
    (void)arg;

    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << LED_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = 0,
        .pull_down_en = 0,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    bool led_on = false;
    gpio_set_level(LED_GPIO, led_on);

    led_cmd_t cmd;
    while (1) {
        if (xQueueReceive(led_queue, &cmd, portMAX_DELAY) == pdTRUE) {
            switch (cmd) {
                case LED_CMD_TOGGLE: led_on = !led_on; break;
                case LED_CMD_ON:     led_on = true;   break;
                case LED_CMD_OFF:    led_on = false;  break;
                default: break;
            }
            gpio_set_level(LED_GPIO, led_on);
            ESP_LOGI(TAG, "LED is now %s", led_on ? "ON" : "OFF");
        }
    }
}

// ---------- WIFI ----------
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg; (void)event_data;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, retrying...");
        esp_wifi_connect();
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    wifi_event_group = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, WIFI_PASS, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi init done, connecting to %s ...", WIFI_SSID);
}

// ---------- HTTP SERVER ----------
static const char *INDEX_HTML =
"<!doctype html><html><head><meta charset='utf-8'/>"
"<meta name='viewport' content='width=device-width,initial-scale=1'/>"
"<title>ESP32 LED</title></head><body style='font-family:system-ui;padding:24px'>"
"<h2>ESP32 LED Toggle (FreeRTOS)</h2>"
"<button style='font-size:20px;padding:12px 18px' onclick='toggle()'>Toggle LED</button>"
"<p id='s' style='margin-top:16px'></p>"
"<script>"
"async function toggle(){"
"  document.getElementById('s').textContent='Sending...';"
"  const r=await fetch('/toggle',{method:'POST'});"
"  document.getElementById('s').textContent=await r.text();"
"}"
"</script></body></html>";

static esp_err_t index_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t toggle_post_handler(httpd_req_t *req)
{
    // Tell LED task to toggle via queue
    led_cmd_t cmd = LED_CMD_TOGGLE;
    if (xQueueSend(led_queue, &cmd, pdMS_TO_TICKS(50)) != pdTRUE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "Queue full, try again");
    }
    return httpd_resp_sendstr(req, "Toggled!");
}

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.lru_purge_enable = true;

    httpd_handle_t server = NULL;
    if (httpd_start(&server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Error starting server!");
        return NULL;
    }

    httpd_uri_t index_uri = {
        .uri      = "/",
        .method   = HTTP_GET,
        .handler  = index_get_handler,
        .user_ctx = NULL
    };

    httpd_uri_t toggle_uri = {
        .uri      = "/toggle",
        .method   = HTTP_POST,
        .handler  = toggle_post_handler,
        .user_ctx = NULL
    };

    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &index_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &toggle_uri));

    ESP_LOGI(TAG, "Webserver started");
    return server;
}

// ---------- app_main ----------
void app_main(void)
{
    ESP_LOGI(TAG, "Booting...");

    // NVS is required for WiFi
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    // Create LED command queue (depth 8)
    led_queue = xQueueCreate(8, sizeof(led_cmd_t));
    if (!led_queue) {
        ESP_LOGE(TAG, "Failed to create queue");
        return;
    }

    // Start LED task
    xTaskCreate(led_task, "led_task", 3072, NULL, 5, NULL);

    // Connect WiFi
    wifi_init_sta();

    // Wait until we have an IP
    ESP_LOGI(TAG, "Waiting for WiFi...");
    xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                        pdFALSE, pdTRUE, portMAX_DELAY);

    // Start web server after WiFi is up
    start_webserver();

    ESP_LOGI(TAG, "Open the printed IP address in your browser (http://<ip>/)");
}

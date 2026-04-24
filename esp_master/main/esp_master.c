#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "lwip/sockets.h"
#include "esp_http_server.h"

#define WIFI_SSID      "Seleste-dev"
#define WIFI_PASS      "Seleste3580##"
#define UDP_PORT       5005
#define MAX_NODES      3

static const char *TAG = "MASTER";

// Global State
typedef struct {
    char id;
    float temp;
    float speed;
    bool connected;
    int64_t last_seen_us;
} NodeState_t;

NodeState_t node_states[MAX_NODES] = {
    {'A', 0.0, 0.0, false, 0},
    {'B', 0.0, 0.0, false, 0},
    {'C', 0.0, 0.0, false, 0}
};

bool auto_fire_enabled = true;

// HTTP Server
static httpd_handle_t server = NULL;

const char* html_page = 
"<!DOCTYPE html><html><head><title>Tomography Dashboard</title>"
"<style>"
"body{background-color:#121212;color:white;font-family:Arial,sans-serif;text-align:center;padding:50px;}"
".card{background-color:#1e1e1e;border-radius:10px;padding:20px;margin:20px;display:inline-block;width:250px;}"
".status{font-weight:bold;}"
".online{color:#4CAF50;}"
".offline{color:#F44336;}"
".temp{font-size:2em;margin:10px 0;color:#03DAC6;}"
"button{padding:10px 20px;background-color:#BB86FC;color:black;border:none;border-radius:5px;cursor:pointer;font-weight:bold;margin-top:20px;}"
"</style>"
"<script>"
"function update(){"
"  fetch('/api/data').then(r=>r.json()).then(data=>{"
"    for(let i=0;i<3;i++){"
"      let id = String.fromCharCode(65+i);"
"      let el = document.getElementById('node'+id);"
"      if(el) {"
"        let node = data.nodes[i];"
"        let status = node.connected ? '<span class=\"status online\">ONLINE</span>' : '<span class=\"status offline\">OFFLINE</span>';"
"        let temp = node.connected ? node.temp.toFixed(2) + ' &deg;C' : '--';"
"        let speed = node.connected ? node.speed.toFixed(2) + ' m/s' : '--';"
"        el.innerHTML = '<h2>Node ' + id + '</h2>' + status + '<div class=\"temp\">' + temp + '</div><div>Speed: ' + speed + '</div>';"
"      }"
"    }"
"    let btn = document.getElementById('toggleBtn');"
"    btn.innerText = data.auto_fire ? 'Pause Auto-Fire' : 'Resume Auto-Fire';"
"  });"
"}"
"setInterval(update, 500);"
"function toggle(){ fetch('/api/toggle'); }"
"</script>"
"</head><body>"
"<h1>Acoustic Tomography Array</h1>"
"<div id=\"nodeA\" class=\"card\"></div>"
"<div id=\"nodeB\" class=\"card\"></div>"
"<div id=\"nodeC\" class=\"card\"></div><br>"
"<button id=\"toggleBtn\" onclick=\"toggle()\">Pause Auto-Fire</button>"
"</body></html>";

static esp_err_t root_get_handler(httpd_req_t *req) {
    httpd_resp_send(req, html_page, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_data_handler(httpd_req_t *req) {
    char json_resp[512];
    int64_t current_time = esp_timer_get_time();
    
    // Check timeouts (disconnect after 5 seconds of silence)
    for(int i=0; i<MAX_NODES; i++) {
        if(current_time - node_states[i].last_seen_us > 5000000) {
            node_states[i].connected = false;
        }
    }

    snprintf(json_resp, sizeof(json_resp),
             "{\"auto_fire\":%s,\"nodes\":["
             "{\"id\":\"%c\",\"temp\":%.2f,\"speed\":%.2f,\"connected\":%s},"
             "{\"id\":\"%c\",\"temp\":%.2f,\"speed\":%.2f,\"connected\":%s},"
             "{\"id\":\"%c\",\"temp\":%.2f,\"speed\":%.2f,\"connected\":%s}]}",
             auto_fire_enabled ? "true" : "false",
             node_states[0].id, node_states[0].temp, node_states[0].speed, node_states[0].connected ? "true" : "false",
             node_states[1].id, node_states[1].temp, node_states[1].speed, node_states[1].connected ? "true" : "false",
             node_states[2].id, node_states[2].temp, node_states[2].speed, node_states[2].connected ? "true" : "false");
    
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req, json_resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t api_toggle_handler(httpd_req_t *req) {
    auto_fire_enabled = !auto_fire_enabled;
    httpd_resp_send(req, "OK", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static const httpd_uri_t root = {
    .uri       = "/",
    .method    = HTTP_GET,
    .handler   = root_get_handler,
    .user_ctx  = NULL
};

static const httpd_uri_t api_data = {
    .uri       = "/api/data",
    .method    = HTTP_GET,
    .handler   = api_data_handler,
    .user_ctx  = NULL
};

static const httpd_uri_t api_toggle = {
    .uri       = "/api/toggle",
    .method    = HTTP_GET,
    .handler   = api_toggle_handler,
    .user_ctx  = NULL
};

void start_webserver(void) {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    if (httpd_start(&server, &config) == ESP_OK) {
        httpd_register_uri_handler(server, &root);
        httpd_register_uri_handler(server, &api_data);
        httpd_register_uri_handler(server, &api_toggle);
        ESP_LOGI(TAG, "Web server started");
    }
}

// UDP Task
void udp_task(void *pvParameters) {
    char rx_buffer[128];
    char tx_buffer[32];
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    
    struct sockaddr_in dest_addr;
    dest_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(UDP_PORT);
    
    bind(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
    
    // Set timeout for recvfrom so we can also broadcast
    struct timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 500000; // 500ms
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    // Enable broadcast
    int broadcastEnable = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcastEnable, sizeof(broadcastEnable));

    struct sockaddr_in bcast_addr;
    bcast_addr.sin_family = AF_INET;
    bcast_addr.sin_port = htons(UDP_PORT);
    bcast_addr.sin_addr.s_addr = inet_addr("255.255.255.255");

    int current_firing_node = 0;

    while (1) {
        // Broadcast FIRE command if auto_fire is enabled
        if (auto_fire_enabled) {
            snprintf(tx_buffer, sizeof(tx_buffer), "FIRE:%c", 'A' + current_firing_node);
            sendto(sock, tx_buffer, strlen(tx_buffer), 0, (struct sockaddr *)&bcast_addr, sizeof(bcast_addr));
            ESP_LOGI(TAG, "Broadcasted: %s", tx_buffer);
            current_firing_node = (current_firing_node + 1) % MAX_NODES;
        }

        // Listen for responses
        while (1) {
            struct sockaddr_storage source_addr;
            socklen_t socklen = sizeof(source_addr);
            int len = recvfrom(sock, rx_buffer, sizeof(rx_buffer) - 1, 0, (struct sockaddr *)&source_addr, &socklen);
            
            if (len > 0) {
                rx_buffer[len] = 0; // Null-terminate
                // Expected format: NODE:A,TEMP:24.50,SPD:343.20
                char node_id;
                float temp;
                float speed = 0.0;
                if (sscanf(rx_buffer, "NODE:%c,TEMP:%f,SPD:%f", &node_id, &temp, &speed) >= 2) {
                    if (node_id >= 'A' && node_id <= 'C') {
                        int idx = node_id - 'A';
                        node_states[idx].temp = temp;
                        node_states[idx].speed = speed;
                        node_states[idx].connected = true;
                        node_states[idx].last_seen_us = esp_timer_get_time();
                        ESP_LOGI(TAG, "Received from %c: %.2f C, %.2f m/s", node_id, temp, speed);
                    }
                }
            } else {
                break; // Timeout, time to broadcast next command
            }
        }
    }
}

// WiFi Event Handler
static void wifi_event_handler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
        ESP_LOGI(TAG, "Retrying WiFi connection...");
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t* event = (ip_event_got_ip_t*) event_data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        start_webserver();
        xTaskCreate(udp_task, "udp_task", 4096, NULL, 5, NULL);
    }
}

void wifi_init_sta(void) {
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    esp_wifi_start();
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
      ESP_ERROR_CHECK(nvs_flash_erase());
      ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
    wifi_init_sta();
}

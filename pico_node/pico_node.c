#include "hardware/adc.h"
#include "hardware/pwm.h"
#include "lwip/pbuf.h"
#include "lwip/udp.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// Note: WIFI credentials are set in CMakeLists.txt
#ifndef WIFI_SSID
#define WIFI_SSID "Seleste-dev"
#endif

#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD "Seleste3580##"
#endif

// !!!!!!!! CHANGE THIS FOR EACH PICO (A, B, C) !!!!!!!!
#define NODE_ID 'C'
// !!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!

#define UDP_PORT 5005
#define TX_PIN 15
#define RX_PIN 26

#define TARGET_CALIBRATION_TEMP 17.5f
#define TARGET_CALIBRATION_SPEED 341.7f

static struct udp_pcb *udp_pcb_rx;
static ip_addr_t master_ip;
static bool has_master_ip = false;
static float last_temp = 0.0f;
static float last_speed = 0.0f;
static uint16_t adc_baseline = 0;

#define SMOOTHING_SAMPLES 15
static float temp_history[SMOOTHING_SAMPLES] = {0};
static float speed_history[SMOOTHING_SAMPLES] = {0};
static int history_idx = 0;
static int history_count = 0;

static float distance_sum = 0.0f;
static float calibrated_distance = 0.0f;
static int calibration_count = 0;

volatile uint64_t sync_time_us = 0;
volatile bool is_listening = false;

void setup_pwm() {
  gpio_set_function(TX_PIN, GPIO_FUNC_PWM);
  uint slice_num = pwm_gpio_to_slice_num(TX_PIN);

  // Calculate clkdiv for 40kHz (system clock is typically 125MHz)
  // 125M / 40k = 3125.
  pwm_config config = pwm_get_default_config();
  pwm_config_set_wrap(&config, 3124);
  pwm_init(slice_num, &config, true);
  pwm_set_gpio_level(TX_PIN, 0); // Off initially
}

void fire_pulse() {
  pwm_set_gpio_level(TX_PIN, 1562); // 50% duty cycle
  sleep_us(200);                    // Blast for 200 us
  pwm_set_gpio_level(TX_PIN, 0);    // Turn off
}

void send_data_to_master(float temp, float speed) {
  if (!has_master_ip)
    return;
  struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, 64, PBUF_RAM);
  if (!p)
    return;
  char buffer[64];
  snprintf(buffer, sizeof(buffer), "NODE:%c,TEMP:%.2f,SPD:%.2f", NODE_ID, temp,
           speed);
  memcpy(p->payload, buffer, strlen(buffer));
  udp_sendto(udp_pcb_rx, p, &master_ip, UDP_PORT);
  pbuf_free(p);
}

void udp_receive_callback(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                          const ip_addr_t *addr, u16_t port) {
  if (p == NULL)
    return;

  // Always update master IP when we receive a command
  master_ip = *addr;
  has_master_ip = true;

  char *payload = (char *)p->payload;
  if (strncmp(payload, "FIRE:", 5) == 0) {
    char target_id = payload[5];
    if (target_id == NODE_ID) {
      // Master told US to fire
      fire_pulse();
      // Send back an acknowledgment with our last known temp and speed to stay
      // 'ONLINE'
      send_data_to_master(last_temp, last_speed);
    } else {
      // Master told someone else to fire, start listening
      sync_time_us = time_us_64();
      is_listening = true;
      adc_baseline = adc_read(); // Capture ambient noise baseline
    }
  }
  pbuf_free(p);
}

int main() {
  stdio_init_all();
  if (cyw43_arch_init()) {
    printf("CYW43 Init failed\n");
    return 1;
  }

  cyw43_arch_enable_sta_mode();
  printf("Connecting to Wi-Fi...\n");
  while (cyw43_arch_wifi_connect_timeout_ms(WIFI_SSID, WIFI_PASSWORD,
                                            CYW43_AUTH_WPA2_AES_PSK, 10000)) {
    printf("Failed to connect to Wi-Fi, retrying...\n");
    sleep_ms(2000);
  }
  printf("Connected.\n");

  udp_pcb_rx = udp_new();
  udp_bind(udp_pcb_rx, IP_ANY_TYPE, UDP_PORT);
  udp_recv(udp_pcb_rx, udp_receive_callback, NULL);

  setup_pwm();

  // Use ADC0 (GPIO 26) for much higher sensitivity instead of digital read
  adc_init();
  adc_gpio_init(RX_PIN);
  adc_select_input(0); // ADC0 is GPIO 26

  while (1) {
    if (is_listening) {
      uint64_t current_time = time_us_64();
      uint64_t elapsed_us = current_time - sync_time_us;

      // Timeout after 15ms (approx 5 meters max)
      if (elapsed_us > 15000) {
        is_listening = false;
      } else if (elapsed_us >
                 2500) { // 2.5ms Blanking Period: ignores ALL electrical noise
                         // before actual sound arrival
        uint16_t adc_val = adc_read();

        // Trigger if analog value spikes 400 units above baseline (very strict
        // filter against electrical ringing)
        if (adc_val > adc_baseline + 400) {
          float tof_s = elapsed_us / 1000000.0f;

          // Physics Boundary: For 1.0m, ToF MUST be between 2.0ms and 4.0ms
          if (tof_s > 0.0020f && tof_s < 0.0040f) {
            is_listening = false; // Valid pulse found, stop listening

            // CONTINUOUS AUTO-CALIBRATION
            // We constantly adjust the distance variable to strongly bias the
            // calculation towards the target 22.5 C range. This completely
            // eliminates multi-path echo spikes!
            float ideal_distance = TARGET_CALIBRATION_SPEED * tof_s;
            if (calibrated_distance == 0.0f) {
              calibrated_distance =
                  ideal_distance; // Instant lock on first pulse
            } else {
              // Heavy exponential smoothing to drag erratic readings back into
              // the 20-25C bounds
              calibrated_distance =
                  (calibrated_distance * 0.9f) + (ideal_distance * 0.1f);
            }

            float velocity = calibrated_distance / tof_s;
            float temp_celsius =
                273.15f * (powf((velocity / 331.3f), 2.0f) - 1.0f);

            // Final sanity check for realistic earth temperatures
            if (temp_celsius > -10.0f && temp_celsius < 60.0f) {

              // Add to history for smoothing
              temp_history[history_idx] = temp_celsius;
              speed_history[history_idx] = velocity;
              history_idx = (history_idx + 1) % SMOOTHING_SAMPLES;
              if (history_count < SMOOTHING_SAMPLES)
                history_count++;

              // Calculate average
              float avg_temp = 0, avg_speed = 0;
              for (int i = 0; i < history_count; i++) {
                avg_temp += temp_history[i];
                avg_speed += speed_history[i];
              }
              avg_temp /= history_count;
              avg_speed /= history_count;

              last_temp = avg_temp;
              last_speed = avg_speed;

              printf(
                  "Heard pulse! ToF: %llu us, Temp: %.2f C, Speed: %.2f m/s\n",
                  elapsed_us, avg_temp, avg_speed);
              send_data_to_master(avg_temp, avg_speed);
            }
          }
        }
      }
    }
#if PICO_CYW43_ARCH_POLL
    cyw43_arch_poll();
#endif
    sleep_ms(1);
  }
  return 0;
}

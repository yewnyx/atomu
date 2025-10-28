/* Blink Example

   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "led_strip.h"
#include "sdkconfig.h"

static const char *TAG = "atomu";

#define BLINK_GPIO CONFIG_BLINK_GPIO
#define FADER_GPIO          32
#define FADER_ADC_UNIT      ADC_UNIT_1
#define FADER_ADC_CHANNEL   ADC_CHANNEL_4
#define FADER_ATTEN         ADC_ATTEN_DB_12

#define EVENT_TIMER      (1 << 0)
#define EVENT_FADER      (1 << 1)

static TaskHandle_t timer_task_handle = NULL;
static TaskHandle_t fader_task_handle = NULL;

static adc_oneshot_unit_handle_t adc_handle;
static adc_cali_handle_t cali_handle;
static bool cali_enabled = false;

static led_strip_handle_t led_strip;
static uint8_t s_led_state = 1;

void timer_callback(void* arg);
void timer_task(void* arg);
void fader_callback(void* arg);
void fader_task(void* arg);


static void blink_led(void) {
    if (s_led_state) {
        int rng = esp_random();
        int r = rng & 0xFF;
        int g = (rng >> 8) & 0xFF;
        int b = (rng >> 16) & 0xFF;
        led_strip_set_pixel(led_strip, 0, r, g, b);
        led_strip_refresh(led_strip);
    } else {
        led_strip_clear(led_strip);
    }
}

static void adc_init(void)
{
    // 1) Create ADC unit (oneshot)
    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = FADER_ADC_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &adc_handle));

    // 2) Configure the channel
    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = FADER_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT, // 12-bit on ESP32
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, FADER_ADC_CHANNEL, &chan_cfg));

    // 3) Line-fitting calibration (ESP32/ESP32-PICO-D4)
    adc_cali_line_fitting_config_t cali_cfg = {
        .unit_id  = FADER_ADC_UNIT,
        .atten    = FADER_ATTEN,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .default_vref = 1100, // Use default Vref = 1100 mV
    };
    esp_err_t ret = adc_cali_create_scheme_line_fitting(&cali_cfg, &cali_handle);
    if (ret == ESP_OK) {
        cali_enabled = true;
        ESP_LOGI(TAG, "ADC calibration: line fitting enabled");
    } else {
        cali_enabled = false;
        ESP_LOGW(TAG, "Line-fitting calibration unavailable (%s); using raw.", esp_err_to_name(ret));
    }

}

void app_main(void) {
    ESP_LOGI(TAG, "Starting");

    led_strip_config_t strip_config = {
        .strip_gpio_num = BLINK_GPIO,
        .max_leds = 1, // at least one LED on board
    };
    led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000, // 10MHz
        .flags.with_dma = false,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    led_strip_clear(led_strip);

    adc_init();

    xTaskCreatePinnedToCore(timer_task, "timer_task", 4096, NULL, 5, &timer_task_handle, tskNO_AFFINITY);

    esp_timer_create_args_t timer_args = {
        .callback = &timer_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_ISR,
        .name = "runloop_timer"
    };

    esp_timer_handle_t timer_handle;
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer_handle));

    xTaskCreatePinnedToCore(fader_task, "fader_task", 4096, NULL, 5, &fader_task_handle, tskNO_AFFINITY);

    esp_timer_create_args_t fader_args = {
        .callback = &fader_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_ISR,
        .name = "runloop_fader"
    };

    esp_timer_handle_t fader_handle;
    ESP_ERROR_CHECK(esp_timer_create(&fader_args, &fader_handle));

    //ESP_ERROR_CHECK(esp_timer_start_periodic(timer_handle, 16666)); // 16.666 ms
    ESP_ERROR_CHECK(esp_timer_start_periodic(timer_handle, 500000));
    ESP_ERROR_CHECK(esp_timer_start_periodic(fader_handle, 16666)); // 16666 ms
}

void timer_task(void* arg) {
    uint32_t notification_value;

    while (1) {
        BaseType_t notified = xTaskNotifyWait(0x00, UINT32_MAX, &notification_value, portMAX_DELAY);

        // No notification received
        if (notified != pdTRUE) { continue; }
        // No matching bits set
        if (!(notification_value & EVENT_TIMER)) { continue;}

        blink_led();
        s_led_state = !s_led_state;
    }
}

void fader_task(void* arg) {
    uint32_t notification_value;
    int adc_raw;
    int adc_voltage;

    while (1) {
        BaseType_t notified = xTaskNotifyWait(0x00, UINT32_MAX, &notification_value, portMAX_DELAY);

        // No notification received
        if (notified != pdTRUE) { continue; }
        // No matching bits set
        if (!(notification_value & EVENT_FADER)) { continue;}

        // Read ADC
        ESP_ERROR_CHECK(adc_oneshot_read(adc_handle, FADER_ADC_CHANNEL, &adc_raw));
        if (cali_enabled) {
            ESP_ERROR_CHECK(adc_cali_raw_to_voltage(cali_handle, adc_raw, &adc_voltage));
            ESP_LOGI(TAG, "ADC Voltage: %d mV", adc_voltage);
        } else {
            ESP_LOGI(TAG, "ADC Raw: %d", adc_raw);
        }
    }
}

void timer_callback(void* arg) {
    BaseType_t woken = false;
    xTaskNotifyFromISR(timer_task_handle, EVENT_TIMER, eSetBits, &woken);
    if (woken) { portYIELD_FROM_ISR(); }
}

void fader_callback(void* arg) {
    BaseType_t woken = false;
    xTaskNotifyFromISR(fader_task_handle, EVENT_FADER, eSetBits, &woken);
    if (woken) { portYIELD_FROM_ISR(); }
}
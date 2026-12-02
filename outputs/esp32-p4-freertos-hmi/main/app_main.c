/* SPDX-License-Identifier: Apache-2.0 */
#include "vgp_runtime.h"
#include "vgp_modbus.h"
#include "vgp_platform.h"
#include "sys_clock.h"
#include "esp_http_ops.h"
#include "lvgl.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "esp_idf_version.h"
#include "esp_lcd_jd9165.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_ldo_regulator.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_spiffs.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "p4_hmi";

/* Guition JC1060P470C_I 7-inch 1024x600 JD9165 MIPI-DSI + GT911 */
#define DISP_HOR_RES              1024u
#define DISP_VER_RES              600u
#define DISP_DRAW_ROWS            40u

#define JC1060_LCD_BL_GPIO        GPIO_NUM_23
#define JC1060_LCD_RST_GPIO       GPIO_NUM_27
#define JC1060_TOUCH_SDA_GPIO     GPIO_NUM_7
#define JC1060_TOUCH_SCL_GPIO     GPIO_NUM_8
#define JC1060_DSI_PHY_LDO_CHAN   3
#define JC1060_DSI_PHY_LDO_MV     2500
#define JC1060_BL_LEDC_TIMER      LEDC_TIMER_1
#define JC1060_BL_LEDC_CH         LEDC_CHANNEL_1
#define JC1060_BL_LEDC_RES        LEDC_TIMER_10_BIT
#define JC1060_BL_LEDC_MAX_DUTY   ((1u << 10) - 1u)

#define VGP_WIFI_CONFIG_PATH "/storage/wifi.txt"

extern volatile bool g_p4_touch_connected;
extern volatile uint32_t g_p4_touch_reports;
extern volatile uint32_t g_p4_lvgl_heap_free;

static esp_lcd_panel_handle_t s_panel_handle = NULL;
static esp_lcd_panel_io_handle_t s_panel_io = NULL;
static esp_lcd_touch_handle_t s_tp_handle = NULL;
static esp_ldo_channel_handle_t s_phy_ldo_chan = NULL;
static i2c_master_bus_handle_t s_i2c_bus = NULL;
static SemaphoreHandle_t s_flush_sem = NULL;

static EXT_RAM_BSS_ATTR uint16_t s_draw_buf[DISP_HOR_RES * DISP_DRAW_ROWS];
static EXT_RAM_BSS_ATTR char s_boot_json_buf[VGP_OTA_MAX_BYTES];

/* Vendor initialization sequence for Guition JC1060P470 / JC1060P470C_I (JD9165 2-lane) */
static const jd9165_lcd_init_cmd_t s_jc1060_jd9165_init_cmds[] = {
    {0x30, (uint8_t []){0x00}, 1, 0},
    {0xF7, (uint8_t []){0x49, 0x61, 0x02, 0x00}, 4, 0},
    {0x30, (uint8_t []){0x01}, 1, 0},
    {0x04, (uint8_t []){0x0C}, 1, 0},
    {0x05, (uint8_t []){0x08}, 1, 0},
    {0x0B, (uint8_t []){0x11}, 1, 0},  /* 2-lane MIPI-DSI */
    {0x17, (uint8_t []){0x00}, 1, 0},
    {0x20, (uint8_t []){0x04}, 1, 0},
    {0x1F, (uint8_t []){0x05}, 1, 0},
    {0x23, (uint8_t []){0x38}, 1, 0},
    {0x28, (uint8_t []){0x18}, 1, 0},
    {0x29, (uint8_t []){0x29}, 1, 0},
    {0x2A, (uint8_t []){0x01}, 1, 0},
    {0x2B, (uint8_t []){0x29}, 1, 0},
    {0x2C, (uint8_t []){0x01}, 1, 0},
    {0x30, (uint8_t []){0x02}, 1, 0},
    {0x00, (uint8_t []){0x05}, 1, 0},
    {0x01, (uint8_t []){0x22}, 1, 0},
    {0x02, (uint8_t []){0x08}, 1, 0},
    {0x03, (uint8_t []){0x12}, 1, 0},
    {0x04, (uint8_t []){0x16}, 1, 0},
    {0x05, (uint8_t []){0x64}, 1, 0},
    {0x06, (uint8_t []){0x00}, 1, 0},
    {0x07, (uint8_t []){0x00}, 1, 0},
    {0x08, (uint8_t []){0x78}, 1, 0},
    {0x09, (uint8_t []){0x00}, 1, 0},
    {0x0A, (uint8_t []){0x04}, 1, 0},
    {0x0B, (uint8_t []){0x16, 0x17, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x07, 0x07, 0x09}, 11, 0},
    {0x0C, (uint8_t []){0x09, 0x1E, 0x1E, 0x1C, 0x1C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0D, (uint8_t []){0x0A, 0x05, 0x0B, 0x0D, 0x0D, 0x0D, 0x11, 0x10, 0x06, 0x06, 0x08}, 11, 0},
    {0x0E, (uint8_t []){0x08, 0x1F, 0x1F, 0x1D, 0x1D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x0F, (uint8_t []){0x0A, 0x05, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1D, 0x1D, 0x1F}, 11, 0},
    {0x10, (uint8_t []){0x1F, 0x08, 0x08, 0x06, 0x06, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x11, (uint8_t []){0x16, 0x17, 0x0D, 0x0B, 0x0D, 0x0D, 0x11, 0x10, 0x1C, 0x1C, 0x1E}, 11, 0},
    {0x12, (uint8_t []){0x1E, 0x09, 0x09, 0x07, 0x07, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D}, 11, 0},
    {0x13, (uint8_t []){0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x14, (uint8_t []){0x00, 0x00, 0x41, 0x41}, 4, 0},
    {0x15, (uint8_t []){0x00, 0x00, 0x00, 0x00}, 4, 0},
    {0x17, (uint8_t []){0x00}, 1, 0},
    {0x18, (uint8_t []){0x85}, 1, 0},
    {0x19, (uint8_t []){0x06, 0x09}, 2, 0},
    {0x1A, (uint8_t []){0x05, 0x08}, 2, 0},
    {0x1B, (uint8_t []){0x0A, 0x04}, 2, 0},
    {0x26, (uint8_t []){0x00}, 1, 0},
    {0x27, (uint8_t []){0x00}, 1, 0},
    {0x30, (uint8_t []){0x06}, 1, 0},
    {0x12, (uint8_t []){0x3F, 0x25, 0x27, 0x35, 0x1D, 0x1B, 0x1B, 0x1A, 0x18, 0x0A, 0x2A, 0x21, 0x19, 0x30}, 14, 0},
    {0x13, (uint8_t []){0x3F, 0x26, 0x27, 0x35, 0x1E, 0x1C, 0x1C, 0x1A, 0x18, 0x0B, 0x2A, 0x21, 0x19, 0x30}, 14, 0},
    {0x30, (uint8_t []){0x0A}, 1, 0},
    {0x02, (uint8_t []){0x4F}, 1, 0},
    {0x0B, (uint8_t []){0x40}, 1, 0},
    {0x30, (uint8_t []){0x0D}, 1, 0},
    {0x0D, (uint8_t []){0x04}, 1, 0},
    {0x10, (uint8_t []){0x05}, 1, 0},
    {0x11, (uint8_t []){0x0C}, 1, 0},
    {0x12, (uint8_t []){0x05}, 1, 0},
    {0x13, (uint8_t []){0x0C}, 1, 0},
    {0x30, (uint8_t []){0x00}, 1, 0},
    {0x11, (uint8_t []){0x00}, 0, 120}, /* Sleep Out */
    {0x29, (uint8_t []){0x00}, 0, 20},  /* Display On */
};

typedef struct {
    char ssid[33];
    char password[65];
    char ntp_server[64];
    char ops_token[64];
    int tz_offset;
} p4_wifi_cfg_t;

static p4_wifi_cfg_t s_wifi_cfg;

/* Fallback minimal project when /storage/project.json has not been uploaded yet */
static const char s_fallback_json[] =
    "{\"schemaVersion\":1,\"id\":\"p4-init\",\"name\":\"ESP32-P4 Ready\","
    "\"startScreenId\":\"main\",\"variables\":[],\"screens\":[{\"id\":\"main\","
    "\"name\":\"Main\",\"width\":1024,\"height\":600,\"background\":\"#0f172a\","
    "\"elements\":[{\"id\":\"t1\",\"kind\":\"text\",\"x\":180,\"y\":240,\"width\":664,\"height\":60,"
    "\"text\":\"ViewGP ESP32-P4 Ready — 請透過 Port 8080 上傳 project.json\","
    "\"fontSize\":24,\"color\":\"#38bdf8\",\"textAlign\":\"center\"}]}]}";

static char *trim_inplace(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0u && isspace((unsigned char)s[n - 1u])) {
        s[--n] = '\0';
    }
    return s;
}

static void load_wifi_config_file(void)
{
    memset(&s_wifi_cfg, 0, sizeof(s_wifi_cfg));
    snprintf(s_wifi_cfg.ntp_server, sizeof(s_wifi_cfg.ntp_server), "pool.ntp.org");
    s_wifi_cfg.tz_offset = 8;

    FILE *fp = fopen(VGP_WIFI_CONFIG_PATH, "rb");
    if (!fp) {
        ESP_LOGI(TAG, "No %s found (Wi-Fi STA skipped until configured)", VGP_WIFI_CONFIG_PATH);
        return;
    }

    char line[160];
    while (fgets(line, sizeof(line), fp)) {
        char *p = trim_inplace(line);
        if (*p == '\0' || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_inplace(p);
        char *val = trim_inplace(eq + 1);

        if (strcmp(key, "ssid") == 0) {
            snprintf(s_wifi_cfg.ssid, sizeof(s_wifi_cfg.ssid), "%s", val);
        } else if (strcmp(key, "password") == 0) {
            snprintf(s_wifi_cfg.password, sizeof(s_wifi_cfg.password), "%s", val);
        } else if (strcmp(key, "ntp_server") == 0 && val[0] != '\0') {
            snprintf(s_wifi_cfg.ntp_server, sizeof(s_wifi_cfg.ntp_server), "%s", val);
        } else if (strcmp(key, "ops_token") == 0) {
            snprintf(s_wifi_cfg.ops_token, sizeof(s_wifi_cfg.ops_token), "%s", val);
        } else if (strcmp(key, "tz_offset") == 0 && val[0] != '\0') {
            int tz = atoi(val);
            if (tz >= -12 && tz <= 14) s_wifi_cfg.tz_offset = tz;
        }
    }
    fclose(fp);
    ESP_LOGI(TAG, "Loaded %s (ssid='%s', tz=%d, ntp='%s')",
             VGP_WIFI_CONFIG_PATH, s_wifi_cfg.ssid, s_wifi_cfg.tz_offset, s_wifi_cfg.ntp_server);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi disconnected, retrying...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

/* Run Wi-Fi (ESP32-C6 SDIO esp_hosted) setup asynchronously so display/LVGL never blocks */
static void wifi_init_task(void *arg)
{
    (void)arg;
    if (s_wifi_cfg.ssid[0] == '\0') {
        ESP_LOGI(TAG, "Wi-Fi SSID empty; skipping STA start (upload /storage/wifi.txt to enable)");
        vTaskDelete(NULL);
        return;
    }

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t ret = esp_wifi_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed (check ESP32-C6 SDIO firmware): %s", esp_err_to_name(ret));
        vTaskDelete(NULL);
        return;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    size_t ssid_len = strlen(s_wifi_cfg.ssid);
    if (ssid_len > sizeof(wifi_cfg.sta.ssid)) ssid_len = sizeof(wifi_cfg.sta.ssid);
    memcpy(wifi_cfg.sta.ssid, s_wifi_cfg.ssid, ssid_len);
    size_t pass_len = strlen(s_wifi_cfg.password);
    if (pass_len > sizeof(wifi_cfg.sta.password)) pass_len = sizeof(wifi_cfg.sta.password);
    memcpy(wifi_cfg.sta.password, s_wifi_cfg.password, pass_len);
    wifi_cfg.sta.threshold.authmode = s_wifi_cfg.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ret = esp_wifi_set_mode(WIFI_MODE_STA);
    if (ret == ESP_OK) ret = esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg);
    if (ret == ESP_OK) ret = esp_wifi_start();

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi STA start failed: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Wi-Fi STA connecting to '%s'...", s_wifi_cfg.ssid);
    }

    vTaskDelete(NULL);
}

static void sntp_sync_cb(struct timeval *tv)
{
    if (tv && tv->tv_sec > 0) {
        sys_clock_set_utc((uint32_t)tv->tv_sec);
        ESP_LOGI(TAG, "SNTP time synchronized: %lu", (unsigned long)tv->tv_sec);
    }
}

static void init_storage_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/storage",
        .partition_label = "storage",
        .max_files = 4,
        .format_if_mount_failed = true
    };
    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "SPIFFS mount warning: %s", esp_err_to_name(ret));
    }
}

static const char *load_initial_project_json(size_t *out_len)
{
    FILE *fp = fopen(VGP_PROJECT_STORAGE_PATH, "rb");
    if (fp) {
        size_t n = fread(s_boot_json_buf, 1u, sizeof(s_boot_json_buf) - 1u, fp);
        fclose(fp);
        if (n > 16u) {
            s_boot_json_buf[n] = '\0';
            *out_len = n;
            ESP_LOGI(TAG, "Loaded %u bytes from %s", (unsigned)n, VGP_PROJECT_STORAGE_PATH);
            return s_boot_json_buf;
        }
    }
    *out_len = strlen(s_fallback_json);
    return s_fallback_json;
}

static bool IRAM_ATTR on_dpi_color_trans_done(esp_lcd_panel_handle_t panel,
                                              esp_lcd_dpi_panel_event_data_t *edata,
                                              void *user_ctx)
{
    (void)panel;
    (void)edata;
    (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_flush_sem) {
        xSemaphoreGiveFromISR(s_flush_sem, &woken);
    }
    return (woken == pdTRUE);
}

static void init_jc1060_backlight(void)
{
    const ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_LOW_SPEED_MODE,
        .duty_resolution = JC1060_BL_LEDC_RES,
        .timer_num       = JC1060_BL_LEDC_TIMER,
        .freq_hz         = 5000,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    if (ledc_timer_config(&timer_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config failed");
        return;
    }

    const ledc_channel_config_t ch_cfg = {
        .gpio_num   = JC1060_LCD_BL_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel    = JC1060_BL_LEDC_CH,
        .intr_type  = LEDC_INTR_DISABLE,
        .timer_sel  = JC1060_BL_LEDC_TIMER,
        .duty       = 0,
        .hpoint     = 0,
    };
    if (ledc_channel_config(&ch_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config failed");
    }
}

static void set_jc1060_backlight(uint8_t percent)
{
    if (percent > 100u) percent = 100u;
    uint32_t duty = (JC1060_BL_LEDC_MAX_DUTY * percent) / 100u;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, JC1060_BL_LEDC_CH, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, JC1060_BL_LEDC_CH);
    ESP_LOGI(TAG, "LCD backlight (GPIO %d): %u%% (duty=%lu)",
             (int)JC1060_LCD_BL_GPIO, (unsigned)percent, (unsigned long)duty);
}

static void init_board_display_and_touch(void)
{
    s_flush_sem = xSemaphoreCreateBinary();
    init_jc1060_backlight();

    /* 1. Power on MIPI-DSI PHY LDO (LDO3 = 2.5V) */
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id    = JC1060_DSI_PHY_LDO_CHAN,
        .voltage_mv = JC1060_DSI_PHY_LDO_MV,
    };
    esp_err_t ret = esp_ldo_acquire_channel(&ldo_cfg, &s_phy_ldo_chan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Acquire MIPI DSI PHY LDO3 failed: %s", esp_err_to_name(ret));
        return;
    }

    /* 2. Create 2-lane MIPI-DSI bus and DBI control IO */
    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    esp_lcd_dsi_bus_config_t bus_cfg = JD9165_PANEL_BUS_DSI_2CH_CONFIG();
    ret = esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_dsi_bus failed: %s", esp_err_to_name(ret));
        return;
    }

    esp_lcd_dbi_io_config_t dbi_cfg = JD9165_PANEL_IO_DBI_CONFIG();
    ret = esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &s_panel_io);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_dbi failed: %s", esp_err_to_name(ret));
        return;
    }

    /* 3. Create JD9165 1024x600 MIPI-DPI panel (Guition JC1060P470C_I timings + init) */
#ifdef JD9165_1024_600_PANEL_60HZ_DPI_CONFIG_CF
    esp_lcd_dpi_panel_config_t dpi_cfg = JD9165_1024_600_PANEL_60HZ_DPI_CONFIG_CF(LCD_COLOR_FMT_RGB565);
#else
    esp_lcd_dpi_panel_config_t dpi_cfg = JD9165_1024_600_PANEL_60HZ_DPI_CONFIG(LCD_COLOR_PIXEL_FORMAT_RGB565);
#endif
    dpi_cfg.dpi_clock_freq_mhz = 51;
    dpi_cfg.num_fbs = 1;
    dpi_cfg.video_timing.hsync_pulse_width = 24;
    dpi_cfg.video_timing.hsync_back_porch  = 136;
    dpi_cfg.video_timing.hsync_front_porch = 160;
    dpi_cfg.video_timing.vsync_pulse_width = 2;
    dpi_cfg.video_timing.vsync_back_porch  = 21;
    dpi_cfg.video_timing.vsync_front_porch = 12;
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
    dpi_cfg.flags.use_dma2d = true;
#endif

    jd9165_vendor_config_t vendor_cfg = {
        .init_cmds      = s_jc1060_jd9165_init_cmds,
        .init_cmds_size = sizeof(s_jc1060_jd9165_init_cmds) / sizeof(s_jc1060_jd9165_init_cmds[0]),
        .mipi_config = {
            .dsi_bus    = dsi_bus,
            .dpi_config = &dpi_cfg,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = JC1060_LCD_RST_GPIO,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config  = &vendor_cfg,
    };

    ret = esp_lcd_new_panel_jd9165(s_panel_io, &panel_cfg, &s_panel_handle);
    if (ret == ESP_OK && s_panel_handle != NULL) {
        ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel_handle));
        ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel_handle));
        esp_lcd_panel_disp_on_off(s_panel_handle, true);

        const esp_lcd_dpi_panel_event_callbacks_t dpi_cbs = {
            .on_color_trans_done = on_dpi_color_trans_done,
        };
        esp_lcd_dpi_panel_register_event_callbacks(s_panel_handle, &dpi_cbs, NULL);

        set_jc1060_backlight(100u);
        ESP_LOGI(TAG, "JD9165 %ux%u MIPI-DSI display initialized (JC1060P470C_I, backlight ON)",
                 (unsigned)DISP_HOR_RES, (unsigned)DISP_VER_RES);
    } else {
        ESP_LOGE(TAG, "esp_lcd_new_panel_jd9165 failed: %s", esp_err_to_name(ret));
    }

    /* 4. Initialize GT911 capacitive touch on I2C1 (SDA=7, SCL=8) */
    const i2c_master_bus_config_t i2c_cfg = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port   = I2C_NUM_1,
        .sda_io_num = JC1060_TOUCH_SDA_GPIO,
        .scl_io_num = JC1060_TOUCH_SCL_GPIO,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ret = i2c_new_master_bus(&i2c_cfg, &s_i2c_bus);
    if (ret == ESP_OK) {
        esp_lcd_panel_io_handle_t tp_io = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
        tp_io_cfg.scl_speed_hz = 400000;
        ret = esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_cfg, &tp_io);
        if (ret == ESP_OK) {
            const esp_lcd_touch_config_t tp_cfg = {
                .x_max = DISP_HOR_RES,
                .y_max = DISP_VER_RES,
                .rst_gpio_num = GPIO_NUM_NC,
                .int_gpio_num = GPIO_NUM_NC,
                .levels = { .reset = 0, .interrupt = 0 },
                .flags  = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 },
            };
            ret = esp_lcd_touch_new_i2c_gt911(tp_io, &tp_cfg, &s_tp_handle);
        }
    }

    if (ret == ESP_OK && s_tp_handle != NULL) {
        g_p4_touch_connected = true;
        ESP_LOGI(TAG, "GT911 capacitive touch initialized (SDA=%d, SCL=%d)",
                 (int)JC1060_TOUCH_SDA_GPIO, (int)JC1060_TOUCH_SCL_GPIO);
    } else {
        ESP_LOGW(TAG, "GT911 touch init warning: %s", esp_err_to_name(ret));
    }
}

static void display_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    if (s_panel_handle) {
        if (s_flush_sem) {
            xSemaphoreTake(s_flush_sem, 0);
        }
        esp_lcd_panel_draw_bitmap(s_panel_handle,
                                  area->x1, area->y1,
                                  area->x2 + 1, area->y2 + 1,
                                  px_map);
        if (s_flush_sem) {
            xSemaphoreTake(s_flush_sem, pdMS_TO_TICKS(100));
        }
    }
    lv_display_flush_ready(disp);
}

static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    if (s_tp_handle) {
        esp_lcd_touch_read_data(s_tp_handle);
        esp_lcd_touch_point_data_t pt[1];
        uint8_t cnt = 0;
        if (esp_lcd_touch_get_data(s_tp_handle, pt, &cnt, 1) == ESP_OK && cnt > 0) {
            data->point.x = (int32_t)pt[0].x;
            data->point.y = (int32_t)pt[0].y;
            data->state = LV_INDEV_STATE_PRESSED;
            g_p4_touch_reports++;
            return;
        }
    }
    data->state = LV_INDEV_STATE_RELEASED;
}

static void gui_task(void *arg)
{
    (void)arg;
    init_board_display_and_touch();

    lv_init();
    lv_tick_set_cb(vgp_plat_now_ms);

    lv_display_t *disp = lv_display_create((int32_t)DISP_HOR_RES, (int32_t)DISP_VER_RES);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_draw_buf, NULL, sizeof(s_draw_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, display_flush_cb);

    lv_group_t *kbd_group = lv_group_create();
    lv_indev_t *touch_in = lv_indev_create();
    lv_indev_set_type(touch_in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch_in, touch_read_cb);

    size_t json_len = 0u;
    const char *json = load_initial_project_json(&json_len);
    if (!vgp_runtime_init(json, json_len, DISP_HOR_RES, DISP_VER_RES, kbd_group)) {
        ESP_LOGE(TAG, "project.json parse failed: %s", vgp_runtime_last_error());
    }

    uint32_t last_ui_sync_ms = 0u;
    for (;;) {
        const char *ota_json = NULL;
        size_t ota_len = 0u;
        if (esp_http_ops_take_ota(&ota_json, &ota_len)) {
            bool ok = vgp_runtime_is_active()
                ? vgp_runtime_reload(ota_json, ota_len)
                : vgp_runtime_init(ota_json, ota_len, DISP_HOR_RES, DISP_VER_RES, kbd_group);
            esp_http_ops_ota_done(ok);
        }

        uint32_t now = vgp_plat_now_ms();
        if ((uint32_t)(now - last_ui_sync_ms) >= 250u) {
            last_ui_sync_ms = now;
            vgp_runtime_update();
            lv_mem_monitor_t mon;
            memset(&mon, 0, sizeof(mon));
            lv_mem_monitor(&mon);
            g_p4_lvgl_heap_free = (mon.free_size > 0u)
                ? (uint32_t)mon.free_size
                : (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }

        uint32_t wait_ms = lv_timer_handler();
        if (wait_ms < 5u) wait_ms = 5u;
        if (wait_ms > 15u) wait_ms = 15u;
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    init_storage_spiffs();
    load_wifi_config_file();
    sys_clock_init(s_wifi_cfg.tz_offset);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Start GUI on Core 1 first so display always comes up even if Wi-Fi is unconfigured */
    xTaskCreatePinnedToCore(gui_task, "vgp_gui", 16384, NULL, 5, NULL, 1);

    /* Start ESP32-C6 Wi-Fi STA asynchronously on Core 0 */
    xTaskCreatePinnedToCore(wifi_init_task, "vgp_wifi", 8192, NULL, 4, NULL, 0);

    /* Configure SNTP once Wi-Fi obtains an IP */
    esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_wifi_cfg.ntp_server);
    sntp_cfg.sync_cb = sntp_sync_cb;
    esp_netif_sntp_init(&sntp_cfg);

    esp_http_ops_start(s_wifi_cfg.ops_token[0] ? s_wifi_cfg.ops_token : NULL);

    /* Pin Modbus/IO polling to Core 0 */
    xTaskCreatePinnedToCore(vgp_modbus_task, "vgp_modbus", 8192, NULL, 6, NULL, 0);
}

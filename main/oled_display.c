// SSD1306 status display (I2C, 128x64 or 128x32).
//   Line 1: host name
//   Line 2: mode (AP / STA)
//   Line 3: management IP
// Settings (NVS, defaults from Kconfig): oled_en, oled_sda, oled_scl, oled_addr.
// If no display answers on the I2C bus the driver releases the pins and exits.

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_console.h"
#include "esp_netif.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "router_globals.h"
#include "oled_display.h"
#include "oled_font5x7.h"

static const char *TAG = "oled";

#define OLED_WIDTH   128
#define OLED_HEIGHT  CONFIG_OLED_HEIGHT
#define OLED_PAGES   (OLED_HEIGHT / 8)

typedef struct {
    int enabled;
    int sda;
    int scl;
    int addr;
} oled_cfg_t;

static oled_cfg_t cfg;
static i2c_master_bus_handle_t bus;
static i2c_master_dev_handle_t dev;
static uint8_t fb[OLED_WIDTH * OLED_PAGES];   // page-major: fb[page * 128 + x], bit0 = top

/* ---------- SSD1306 low level ---------- */

static esp_err_t oled_cmd(const uint8_t *cmds, size_t n)
{
    uint8_t buf[16];
    if (n + 1 > sizeof(buf)) return ESP_ERR_INVALID_SIZE;
    buf[0] = 0x00;                       // control byte: command stream
    memcpy(buf + 1, cmds, n);
    return i2c_master_transmit(dev, buf, n + 1, 100);
}

static esp_err_t oled_flush(void)
{
    static uint8_t line[OLED_WIDTH + 1];
    for (int page = 0; page < OLED_PAGES; page++) {
        const uint8_t set_pos[] = { 0xB0 | page, 0x00, 0x10 };   // page, column 0
        esp_err_t err = oled_cmd(set_pos, sizeof(set_pos));
        if (err != ESP_OK) return err;
        line[0] = 0x40;                  // control byte: data stream
        memcpy(line + 1, &fb[page * OLED_WIDTH], OLED_WIDTH);
        err = i2c_master_transmit(dev, line, sizeof(line), 100);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t oled_panel_init(void)
{
    const uint8_t com_pins = (OLED_HEIGHT == 64) ? 0x12 : 0x02;
    const uint8_t init[] = {
        0xAE,                       // display off
        0xD5, 0x80,                 // clock divide / oscillator
        0xA8, OLED_HEIGHT - 1,      // multiplex ratio
        0xD3, 0x00,                 // display offset
        0x40,                       // start line 0
        0x8D, 0x14,                 // charge pump on
        0x20, 0x02,                 // page addressing mode
        0xA1,                       // segment remap (column 127 = SEG0)
        0xC8,                       // COM scan direction remapped
        0xDA, com_pins,             // COM pins configuration
        0x81, 0xCF,                 // contrast
        0xD9, 0xF1,                 // pre-charge
        0xDB, 0x40,                 // VCOMH deselect
        0xA4,                       // follow RAM content
        0xA6,                       // normal (not inverted)
        0xAF,                       // display on
    };
    // sent in small chunks: every command (with its argument) stays inside one transfer
    size_t i = 0;
    while (i < sizeof(init)) {
        size_t n = (init[i] == 0xD5 || init[i] == 0xA8 || init[i] == 0xD3 || init[i] == 0x8D ||
                    init[i] == 0x20 || init[i] == 0xDA || init[i] == 0x81 || init[i] == 0xD9 ||
                    init[i] == 0xDB) ? 2 : 1;
        esp_err_t err = oled_cmd(&init[i], n);
        if (err != ESP_OK) return err;
        i += n;
    }
    return ESP_OK;
}

/* ---------- drawing ---------- */

static void fb_clear(void) { memset(fb, 0, sizeof(fb)); }

static inline void fb_pixel(int x, int y)
{
    if (x < 0 || x >= OLED_WIDTH || y < 0 || y >= OLED_HEIGHT) return;
    fb[(y >> 3) * OLED_WIDTH + x] |= (uint8_t)(1u << (y & 7));
}

static void draw_char(int x, int y, char c, int scale)
{
    if (c < 0x20 || c > 0x7E) c = '?';
    const uint8_t *g = oled_font5x7[c - 0x20];
    for (int col = 0; col < 5; col++) {
        for (int row = 0; row < 7; row++) {
            if (!(g[col] & (1u << row))) continue;
            for (int dx = 0; dx < scale; dx++)
                for (int dy = 0; dy < scale; dy++)
                    fb_pixel(x + col * scale + dx, y + row * scale + dy);
        }
    }
}

// Draw one text line. 2x size if the text fits (64-px-high panels only), else 1x.
// Text that is too long even at 1x is cut off at the display edge.
static void draw_line(int index, const char *text)
{
    int len = (int)strlen(text);
    int scale = (OLED_HEIGHT >= 64 && len * 12 <= OLED_WIDTH) ? 2 : 1;
    int y = index * (OLED_HEIGHT / 3);
    for (int i = 0; i < len; i++) {
        int x = i * 6 * scale;
        if (x >= OLED_WIDTH) break;
        draw_char(x, y, text[i], scale);
    }
}

/* ---------- content ---------- */

static void build_lines(char *l1, char *l2, char *l3, size_t n)
{
    snprintf(l1, n, "%s", (hostname && hostname[0]) ? hostname : "(no hostname)");
    snprintf(l2, n, "Mode: %s", wifi_sta_mode ? "STA" : "AP");

    esp_netif_ip_info_t info = { 0 };
    if (br_netif != NULL && esp_netif_get_ip_info(br_netif, &info) == ESP_OK && info.ip.addr != 0) {
        snprintf(l3, n, IPSTR, IP2STR(&info.ip));
    } else {
        snprintf(l3, n, "no IP yet");
    }
}

static void oled_task(void *arg)
{
    char prev[3][40] = {{0}};
    for (;;) {
        char l1[40], l2[40], l3[40];
        build_lines(l1, l2, l3, sizeof(l1));
        if (strcmp(l1, prev[0]) || strcmp(l2, prev[1]) || strcmp(l3, prev[2])) {
            fb_clear();
            draw_line(0, l1);
            draw_line(1, l2);
            draw_line(2, l3);
            if (oled_flush() != ESP_OK) {
                ESP_LOGW(TAG, "I2C write failed, will retry");
                prev[0][0] = '\0';          // force a redraw on the next round
                prev[1][0] = '\0';
            } else {
                strlcpy(prev[0], l1, sizeof(prev[0]));
                strlcpy(prev[1], l2, sizeof(prev[1]));
                strlcpy(prev[2], l3, sizeof(prev[2]));
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ---------- setup ---------- */

static void load_cfg(void)
{
    cfg.enabled = CONFIG_OLED_ENABLED;
    cfg.sda     = CONFIG_OLED_SDA_GPIO;
    cfg.scl     = CONFIG_OLED_SCL_GPIO;
    cfg.addr    = CONFIG_OLED_I2C_ADDR;
    get_config_param_int("oled_en", &cfg.enabled);
    get_config_param_int("oled_sda", &cfg.sda);
    get_config_param_int("oled_scl", &cfg.scl);
    get_config_param_int("oled_addr", &cfg.addr);
}

static void oled_start(void)
{
    if (!GPIO_IS_VALID_OUTPUT_GPIO(cfg.sda) || !GPIO_IS_VALID_OUTPUT_GPIO(cfg.scl) || cfg.sda == cfg.scl) {
        ESP_LOGW(TAG, "Invalid I2C pins SDA=%d SCL=%d - display disabled (use 'oled pins <sda> <scl>')",
                 cfg.sda, cfg.scl);
        return;
    }

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = cfg.sda,
        .scl_io_num = cfg.scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        ESP_LOGW(TAG, "Could not create I2C bus on SDA=%d SCL=%d", cfg.sda, cfg.scl);
        return;
    }

    if (i2c_master_probe(bus, (uint16_t)cfg.addr, 200) != ESP_OK) {
        ESP_LOGW(TAG, "No display found at I2C address 0x%02x (SDA=%d SCL=%d) - disabled", cfg.addr, cfg.sda, cfg.scl);
        i2c_del_master_bus(bus);
        bus = NULL;
        gpio_reset_pin(cfg.sda);
        gpio_reset_pin(cfg.scl);
        return;
    }

    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = (uint16_t)cfg.addr,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) != ESP_OK || oled_panel_init() != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 initialisation failed");
        return;
    }

    ESP_LOGI(TAG, "SSD1306 %dx%d on SDA=%d SCL=%d addr=0x%02x", OLED_WIDTH, OLED_HEIGHT, cfg.sda, cfg.scl, cfg.addr);
    xTaskCreate(oled_task, "oled", 3072, NULL, 3, NULL);
}

/* ---------- console command ---------- */

static int oled_cmd_fn(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[1], "status") == 0) {
        printf("OLED (SSD1306 128x%d): %s, SDA=GPIO%d, SCL=GPIO%d, address 0x%02x, %s\n", OLED_HEIGHT,
               cfg.enabled ? "enabled" : "disabled", cfg.sda, cfg.scl, cfg.addr,
               dev ? "display running" : "no display active");
        printf("Usage: oled <enable|disable|pins <sda> <scl>|addr <0x3c|0x3d>>  (restart to apply)\n");
        return 0;
    }
    if (strcmp(argv[1], "enable") == 0 || strcmp(argv[1], "disable") == 0) {
        int en = (argv[1][0] == 'e');
        esp_err_t err = set_config_param_int("oled_en", en);
        if (err == ESP_OK) printf("OLED %s. Restart to apply.\n", en ? "enabled" : "disabled");
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "pins") == 0 && argc == 4) {
        int sda = atoi(argv[2]), scl = atoi(argv[3]);
        if (!GPIO_IS_VALID_OUTPUT_GPIO(sda) || !GPIO_IS_VALID_OUTPUT_GPIO(scl) || sda == scl) {
            printf("Invalid pins.\n");
            return 1;
        }
        esp_err_t err = set_config_param_int("oled_sda", sda);
        if (err == ESP_OK) err = set_config_param_int("oled_scl", scl);
        if (err == ESP_OK) printf("OLED pins SDA=GPIO%d SCL=GPIO%d. Restart to apply.\n", sda, scl);
        return err == ESP_OK ? 0 : 1;
    }
    if (strcmp(argv[1], "addr") == 0 && argc == 3) {
        long a = strtol(argv[2], NULL, 0);
        if (a < 0x08 || a > 0x77) {
            printf("Invalid I2C address (0x08..0x77).\n");
            return 1;
        }
        esp_err_t err = set_config_param_int("oled_addr", (int)a);
        if (err == ESP_OK) printf("OLED address 0x%02lx. Restart to apply.\n", a);
        return err == ESP_OK ? 0 : 1;
    }
    printf("Usage: oled <status|enable|disable|pins <sda> <scl>|addr <0x3c|0x3d>>\n");
    return 1;
}

void oled_display_init(void)
{
    load_cfg();

    const esp_console_cmd_t cmd = {
        .command = "oled",
        .help = "SSD1306 status display: status | enable | disable | pins <sda> <scl> | addr <0x3c|0x3d>",
        .hint = NULL,
        .func = &oled_cmd_fn,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));

    if (cfg.enabled) {
        oled_start();
    } else {
        ESP_LOGI(TAG, "SSD1306 display disabled");
    }
}

// SSD1306 128x64 / 128x32 I2C status display: hostname, mode (AP/STA), management IP.
#pragma once

// Registers the 'oled' console command and starts the display task (if enabled).
// Call after esp_console_init() and after the bridge has been initialised.
void oled_display_init(void);

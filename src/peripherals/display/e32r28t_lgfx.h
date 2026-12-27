#pragma once

#if defined(ENABLE_DISPLAY) && ENABLE_DISPLAY

#include <LovyanGFX.hpp>

#ifndef DISPLAY_USE_ST7789
    #define DISPLAY_USE_ST7789 false
#endif

#ifndef DISPLAY_INVERT
    #define DISPLAY_INVERT false
#endif

#ifndef DISPLAY_RGB_ORDER
    #define DISPLAY_RGB_ORDER false
#endif

#ifndef DISPLAY_BL_PIN
    #define DISPLAY_BL_PIN 21
#endif

class LGFX_E32R28T final : public lgfx::LGFX_Device
{
#if DISPLAY_USE_ST7789
    lgfx::Panel_ST7789 panelInstance;
#else
    lgfx::Panel_ILI9341 panelInstance;
#endif
    lgfx::Bus_SPI busInstance;
    lgfx::Light_PWM lightInstance;
    lgfx::Touch_XPT2046 touchInstance;

public:
    LGFX_E32R28T()
    {
        // TFT SPI bus (E32R28T / CYD HSPI)
        {
            auto cfg = busInstance.config();
            cfg.spi_host = HSPI_HOST;
            cfg.spi_mode = 0;
            cfg.freq_write = 40000000;
            cfg.freq_read = 16000000;
            cfg.spi_3wire = false;
            cfg.use_lock = true;
            cfg.dma_channel = SPI_DMA_CH_AUTO;
            cfg.pin_sclk = 14;
            cfg.pin_mosi = 13;
            cfg.pin_miso = 12;
            cfg.pin_dc = 2;
            busInstance.config(cfg);
            panelInstance.setBus(&busInstance);
        }

        // 240x320 TFT Panel
        {
            auto cfg = panelInstance.config();
            cfg.pin_cs = 15;
            cfg.pin_rst = -1; // Shared with ESP32 EN
            cfg.pin_busy = -1;
            cfg.memory_width = 240;
            cfg.memory_height = 320;
            cfg.panel_width = 240;
            cfg.panel_height = 320;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.offset_rotation = 0;
            cfg.dummy_read_pixel = 8;
            cfg.dummy_read_bits = 1;
            cfg.readable = true;
            cfg.invert = DISPLAY_INVERT;
            cfg.rgb_order = DISPLAY_RGB_ORDER;
            cfg.dlen_16bit = false;
            cfg.bus_shared = false;
            panelInstance.config(cfg);
        }

        // Backlight PWM (IO21)
        {
            auto cfg = lightInstance.config();
            cfg.pin_bl = DISPLAY_BL_PIN;
            cfg.invert = false;
            cfg.freq = 44100;
            cfg.pwm_channel = 7;
            lightInstance.config(cfg);
            panelInstance.setLight(&lightInstance);
        }

        // Resistive touch (XPT2046) via software SPI (avoids colliding with HSPI TFT and VSPI SD)
        {
            auto cfg = touchInstance.config();
            cfg.x_min = 300;
            cfg.x_max = 3900;
            cfg.y_min = 200;
            cfg.y_max = 3800;
            cfg.pin_int = 36;
            cfg.bus_shared = false;
            cfg.offset_rotation = 4; // Flip Y axis so touch matches portrait rotation 0 (Panel_Device vflip bit)
            cfg.spi_host = -1;
            cfg.freq = 1000000;
            cfg.pin_sclk = 25;
            cfg.pin_mosi = 32;
            cfg.pin_miso = 39;
            cfg.pin_cs = 33;
            touchInstance.config(cfg);
            panelInstance.setTouch(&touchInstance);
        }

        setPanel(&panelInstance);
    }
};

#endif

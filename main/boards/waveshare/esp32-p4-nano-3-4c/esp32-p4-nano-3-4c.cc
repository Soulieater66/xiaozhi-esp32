#include "sdkconfig.h"

#if CONFIG_XIAOZHI_NETWORK_ETHERNET
#include "ethernet_board.h"
#else
#include "wifi_board.h"
#endif
#include "codecs/es8311_audio_codec.h"
#include "application.h"
#include "display/lcd_display.h"
#include "display/lvgl_display/lvgl_theme.h"
// #include "display/no_display.h"
#include "button.h"
#include <time.h>


#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_ldo_regulator.h"

#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_jd9365.h"
#include "lcd_init_cmds.h"
#include "config.h"

#include <esp_log.h>
#include <driver/i2c_master.h>
#include <esp_lvgl_port.h>
#include "esp_lcd_touch_gt911.h"
#define TAG "WaveshareEsp32p4nano34C"

#if CONFIG_XIAOZHI_NETWORK_ETHERNET
using WaveshareEsp32p4nano34CBase = EthernetBoard;
#else
using WaveshareEsp32p4nano34CBase = WifiBoard;
#endif

class CustomBacklight : public Backlight {
public:
    CustomBacklight(i2c_master_bus_handle_t i2c_handle)
        : Backlight(), i2c_handle_(i2c_handle) {
        // Register the PMIC I2C device once and reuse the handle.
        // (The old code added a new device on every brightness step and never
        // removed it, leaking handles during fade transitions.)
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = 0x45,     // PMIC 7-bit address
            .scl_speed_hz = 100000,
        };
        esp_err_t err = i2c_master_bus_add_device(i2c_handle_, &dev_cfg, &pmic_dev_);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to add backlight I2C device: %s", esp_err_to_name(err));
            pmic_dev_ = nullptr;
        }
    }

protected:
    i2c_master_bus_handle_t i2c_handle_;
    i2c_master_dev_handle_t pmic_dev_ = nullptr;

    virtual void SetBrightnessImpl(uint8_t brightness) override {
        if (pmic_dev_ == nullptr) {
            return;
        }
        uint8_t data[2] = {0x96, brightness};
        esp_err_t err = i2c_master_transmit(pmic_dev_, data, sizeof(data), -1);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to transmit brightness: %s", esp_err_to_name(err));
        }
    }
};

class WaveshareEsp32p4nano34C : public WaveshareEsp32p4nano34CBase {
private:
    // Standby: after this much idle time, dim the backlight to kStandbyBrightness
    // (NEVER fully off) and show the idle clock face. Touch restores the saved
    // brightness but KEEPS the clock; only voice (non-idle) switches to emoji.
    static constexpr uint32_t kStandbyTimeoutMs = 1 * 60 * 1000;  // 1 minute
    static constexpr uint8_t kStandbyBrightness = 5;              // 5% standby

    i2c_master_bus_handle_t codec_i2c_bus_;
    Button boot_button_;
    LcdDisplay *display__;
    CustomBacklight *backlight_;
    lv_timer_t* standby_timer_ = nullptr;
    bool standby_dimmed_ = false;
    int64_t last_activity_us_ = 0;  // last voice/touch activity (esp_timer us)
    // Idle clock face: full-screen overlay on the top layer, shown only when idle.
    lv_obj_t* clock_panel_ = nullptr;
    lv_obj_t* clock_time_label_ = nullptr;
    lv_obj_t* clock_date_label_ = nullptr;
    lv_obj_t* clock_week_label_ = nullptr;
    int last_clock_min_ = -1;
    int last_clock_day_ = -1;

    void InitializeScreenOffTimer() {
        // Obsolete: standby tick now runs as an lv_timer inside the LVGL task
        // (see InitializeClockUI). Kept as a no-op to avoid touching the ctor.
        last_activity_us_ = esp_timer_get_time();
    }

    void CheckStandby() {
        auto& app = Application::GetInstance();
        auto state = app.GetDeviceState();
        // Any non-idle state (booting, Wi-Fi config, listening, speaking,
        // notifying, OTA...) counts as activity: full brightness + emoji UI.
        bool voice_active = (state != kDeviceStateIdle && state != kDeviceStateUnknown);

        // LVGL tracks the time since the last touch/input event.
        // NOTE: this runs as an lv_timer callback INSIDE the LVGL task, so no
        // port lock is needed — earlier esp_timer+lock polling stalled behind
        // the heavy 500px gif emote animation (lock contention = sluggish
        // clock/emoji switching and touch failing to restore brightness).
        uint32_t inactive_ms = lv_display_get_inactive_time(lv_display_get_default());
        // Idle clock face: show when idle, hide otherwise (emoji shows through).
        if (clock_panel_ != nullptr) {
            if (state == kDeviceStateIdle) {
                UpdateClockFace();
                if (lv_obj_has_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN)) {
                    lv_obj_remove_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
                }
            } else if (!lv_obj_has_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN)) {
                lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        // Track the most recent activity (voice OR touch). Touch keeps the clock
        // face but restores saved brightness and restarts the dim countdown;
        // only voice (non-idle state) switches back to the emoji UI.
        int64_t now_us = esp_timer_get_time();
        if (voice_active) {
            last_activity_us_ = now_us;
        } else if (inactive_ms != UINT32_MAX) {
            int64_t last_touch_us = now_us - (int64_t)inactive_ms * 1000;
            if (last_touch_us > last_activity_us_) {
                last_activity_us_ = last_touch_us;
            }
        }
        bool idle_long = (state == kDeviceStateIdle) &&
                         (now_us - last_activity_us_ > (int64_t)kStandbyTimeoutMs * 1000);

        // If something else (e.g. server MCP) raised brightness, resync our flag.
        if (standby_dimmed_ && backlight_->brightness() > kStandbyBrightness) {
            standby_dimmed_ = false;
        }

        if (voice_active || !idle_long) {
            if (standby_dimmed_) {
                ESP_LOGI(TAG, "Standby wake (state=%d, idle=%lld ms)",
                         (int)state, (long long)((now_us - last_activity_us_) / 1000));
                backlight_->RestoreBrightness();
                standby_dimmed_ = false;
            }
        } else if (!standby_dimmed_) {
            ESP_LOGI(TAG, "Standby dim to %u%% after %lu s idle",
                     (unsigned)kStandbyBrightness, (unsigned long)(kStandbyTimeoutMs / 1000));
            backlight_->SetBrightness(kStandbyBrightness);  // dim, NEVER fully off
            standby_dimmed_ = true;
        }
    }

    void InitializeClockUI() {
        if (!lvgl_port_lock(100)) {
            return;
        }
        clock_panel_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(clock_panel_);
        lv_obj_set_size(clock_panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT);
        lv_obj_center(clock_panel_);
        lv_obj_set_style_bg_color(clock_panel_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(clock_panel_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(clock_panel_, 0, 0);
        lv_obj_set_style_radius(clock_panel_, 0, 0);
        lv_obj_clear_flag(clock_panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(clock_panel_, LV_OBJ_FLAG_CLICKABLE);

        // Chinese font for date/weekday (fall back to built-in if not ready).
        const lv_font_t* cn_font = &lv_font_montserrat_14;
        auto theme = LvglThemeManager::GetInstance().GetTheme("dark");
        if (theme && theme->text_font()) {
            cn_font = theme->text_font()->font();
        }

        clock_time_label_ = lv_label_create(clock_panel_);
        lv_obj_set_style_text_font(clock_time_label_, &lv_font_montserrat_48, 0);
        lv_obj_set_style_text_color(clock_time_label_, lv_color_white(), 0);
        lv_label_set_text(clock_time_label_, "00:00");
        lv_obj_set_style_transform_zoom(clock_time_label_, 560, 0);  // ~2.2x => ~105px digits
        lv_obj_align(clock_time_label_, LV_ALIGN_CENTER, 0, -70);

        clock_date_label_ = lv_label_create(clock_panel_);
        lv_obj_set_style_text_font(clock_date_label_, cn_font, 0);
        lv_obj_set_style_text_color(clock_date_label_, lv_color_hex(0xCCCCCC), 0);
        lv_label_set_text(clock_date_label_, " ");
        lv_obj_align(clock_date_label_, LV_ALIGN_CENTER, 0, 70);

        clock_week_label_ = lv_label_create(clock_panel_);
        lv_obj_set_style_text_font(clock_week_label_, cn_font, 0);
        lv_obj_set_style_text_color(clock_week_label_, lv_color_hex(0xCCCCCC), 0);
        lv_label_set_text(clock_week_label_, " ");
        lv_obj_align(clock_week_label_, LV_ALIGN_CENTER, 0, 120);

        lv_obj_add_flag(clock_panel_, LV_OBJ_FLAG_HIDDEN);
        // Standby tick: run CheckStandby as an LVGL-task timer (250ms). No port
        // lock involved, so the gif emote animation can never stall it.
        standby_timer_ = lv_timer_create([](lv_timer_t* t) {
            static_cast<WaveshareEsp32p4nano34C*>(lv_timer_get_user_data(t))->CheckStandby();
        }, 250, this);
        lvgl_port_unlock();
    }

    // Runs inside the LVGL task via standby_timer_ (no port lock needed).
    void UpdateClockFace() {
        time_t now = time(NULL);
        struct tm* t = localtime(&now);
        if (t == nullptr || t->tm_year < 2025 - 1900) {
            return;  // system time not synced yet
        }
        int cur_min = t->tm_hour * 60 + t->tm_min;
        if (cur_min != last_clock_min_) {
            last_clock_min_ = cur_min;
            char buf[16];
            strftime(buf, sizeof(buf), "%H:%M", t);  // 24-hour
            lv_label_set_text(clock_time_label_, buf);
            lv_obj_update_layout(clock_time_label_);
            lv_obj_set_style_transform_pivot_x(clock_time_label_, lv_obj_get_width(clock_time_label_) / 2, 0);
            lv_obj_set_style_transform_pivot_y(clock_time_label_, lv_obj_get_height(clock_time_label_) / 2, 0);
        }
        if (t->tm_mday != last_clock_day_) {
            last_clock_day_ = t->tm_mday;
            // Re-fetch the current Chinese font (it may load from assets after boot).
            auto theme = LvglThemeManager::GetInstance().GetTheme("dark");
            if (theme && theme->text_font()) {
                const lv_font_t* cn = theme->text_font()->font();
                lv_obj_set_style_text_font(clock_date_label_, cn, 0);
                lv_obj_set_style_text_font(clock_week_label_, cn, 0);
            }
            char dbuf[48];
            snprintf(dbuf, sizeof(dbuf), "%d月%d日", t->tm_mon + 1, t->tm_mday);
            lv_label_set_text(clock_date_label_, dbuf);
            static const char* week[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
            lv_label_set_text(clock_week_label_, week[t->tm_wday]);
        }
    }

    void InitializeCodecI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &codec_i2c_bus_));
    }

    static esp_err_t bsp_enable_dsi_phy_power(void) {
#if MIPI_DSI_PHY_PWR_LDO_CHAN > 0
        // Turn on the power for MIPI DSI PHY, so it can go from "No Power" state to "Shutdown" state
        static esp_ldo_channel_handle_t phy_pwr_chan = NULL;
        esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = MIPI_DSI_PHY_PWR_LDO_CHAN,
            .voltage_mv = MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV,
        };
        esp_ldo_acquire_channel(&ldo_cfg, &phy_pwr_chan);
        ESP_LOGI(TAG, "MIPI DSI PHY Powered on");
#endif // BSP_MIPI_DSI_PHY_PWR_LDO_CHAN > 0

        return ESP_OK;
    }

    void InitializeLCD() {
        uint8_t chip_addr = 0x45;
        uint8_t write_cmds[4][2] = {{0x95, 0x11}, {0x95, 0x17}, {0x96, 0x00}, {0x96, 0xFF}};
        i2c_device_config_t i2c_dev_conf = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = chip_addr,
            .scl_speed_hz = 100000,
        };
        i2c_master_dev_handle_t dev_handle = NULL;
        if (i2c_master_bus_add_device(codec_i2c_bus_, &i2c_dev_conf, &dev_handle) == ESP_OK)
        {
            for (uint8_t i = 0; i < 4; i++)
            {
                i2c_master_transmit(dev_handle, write_cmds[i], 2, 50);
            }
            i2c_master_bus_rm_device(dev_handle);
        }

        bsp_enable_dsi_phy_power();
        esp_lcd_panel_io_handle_t io = NULL;
        esp_lcd_panel_handle_t disp_panel = NULL;

        esp_lcd_dsi_bus_handle_t mipi_dsi_bus = NULL;
        esp_lcd_dsi_bus_config_t bus_config = {
            .bus_id = 0,
            .num_data_lanes = 2,
            .lane_bit_rate_mbps = 1500,
        };
        esp_lcd_new_dsi_bus(&bus_config, &mipi_dsi_bus);

        ESP_LOGI(TAG, "Install MIPI DSI LCD control panel");
        // we use DBI interface to send LCD commands and parameters
        esp_lcd_dbi_io_config_t dbi_config = JD9365_PANEL_IO_DBI_CONFIG();
        esp_lcd_new_panel_io_dbi(mipi_dsi_bus, &dbi_config, &io);

        esp_lcd_dpi_panel_config_t dpi_config = {
            .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
            .dpi_clock_freq_mhz = 48,
            .in_color_format = LCD_COLOR_FMT_RGB565,
            .out_color_format = LCD_COLOR_FMT_RGB565,
            .num_fbs = 1,
            .video_timing = {
                .h_size = 800,
                .v_size = 800,
                .hsync_pulse_width = 6,
                .hsync_back_porch = 40,
                .hsync_front_porch = 120,
                .vsync_pulse_width = 4,
                .vsync_back_porch = 12,
                .vsync_front_porch = 16,
            },
        };

        jd9365_vendor_config_t vendor_config = {
            .init_cmds = lcd_init_cmds,
            .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
            .mipi_config = {
                .dsi_bus = mipi_dsi_bus,
                .dpi_config = &dpi_config,
                .lane_num = 2,
            },
        };

        const esp_lcd_panel_dev_config_t lcd_dev_config = {
            .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
            .bits_per_pixel = 16,
            .reset_gpio_num = PIN_NUM_LCD_RST,
            .vendor_config = &vendor_config,
        };
        esp_lcd_new_panel_jd9365(io, &lcd_dev_config, &disp_panel);
        esp_lcd_panel_reset(disp_panel);
        esp_lcd_panel_init(disp_panel);

        display__ = new MipiLcdDisplay(io, disp_panel, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                       DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
        backlight_ = new CustomBacklight(codec_i2c_bus_);
        backlight_->RestoreBrightness();
    }
    void InitializeTouch()
    {
        esp_lcd_touch_handle_t tp;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_WIDTH,
            .y_max = DISPLAY_HEIGHT,
            .rst_gpio_num = GPIO_NUM_NC,
            .int_gpio_num = GPIO_NUM_NC,
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = 0,
                .mirror_x = 0,
                .mirror_y = 0,
            },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_config = {
            .dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS, 
            .control_phase_bytes = 1,
            .dc_bit_offset = 0,
            .lcd_cmd_bits = 16,                            
            .flags =
            {
                .disable_control_phase = 1,
            }
	    };
        tp_io_config.scl_speed_hz = 100 * 1000;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_config, &tp_io_handle));
        ESP_LOGI(TAG, "Initialize touch controller (GT928)");
        esp_err_t terr = esp_lcd_touch_new_i2c_gt911(tp_io_handle, &tp_cfg, &tp);
        if (terr != ESP_OK) {
            ESP_LOGW(TAG, "GT928 not responding at 0x5D (err=%s), try 0x14", esp_err_to_name(terr));
            esp_lcd_panel_io_del(tp_io_handle);
            tp_io_config.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
            ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(codec_i2c_bus_, &tp_io_config, &tp_io_handle));
            terr = esp_lcd_touch_new_i2c_gt911(tp_io_handle, &tp_cfg, &tp);
        }
        if (terr == ESP_OK) {
            const lvgl_port_touch_cfg_t touch_cfg = {
                .disp = lv_display_get_default(),
                .handle = tp,
            };
            lvgl_port_add_touch(&touch_cfg);
            ESP_LOGI(TAG, "Touch panel initialized successfully");
        } else {
            ESP_LOGW(TAG, "Touch init failed (%s), running without touch", esp_err_to_name(terr));
        }
    }
    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
#if CONFIG_XIAOZHI_NETWORK_ETHERNET
            if (app.GetDeviceState() != kDeviceStateStarting) {
                app.ToggleChatState();
            }
#else
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
#endif
        });
    }

public:
    WaveshareEsp32p4nano34C() :
        boot_button_(BOOT_BUTTON_GPIO) {
        InitializeCodecI2c();
        InitializeLCD();
        InitializeTouch();
        InitializeButtons();
        InitializeClockUI();
        InitializeScreenOffTimer();
    }

    virtual AudioCodec *GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(codec_i2c_bus_, I2C_NUM_1, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                                            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN,
                                            AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual Display *GetDisplay() override {
        return display__;
    }


    virtual Backlight *GetBacklight() override {
         return backlight_;
     }

};

DECLARE_BOARD(WaveshareEsp32p4nano34C);

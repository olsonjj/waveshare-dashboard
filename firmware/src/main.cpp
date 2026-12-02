/*
 * main.cpp — the board is a pure renderer: socket parse + draw, nothing
 * else. During the RGB-ghost diagnosis this firmware runs workload-minimal
 * (no diagnostic overlays; see docs/GHOSTING_INVESTIGATION.md and
 * docs/NOTES.md). Periodic work: LVGL render/flush, the task-WDT feed,
 * 1 s clock/chart/push-stream updates, and a ~5 s [hb] heartbeat.
 * -DDBG1_NO_WIFI compiles the data layer out (A/B builds).
 */
#include <Arduino.h>
#include <esp_display_panel.hpp>
#include <esp_err.h>
#include <esp_task_wdt.h>

#include <lvgl.h>

#include "boot_watchdog.h"
#include "esp_lv_adapter_arduino.h"
#include "dashboard_ui.h"
#include "fw_version.h"
#include "ota_board.h"
#include "ota_receiver.h"       /* transfer-active probe (reboot re-check) */
#include "push_client.h"

using namespace esp_panel::drivers;
using namespace esp_panel::board;

/* The pushed epoch is the sole time source; this is only the TZ
 * rendering rule (DST-aware), used before any localtime()/mktime(). */
static const char *TZ_PACIFIC = "PST8PDT,M3.2.0,M11.1.0";

/* SYSTEM-tab soft reboot (escape hatch — the board lives in a case):
 * the dashboard latched the 3 s hold under its guards and is showing
 * the "Rebooting" notice; dwell so the 1 Hz coalesce timer renders it,
 * then restart from loop() (the WDT feeder — never from an LVGL event
 * callback). Same notice dwell as the OTA reboot path. */
static const uint32_t SOFT_REBOOT_NOTICE_MS = 3UL * 1000UL;

static void soft_reboot_pump(void)
{
    if (!dashboard_ui_take_reboot_request()) return;
    /* Belt-and-braces: re-check both guards at the abort point itself, so
     * the "no restart inside the pending/selfcheck window" property holds
     * under ALL interleavings of flag raise and consume. A rejected abort
     * just discards the request — the button can be re-held later. */
    if (ota_receiver_progress(nullptr, nullptr) || ota_board_pending_verify()) {
        Serial.println("[sys] soft reboot aborted - OTA guard re-check failed");
        Serial.flush();
        return;
    }
    Serial.println("[sys] soft reboot requested — restarting");
    Serial.flush();
    delay(SOFT_REBOOT_NOTICE_MS);
    Serial.println("[sys] rebooting");
    ESP.restart();
}

void setup()
{
    /* FIRST thing (ticket 07): reconfigure the boot-time TWDT (the
     * vendored sdkconfig inits it at 5 s) to the 120 s posture in
     * boot_watchdog.h so the commit dark-minute (<= 60 s, loop task
     * blocked) stays inside budget. Field-by-field form stays valid
     * under both C standards. Idle CPU0 matches the shipped posture;
     * panic-on turns a trip into a real reset — the rollback path for a
     * pending-verify image. An arming failure aborts (ESP_ERROR_CHECK):
     * an unwatched image is the worse failure mode. */
    esp_task_wdt_config_t wdt_cfg;
    wdt_cfg.timeout_ms = BOOT_WDT_TIMEOUT_MS;
    wdt_cfg.idle_core_mask = (1 << 0);
    wdt_cfg.trigger_panic = true;
    ESP_ERROR_CHECK(esp_task_wdt_reconfigure(&wdt_cfg));
    /* setup() runs inside loopTask: subscribe it as the feeder */
    ESP_ERROR_CHECK(esp_task_wdt_add(xTaskGetCurrentTaskHandle()));

    /* 4 KB TX ring: Serial.print() never spin-waits on the 128-byte FIFO
     * (NOTES.md serial hardening) */
    Serial.setTxBufferSize(4096);
    Serial.begin(921600);
    Serial.printf("[wdt] armed — task WDT %d s, panic on, loopTask + idle-CPU0 subscribed\n",
                  BOOT_WDT_TIMEOUT_S);
    Serial.println("solar dashboard start");
    /* release identity (generated pre-build; spec-ota): boot log + the
     * hello line are the two places a build announces itself */
    Serial.printf("[fw] %s\n", FW_VERSION_IDENT);

    setenv("TZ", TZ_PACIFIC, 1);
    tzset();

    Board *board = new Board();
    Serial.printf("[s1] board created\n");
    if ((board == nullptr) || !board->init()) {
        Serial.println("Board init failed");
        while (true) {
            delay(1000);
        }
    }
    Serial.printf("[s2] board init done\n");

    const esp_lv_adapter_rotation_t rotation = ESP_LV_ADAPTER_ROTATE_0;
    const esp_lv_adapter_tear_avoid_mode_t tear_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB;
    const uint8_t frame_buffer_count = esp_lv_adapter_get_required_frame_buffer_count(tear_mode, rotation);

    LCD *lcd = board->getLCD();
    if (lcd == nullptr) {
        Serial.println("LCD device is not available");
        while (true) {
            delay(1000);
        }
    }
    auto *lcd_bus = lcd->getBus();
    if (lcd_bus->getBasicAttributes().type == ESP_PANEL_BUS_TYPE_RGB) {
        lcd->configFrameBufferNumber(frame_buffer_count);
        static_cast<BusRGB *>(lcd_bus)->configRGB_BounceBufferSize(lcd->getFrameWidth() * 10);
    }

    assert(board->begin());
    Serial.printf("[s3] board begin done (LCD+bus configured)\n");

    esp_lv_adapter_config_t adapter_config = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_config.task_stack_size = 12 * 1024;
    adapter_config.task_priority = 2;
    adapter_config.task_core_id = ARDUINO_RUNNING_CORE;
    ESP_ERROR_CHECK(esp_lv_adapter_init(&adapter_config));

    esp_lv_adapter_display_config_t disp_config = ESP_LV_ADAPTER_DISPLAY_RGB_DEFAULT_CONFIG(
        lcd, lcd->getFrameWidth(), lcd->getFrameHeight(), rotation
    );
    disp_config.profile.use_psram = true;

    lv_display_t *disp = esp_lv_adapter_register_display(&disp_config);
    assert(disp != nullptr);

    if (board->getTouch() != nullptr) {
        esp_lv_adapter_touch_config_t touch_config = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, board->getTouch());
        lv_indev_t *touch = esp_lv_adapter_register_touch(&touch_config);
        assert(touch != nullptr);
    }

    ESP_ERROR_CHECK(esp_lv_adapter_start());
    Serial.printf("[s4] adapter started\n");

#ifndef DBG1_NO_WIFI
    /* bind the OTA seams and read pending-verify state before the push
     * client exists; the backlight driver is handed over for the
     * install phase (ticket 05) */
    ota_board_set_backlight(board->getBacklight());
    ota_board_init();
    push_client_init();
#else
    Serial.println("[dbg1] data layer disabled (glitch experiment)\n");
#endif

    ESP_ERROR_CHECK(esp_lv_adapter_lock(-1));
    dashboard_ui_init();
    esp_lv_adapter_unlock();

    Serial.println("solar dashboard ready");
    Serial.flush();
}

void loop()
{
    static uint32_t n = 0;
    /* feed the WDT first: the commit dark-minute blocks below this line */
    esp_task_wdt_reset();
#ifndef DBG1_NO_WIFI
    push_client_tick();
#endif
    soft_reboot_pump();
    if ((++n % 50) == 0) {
        Serial.printf("[hb] alive t=%lu ms\n", (unsigned long)millis());
        Serial.flush();
    }
    delay(100);
}

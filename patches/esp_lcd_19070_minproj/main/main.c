/* Minimal entry point for patches/esp_lcd_19070_minproj (patches/README.md).
 * The esp_lcd component is selected via REQUIRES in main/CMakeLists.txt;
 * its libesp_lcd.a (build output: esp-idf/esp_lcd/) is the artifact this
 * project exists to produce, so app_main does nothing. */
void app_main(void)
{
}

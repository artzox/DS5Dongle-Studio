#include "status_led.h"

#include "bt.h"
#include "config.h"
#include "portal.h"
#include "wol.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"

bool status_led_tick() {
    static bool owned = false, lit = false;
    static uint32_t since = 0;
    static uint8_t last = 0;
    const uint32_t now = to_ms_since_boot(get_absolute_time());

    // One bit per 100 ms, lowest bit first, repeated after `len` bits.
    uint32_t pattern = 0;
    uint8_t len = 0, kind = 0;
    if (portal_active()) { kind = 1; pattern = 0x003ff; len = 20; }                 // slow: setup network is open
    else if (wol_led() == WOL_LED_JOINING) { kind = 2; pattern = 0x1; len = 2; }    // very fast: joining Wi-Fi
    else if (wol_led() == WOL_LED_SENDING) { kind = 3; pattern = 0x5; len = 10; }   // double flash: joined, waking the PC
    else if (wol_led() == WOL_LED_ERROR) { kind = 4; pattern = 0x15; len = 15; }    // triple flash: Wi-Fi failed

    else if (!bt_is_connected() && !bt_led_busy() && now > 5000) { kind = 5; pattern = 0x1; len = 30; } // short blip every 3 s: powered, no controller

    if (kind != last) { last = kind; since = now; }
    if (kind == 0) {
        if (owned) {
            owned = false;
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, bt_is_connected() && !get_config().disable_pico_led);
        }
        return false;
    }
    const bool want = pattern >> ((now - since) / 100 % len) & 1;
    if (!owned || want != lit) {
        owned = true;
        lit = want;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, want);
    }
    return true;
}

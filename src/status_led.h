// Wi-Fi status on the single onboard LED. While Wi-Fi is off the LED keeps its
// usual meaning: on = controller connected, 200 ms blink = pairing,
// short blip every 3 s = powered but no controller.
#ifndef DS5_BRIDGE_STATUS_LED_H
#define DS5_BRIDGE_STATUS_LED_H
// Returns true while it drives the LED; other LED code must then stay idle.
#if ENABLE_WOL
bool status_led_tick();
#else
inline bool status_led_tick() { return false; }
#endif
#endif

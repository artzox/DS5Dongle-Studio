// Wake-on-LAN over Wi-Fi: turns on a PC that is fully off (S5) when a paired
// controller connects and the USB host does not answer.
#ifndef DS5_BRIDGE_WOL_H
#define DS5_BRIDGE_WOL_H

#include <cstdint>

#if ENABLE_WOL

constexpr uint8_t WOL_STATUS_LEN = 21;

void wol_init();
void wol_task();
// True if the board restarted in the middle of waking the PC.
bool wol_resumed();
void wol_where(uint8_t step);          // crash trace
void wol_radio_init_failed();
void wol_finish_after_restart();       // call after wol_init(), before bt_init()
// A controller has just connected.
void wol_on_bt_connect();
// True while the PC may still be starting after a controller connected: do not
// switch the controller off because of the idle USB bus.
bool wol_hold_controller();
// Handles command 0x70, sub-commands 0x10..0x14. Returns false for any other command.
bool wol_cmd(const uint8_t *buffer, uint16_t len);
// Fills WOL_STATUS_LEN bytes. Never contains the Wi-Fi name or password.
void wol_status(uint8_t *out);

// Used by the setup page (portal.cpp).
bool wol_is_configured();
bool wol_idle();
uint8_t wol_last_result(); // 2 sent, 3 no network, 4 bad password, others: failed
bool wol_store(const char *ssid, uint8_t ssid_len, const char *key, uint8_t key_len, const uint8_t mac[2][6]);
void wol_request_test();
enum WolLed : uint8_t { WOL_LED_NONE, WOL_LED_JOINING, WOL_LED_SENDING, WOL_LED_ERROR };
WolLed wol_led();
void wol_radio_up();
void wol_radio_down();

#else // feature not built: the hooks compile to nothing

inline void wol_init() {}
inline void wol_task() {}
inline void wol_where(uint8_t) {}
inline void wol_radio_init_failed() {}
inline void wol_finish_after_restart() {}
inline void wol_on_bt_connect() {}
inline bool wol_hold_controller() { return false; }

#endif

#endif

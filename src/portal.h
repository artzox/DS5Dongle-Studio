// Setup access point with a web page for the Wake-on-LAN settings (see wol.h).
#ifndef DS5_BRIDGE_PORTAL_H
#define DS5_BRIDGE_PORTAL_H
#if ENABLE_WOL
void portal_init();      // starts setup by itself when nothing is configured yet
void portal_task();
void portal_request();   // BOOTSEL quadruple click
void portal_stop();
bool portal_active();
#else
inline void portal_init() {}
inline void portal_task() {}
#endif
#endif

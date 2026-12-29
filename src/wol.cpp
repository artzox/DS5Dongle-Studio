// See wol.h. The Wi-Fi radio is started only while the PC is off (or for an
// explicit test) and is taken down again afterwards, so it cannot affect the
// controller link while playing. The magic packet is sent as a hand-built
// broadcast frame, so it does not wait for an IP address.

#include "wol.h"
#include "flash_map.h"

#include <cstdio>
#include <cstring>

#include "bt.h"
#include "portal.h"
#include "utils.h"
#include "hardware/flash.h"
#include "hardware/structs/systick.h"
#include "hardware/structs/usb.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "pico/cyw43_arch.h"
#include "pico/flash.h"
#include "pico/time.h"

namespace {

constexpr uint32_t WOL_MAGIC = 0x324C4F57; // "WOL2"

constexpr uint32_t HOST_GRACE_MS = 3000;     // time for the USB wake (S3) or USB connect
constexpr uint32_t HOLD_MS = 150000;         // PC start-up time allowed
constexpr uint32_t JOIN_TIMEOUT_MS = 10000;
// Wi-Fi and a connected controller share one radio and bus, so stay on Wi-Fi as
// briefly as possible: a short burst, and one more if the PC stays silent.
constexpr uint32_t SEND_TOTAL_MS = 450;
constexpr uint32_t SEND_EVERY_MS = 100;
constexpr uint32_t RESEND_AFTER_MS = 45000;
constexpr uint32_t RETRY_MS = 500;
constexpr uint8_t MAX_ATTEMPTS = 6;

constexpr uint32_t IOCTL_WLC_UP = (2u << 1) | 1u;   // cyw43 encoding: cmd << 1 | set
constexpr uint32_t IOCTL_WLC_DOWN = (3u << 1) | 1u;

struct __attribute__((packed)) WolConfig {
    uint32_t magic;
    uint8_t enabled;
    uint8_t mac[2][6]; // both LAN ports; all zero = unused
    uint8_t ssid_len;
    uint8_t ssid[32];
    uint8_t key_len;
    uint8_t key[64];
    uint32_t crc;
};
static_assert(sizeof(WolConfig) <= FLASH_PAGE_SIZE);

enum State : uint8_t { IDLE, ARMED, START, JOINING, SENDING, RETRY, STOP };
enum Result : uint8_t { R_NONE, R_BUSY, R_SENT, R_NO_NETWORK, R_BAD_AUTH, R_FAIL, R_TIMEOUT, R_CANCELLED };
enum Commit : uint8_t { C_NONE, C_PENDING, C_OK, C_INVALID, C_FLASH_ERROR };

WolConfig cfg{};
WolConfig staging{};
bool configured = false;

// Survives a crash and restart of the board (not a power cycle), so that the PC
// can still learn that the controller started it, and why the board restarted.
struct Persist {
    uint32_t magic;
    uint32_t sent_age_ms;
    uint32_t pad_age_ms;
    uint8_t pad;
    uint32_t fault_pc, fault_lr;
    uint8_t sent, stage, result, attempts, restarts, cause; // cause: 1 panic, 2 fault, 3 other, 4 hang, 5 radio init
    uint8_t where;    // main-loop step that was running
    uint8_t real_run; // a real (non-test) run has not sent anything yet
};
Persist __uninitialized_ram(persist);
constexpr uint32_t PERSIST_MAGIC = 0x50414434;
bool resumed = false;
uint8_t crash_cause = 0, crash_stage = 0;
uint32_t crash_pc = 0, crash_lr = 0;
uint8_t crash_where = 0;
bool must_send = false;
volatile uint32_t hang_ticks = 0;
uint32_t hang_limit = 0; // x 100 ms, just below the watchdog; 0 = off until the main loop runs

State state = IDLE;
Result result = R_NONE;
Commit commit_state = C_NONE;
uint8_t attempts = 0;
bool test_run = false;
bool wifi_started = false;
bool commit_requested = false, erase_requested = false, test_requested = false;
uint32_t state_ms = 0;      // when the current state began
uint32_t last_send_ms = 0;
uint32_t connect_ms = 0;    // controller connected while the host was silent
bool holding = false;
uint32_t error_ms = 0;      // last failed run, shown on the LED for 10 s
bool sent_valid = false;
bool pad_valid = false;     // the controller connected while the PC was asleep or off
uint32_t pad_ms = 0;
bool resend_left = false;
uint32_t stop_ms = 0;
uint32_t first_sent_ms = 0; // first magic packet of the last real (non-test) run

uint32_t now_ms() { return to_ms_since_boot(get_absolute_time()); }
// The driver raises the netif link once the station is joined and keyed.
bool sta_linked() { return netif_is_link_up(&cyw43_state.netif[CYW43_ITF_STA]); }

// A running host sends a USB start-of-frame every millisecond. TinyUSB's
// mounted/suspended flags are not enough here: our own remote-wakeup signal
// makes a powered-off PC look awake for a moment. Ask for 500 ms of frames.
uint32_t sof_last = 0, sof_change_ms = 0, sof_streak_ms = 0;

void host_poll() {
    const uint32_t now = now_ms(), v = usb_hw->sof_rd;
    if (v != sof_last) {
        sof_last = v;
        sof_change_ms = now;
    } else if (now - sof_change_ms > 20) {
        sof_streak_ms = now;
    }
}

bool host_alive() {
    const uint32_t now = now_ms();
    return now - sof_change_ms <= 20 && now - sof_streak_ms >= 500;
}

void enter(State s) {
    state = s;
    state_ms = now_ms();
}

uint32_t wol_crc(const WolConfig &c) {
    return crc32(reinterpret_cast<const uint8_t *>(&c), offsetof(WolConfig, crc));
}

bool config_ok(const WolConfig &c) {
    return c.magic == WOL_MAGIC && c.crc == wol_crc(c) &&
           c.ssid_len >= 1 && c.ssid_len <= 32 &&
           (c.key_len == 0 || (c.key_len >= 8 && c.key_len <= 63));
}

const WolConfig *flash_cfg() {
    return reinterpret_cast<const WolConfig *>(XIP_BASE + WOL_FLASH_OFFSET);
}

void load() {
    memcpy(&cfg, flash_cfg(), sizeof(cfg));
    configured = config_ok(cfg);
    if (!configured) memset(&cfg, 0, sizeof(cfg));
}

void flash_op(void *param) { // param == nullptr: erase only
    const uint32_t irq = save_and_disable_interrupts();
    flash_range_erase(WOL_FLASH_OFFSET, FLASH_SECTOR_SIZE);
    if (param) flash_range_program(WOL_FLASH_OFFSET, static_cast<const uint8_t *>(param), FLASH_PAGE_SIZE);
    restore_interrupts(irq);
}

void do_commit() {
    if (!config_ok(staging)) {
        commit_state = C_INVALID;
    } else {
        alignas(4) uint8_t page[FLASH_PAGE_SIZE];
        memset(page, 0xff, sizeof(page));
        memcpy(page, &staging, sizeof(staging));
        const int rc = flash_safe_execute(flash_op, page, 1000);
        memset(page, 0, sizeof(page));
        load();
        commit_state = (rc == PICO_OK && configured) ? C_OK : C_FLASH_ERROR;
    }
    memset(&staging, 0, sizeof(staging));
}

void do_erase() {
    const int rc = flash_safe_execute(flash_op, nullptr, 1000);
    load();
    commit_state = (rc == PICO_OK && !configured) ? C_OK : C_FLASH_ERROR;
}

bool wifi_busy = false;

void set_watchdog(uint32_t ms) {
    wifi_busy = ms > 1000;
    hang_ticks = 0;
    hang_limit = wifi_busy ? 35 : 9;
#if !ENABLE_SERIAL
    watchdog_enable(ms, true);
#else
    (void) ms;
#endif
}

void put_magic(uint8_t *p, const uint8_t *mac) {
    memset(p, 0xff, 6);
    for (int i = 0; i < 16; i++) memcpy(p + 6 + i * 6, mac, 6);
}

bool send_packet_pair(const uint8_t *mac) {
    uint8_t f[14 + 20 + 8 + 102];
    uint8_t own[6];
    cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_STA, own);

    // 1. UDP broadcast 0.0.0.0 -> 255.255.255.255:9
    memset(f, 0, sizeof(f));
    memset(f, 0xff, 6);
    memcpy(f + 6, own, 6);
    f[12] = 0x08;
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[3] = 20 + 8 + 102;
    ip[8] = 64;    // TTL
    ip[9] = 17;    // UDP
    memset(ip + 16, 0xff, 4);
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2) sum += (ip[i] << 8) | ip[i + 1];
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    ip[10] = ~sum >> 8;
    ip[11] = ~sum;
    uint8_t *udp = ip + 20;
    udp[1] = 9;
    udp[3] = 9;
    udp[5] = 8 + 102; // checksum 0 = not used
    put_magic(udp + 8, mac);
    const int a = cyw43_send_ethernet(&cyw43_state, CYW43_ITF_STA, sizeof(f), f, false);

    // 2. Raw Wake-on-LAN frame, EtherType 0x0842
    f[12] = 0x08;
    f[13] = 0x42;
    put_magic(f + 14, mac);
    const int b = cyw43_send_ethernet(&cyw43_state, CYW43_ITF_STA, 14 + 102, f, false);

    return a == 0 || b == 0;
}

bool mac_set(const uint8_t *mac) {
    for (int i = 0; i < 6; i++) if (mac[i]) return true;
    return false;
}

void send_packets() {
    bool sent = false;
    for (const auto &mac : cfg.mac) {
        if (mac_set(mac) && send_packet_pair(mac)) sent = true;
    }
    if (sent) {
        result = R_SENT;
        if (!test_run && !sent_valid) {
            sent_valid = true;
            persist.sent = 1;
            first_sent_ms = now_ms();
        }
    }
}

void start_join() {
    if (portal_active()) portal_stop();
    wol_radio_up();
    const uint32_t auth = cfg.key_len == 0 ? CYW43_AUTH_OPEN
                          : (attempts % 2 == 0) ? CYW43_AUTH_WPA2_AES_PSK
                                                : CYW43_AUTH_WPA3_WPA2_AES_PSK;
    attempts++;
    const int rc = cyw43_wifi_join(&cyw43_state, cfg.ssid_len, cfg.ssid, cfg.key_len, cfg.key,
                                   auth, nullptr, CYW43_CHANNEL_NONE);
    printf("[WOL] join attempt %u rc=%d\n", attempts, rc);
    if (rc != 0) {
        result = R_FAIL;
        enter(RETRY);
    } else {
        enter(JOINING);
    }
}

void join_failed(Result r) {
    result = r;
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    enter(attempts < MAX_ATTEMPTS ? RETRY : STOP);
}

} // namespace

void wol_radio_up() {
    bt_share_radio(true);
    set_watchdog(8000); // bringing Wi-Fi up blocks for a few hundred ms
    if (!wifi_started) {
        cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_STA, true, WOL_WIFI_COUNTRY);
        wifi_started = true;
    } else {
        cyw43_ioctl(&cyw43_state, IOCTL_WLC_UP, 0, nullptr, CYW43_ITF_STA);
        sleep_ms(50);
    }
}

void wol_radio_down() {
    bt_share_radio(false);
    cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    cyw43_ioctl(&cyw43_state, IOCTL_WLC_DOWN, 0, nullptr, CYW43_ITF_STA);
    set_watchdog(1000);
}

bool wol_is_configured() { return configured; }
bool wol_idle() { return state == IDLE && !test_requested; }
WolLed wol_led() {
    if (state == JOINING || state == START || state == RETRY) return WOL_LED_JOINING;
    if (state == SENDING) return WOL_LED_SENDING;
    if (state == IDLE && error_ms != 0 && now_ms() - error_ms < 10000) return WOL_LED_ERROR;
    return WOL_LED_NONE;
}
uint8_t wol_last_result() { return result; }
void wol_request_test() { test_requested = true; }

bool wol_store(const char *ssid, uint8_t ssid_len, const char *key, uint8_t key_len, const uint8_t mac[2][6]) {
    if (ssid_len > sizeof(staging.ssid) || key_len > sizeof(staging.key)) return false;
    memset(&staging, 0, sizeof(staging));
    staging.magic = WOL_MAGIC;
    staging.enabled = 1;
    memcpy(staging.mac, mac, sizeof(staging.mac));
    staging.ssid_len = ssid_len;
    memcpy(staging.ssid, ssid, ssid_len);
    staging.key_len = key_len;
    memcpy(staging.key, key, key_len);
    staging.crc = wol_crc(staging);
    do_commit();
    return commit_state == C_OK;
}

void wol_init() {
    load();
    if (persist.magic == PERSIST_MAGIC) {
        // The board restarted while powered.
        resumed = true;
        must_send = persist.real_run && !persist.sent;
        if (persist.restarts < 15) persist.restarts++;
        if (persist.cause == 0) persist.cause = 3;
        result = static_cast<Result>(persist.result);
        attempts = persist.attempts;
        if (persist.sent) {
            sent_valid = true;
            first_sent_ms = now_ms() - persist.sent_age_ms - 1000;
        }
        if (persist.pad) {
            pad_valid = true;
            pad_ms = now_ms() - persist.pad_age_ms - 1000;
        }
        crash_cause = persist.cause;
        crash_stage = persist.stage;
        crash_pc = persist.fault_pc;
        crash_lr = persist.fault_lr;
        crash_where = persist.where;
        persist.fault_pc = persist.fault_lr = 0;
        persist.cause = 0;
    } else {
        memset(&persist, 0, sizeof(persist));
        persist.magic = PERSIST_MAGIC;
    }
    persist.stage = IDLE;
    persist.real_run = 0;
    systick_hw->rvr = SYS_CLOCK_KHZ * 100 - 1; // 100 ms
    systick_hw->cvr = 0;
    systick_hw->csr = 7;
}

void wol_where(uint8_t step) { persist.where = step; }

void wol_radio_init_failed() {
    sleep_ms(500);
    persist.cause = 5;
    watchdog_hw->ctrl &= ~WATCHDOG_CTRL_ENABLE_BITS;
    *reinterpret_cast<volatile uint32_t *>(0xe000ed0c) = 0x05fa0004;
    while (true) {}
}

// The board restarted before the packet was out. Send it now, before Bluetooth
// starts: Wi-Fi alone does not suffer from the shared-bus trouble.
void wol_finish_after_restart() {
    if (!must_send || !configured || !cfg.enabled) return;
    must_send = false;
    hang_limit = 0;
    for (int i = 0; i < 3 && !sent_valid; i++) {
        test_run = false;
        attempts = i;
        start_join();
        const uint32_t t0 = now_ms();
        while (now_ms() - t0 < JOIN_TIMEOUT_MS && !sta_linked() &&
               cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA) >= 0) {
            set_watchdog(8000);
            cyw43_arch_poll();
            sleep_ms(1);
        }
        for (int k = 0; k < 10 && sta_linked(); k++) {
            set_watchdog(8000);
            send_packets();
            for (int m = 0; m < 100; m++) { cyw43_arch_poll(); sleep_ms(1); }
        }
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
    }
    wol_radio_down();
    set_watchdog(8000); // main() sets the normal limit when its loop starts
    hang_limit = 0;
    enter(IDLE);
}

bool wol_resumed() { return resumed; }

// Restarts the board at once instead of hanging until the watchdog fires.
[[noreturn]] static void __not_in_flash_func(crash)(uint8_t cause, uint32_t pc, uint32_t lr) {
    persist.cause = cause;
    persist.fault_pc = pc;
    persist.fault_lr = lr;
    watchdog_hw->ctrl &= ~WATCHDOG_CTRL_ENABLE_BITS;
    *reinterpret_cast<volatile uint32_t *>(0xe000ed0c) = 0x05fa0004; // SCB AIRCR SYSRESETREQ
    while (true) {}
}

extern "C" [[noreturn]] void wol_panic(const char *, ...) {
    // The SDK's panic() only pushed its return address before calling this.
    crash(1, *static_cast<const uint32_t *>(__builtin_dwarf_cfa()), 0);
}

extern "C" [[noreturn]] void wol_fault(const uint32_t *frame) { crash(2, frame[6], frame[5]); }

extern "C" void wol_tick(const uint32_t *frame) {
    if (hang_limit && ++hang_ticks > hang_limit) crash(4, frame[6], frame[5]);
}

#if defined(__arm__)
extern "C" void __attribute__((naked)) isr_hardfault() {
    __asm volatile("mrs r0, msp\n ldr r1, =wol_fault\n bx r1\n");
}

extern "C" void __attribute__((naked)) isr_systick() {
    __asm volatile("mrs r0, msp\n ldr r1, =wol_tick\n bx r1\n");
}
#endif

void wol_on_bt_connect() {
    if (host_alive()) return;
    // Pressing PS is what starts the PC from here on, whether USB (S3) or the
    // network (S5) does it. Windows does not reliably name us as the wake source.
    pad_valid = true;
    pad_ms = now_ms();
    if (!configured || !cfg.enabled) return;
    connect_ms = now_ms();
    holding = true;
    if (state == IDLE) {
        test_run = false;
        enter(ARMED);
    }
}

bool wol_hold_controller() { return holding; }

void wol_task() {
    host_poll();
    hang_ticks = 0;
    hang_limit = wifi_busy ? 35 : 9;
    persist.sent = sent_valid;
    persist.sent_age_ms = sent_valid ? now_ms() - first_sent_ms : 0;
    persist.pad = pad_valid;
    persist.pad_age_ms = pad_valid ? now_ms() - pad_ms : 0;
    persist.stage = state;
    persist.real_run = !test_run && state != IDLE && state != ARMED && !sent_valid;
    persist.result = result;
    persist.attempts = attempts;

    if (state == IDLE) {
        if (commit_requested) { commit_requested = false; do_commit(); }
        if (erase_requested) { erase_requested = false; do_erase(); }
        if (test_requested) {
            test_requested = false;
            if (configured) {
                test_run = true;
                attempts = 0;
                result = R_BUSY;
                enter(START);
            }
        }
    }

    const uint32_t now = now_ms();

    if (holding) {
        if (host_alive()) {
            // The host can drop off USB again between firmware and Windows, so
            // keep holding until the start-up window has passed.
            if (now - connect_ms >= HOLD_MS) holding = false;
        } else if (now - connect_ms >= HOLD_MS) {
            holding = false;
            bt_power_off_controller(); // the PC never started: save the battery
        }
    }

    switch (state) {
        case IDLE:
            if (resend_left && holding && result == R_SENT && !host_alive() && now - stop_ms >= RESEND_AFTER_MS) {
                resend_left = false;
                test_run = false;
                attempts = 0;
                enter(START);
            }
            break;
        case ARMED:
            if (host_alive()) {
                enter(IDLE);
            } else if (now - state_ms >= HOST_GRACE_MS) {
                attempts = 0;
                sent_valid = false;
                resend_left = true;
                result = R_BUSY;
                enter(START);
            }
            break;
        case START:
            start_join();
            break;
        case JOINING: {
            if (!test_run && host_alive()) { result = R_CANCELLED; enter(STOP); break; }
            if (sta_linked()) { last_send_ms = now - SEND_EVERY_MS; enter(SENDING); break; }
            const int s = cyw43_wifi_link_status(&cyw43_state, CYW43_ITF_STA);
            if (s == CYW43_LINK_NONET) join_failed(R_NO_NETWORK);
            else if (s == CYW43_LINK_BADAUTH) join_failed(R_BAD_AUTH);
            else if (s == CYW43_LINK_FAIL) join_failed(R_FAIL);
            else if (now - state_ms >= JOIN_TIMEOUT_MS) join_failed(R_TIMEOUT);
            break;
        }
        case SENDING:
            if ((!test_run && host_alive()) ||
                now - state_ms >= SEND_TOTAL_MS) {
                enter(STOP);
            } else if (!sta_linked()) {
                join_failed(R_FAIL);
            } else if (now - last_send_ms >= SEND_EVERY_MS) {
                last_send_ms = now;
                send_packets();
            }
            break;
        case RETRY:
            if (!test_run && host_alive()) enter(STOP);
            else if (now - state_ms >= RETRY_MS) enter(START);
            break;
        case STOP:
            wol_radio_down();
            error_ms = (result == R_SENT || result == R_CANCELLED) ? 0 : now;
            printf("[WOL] done, result=%u\n", result);
            stop_ms = now_ms();
            enter(IDLE);
            break;
    }
}

bool wol_cmd(const uint8_t *buffer, uint16_t len) {
    switch (buffer[0]) {
        case 0x10: // [offset][count][data...] fill the staging copy; offset 0 starts over
            if (len < 3 || buffer[2] > len - 3 || buffer[1] + buffer[2] > (int) sizeof(staging)) return true;
            if (buffer[1] == 0) memset(&staging, 0, sizeof(staging));
            memcpy(reinterpret_cast<uint8_t *>(&staging) + buffer[1], buffer + 3, buffer[2]);
            return true;
        case 0x11: // validate and store
            commit_state = C_PENDING;
            commit_requested = true;
            return true;
        case 0x12: // join Wi-Fi and send test packets now
            test_requested = true;
            return true;
        case 0x13: // forget the "PC was started by the controller" mark
            sent_valid = false;
            persist.sent = 0;
            pad_valid = false;
            persist.pad = 0;
            return true;
        case 0x14: // erase Wi-Fi name, password and MAC
            commit_state = C_PENDING;
            erase_requested = true;
            return true;
        default:
            return false;
    }
}

void wol_status(uint8_t *out) {
    out[0] = 1; // status layout version
    out[1] = (configured ? 1 : 0) | (cfg.enabled ? 2 : 0) | (sent_valid || pad_valid ? 4 : 0);
    out[2] = state;
    out[3] = result;
    const uint32_t age = sent_valid ? (now_ms() - first_sent_ms) / 1000
                         : pad_valid ? (now_ms() - pad_ms) / 1000 : 0xffffffffu;
    memcpy(out + 4, &age, 4);
    out[8] = attempts;
    out[9] = commit_state;
    out[10] = persist.restarts | crash_cause << 4; // since power-up
    out[11] = crash_stage;
    memcpy(out + 12, &crash_pc, 4);
    memcpy(out + 16, &crash_lr, 4);
    out[20] = crash_where;
}

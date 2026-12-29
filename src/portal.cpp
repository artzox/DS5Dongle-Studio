// See portal.h. Runs only during setup: the access point is closed after a
// successful save or after 10 minutes without a request.

#include "portal.h"

#include <cstdio>
#include <cstring>
#include <string>

#include "wol.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"

extern "C" {
#include "dhcpserver.h"
#include "dnsserver.h"
}

namespace {

constexpr char AP_SSID[] = "DS5-Setup";
constexpr char AP_KEY[] = "ds5dongle";
constexpr uint32_t IDLE_LIMIT_MS = 10 * 60 * 1000;
constexpr size_t MAX_REQUEST = 3000;
constexpr int MAX_NETS = 16;
constexpr int MAX_CONNS = 6;

enum State : uint8_t { OFF, SCANNING, ON, SAVED, TESTING };
State state = OFF;
uint32_t state_ms = 0, last_request_ms = 0;
bool requested = false;
bool show_error = false;
int conns = 0;

char nets[MAX_NETS][33];
int net_count = 0;

dhcp_server_t dhcp;
dns_server_t dns;
tcp_pcb *listener = nullptr;

struct Conn {
    std::string in, out;
    size_t queued = 0, acked = 0;
    uint8_t idle = 0;
};

uint32_t now_ms() { return to_ms_since_boot(get_absolute_time()); }
void enter(State s) { state = s; state_ms = now_ms(); }

int on_scan(void *, const cyw43_ev_scan_result_t *r) {
    if (!r || r->ssid_len == 0 || r->ssid_len > 32) return 0;
    char name[33]{};
    memcpy(name, r->ssid, r->ssid_len);
    for (int i = 0; i < net_count; i++) if (!strcmp(nets[i], name)) return 0;
    if (net_count < MAX_NETS) memcpy(nets[net_count++], name, sizeof(name));
    return 0;
}

// Network names come from the air: never put them in the page unescaped.
std::string escape(const char *s) {
    std::string o;
    for (; *s; s++) {
        switch (*s) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&#39;"; break;
            default: o += *s;
        }
    }
    return o;
}

const char *error_text() {
    switch (wol_last_result()) {
        case 3: return "Network not found. The dongle only sees 2.4 GHz Wi-Fi.";
        case 4: return "Wrong Wi-Fi password. Please type it again.";
        default: return "Could not connect to Wi-Fi. Check the details and try again.";
    }
}

const char HEAD[] =
    "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Start the PC with the controller</title><style>body{font:17px/1.5 system-ui,sans-serif;max-width:30em;margin:auto;padding:1em;"
    "color:#1b1b1f;background:#fff}label{display:block;margin:1em 0 .2em;font-weight:600}input,select,button{font:inherit;width:100%;"
    "box-sizing:border-box;padding:.6em;border:1px solid #888;border-radius:.4em}button{margin-top:1.4em;background:#0b57d0;color:#fff;border:0}"
    ".e{background:#fde8e8;color:#8c1d18;padding:.7em;border-radius:.4em}small{color:#555}code{background:#eee;padding:0 .3em}</style>"
    "<h1>Start the PC with the controller</h1>";

std::string form_page(const char *error) {
    std::string p = HEAD;
    if (error) { p += "<p class=e role=alert>"; p += error; p += "</p>"; }
    p += "<form method=post action=/save><label for=s>Home Wi-Fi network (2.4 GHz)</label><select id=s name=s>";
    for (int i = 0; i < net_count; i++) {
        const std::string n = escape(nets[i]);
        p += "<option value=\"" + n + "\">" + n + "</option>";
    }
    p += "<option value=''>Other, typed below</option></select>"
         "<label for=o>Name of the other network</label><input id=o name=o maxlength=32 autocapitalize=off autocorrect=off>"
         "<label for=k>Wi-Fi password</label><input id=k name=k type=password maxlength=63 autocomplete=off>"
         "<label for=m>MAC address of the PC</label><input id=m name=m required placeholder='00-11-22-33-44-55' autocapitalize=off>"
         "<small>On the PC, open Command Prompt, run <code>getmac /v</code> and copy the physical address of the Ethernet adapter.</small>"
         "<label for=n>MAC address of a second LAN port (optional)</label><input id=n name=n autocapitalize=off>"
         "<button>Save</button></form>";
    return p;
}

std::string saved_page() {
    std::string p = HEAD;
    p += "<p><b>Saved.</b> The DS5-Setup network now closes and the dongle tests the connection to your home Wi-Fi.</p>"
         "<p>If DS5-Setup comes back after a minute, join it again: the page will show what to correct.</p>";
    return p;
}

std::string http(const char *status, const char *extra, const std::string &body) {
    char h[256];
    snprintf(h, sizeof(h), "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %u\r\n"
             "Cache-Control: no-store\r\nConnection: close\r\n%s\r\n", status, (unsigned) body.size(), extra);
    return h + body;
}

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

std::string field(const std::string &body, const char *name) {
    const std::string key = std::string(name) + "=";
    size_t p = 0;
    while (p < body.size()) {
        size_t e = body.find('&', p);
        if (e == std::string::npos) e = body.size();
        if (body.compare(p, key.size(), key) == 0) {
            std::string o;
            for (size_t i = p + key.size(); i < e; i++) {
                if (body[i] == '+') o += ' ';
                else if (body[i] == '%' && i + 2 < e && hexval(body[i + 1]) >= 0 && hexval(body[i + 2]) >= 0) {
                    o += static_cast<char>(hexval(body[i + 1]) << 4 | hexval(body[i + 2]));
                    i += 2;
                } else o += body[i];
            }
            return o;
        }
        p = e + 1;
    }
    return {};
}

bool parse_mac(const std::string &s, uint8_t *mac) {
    int n = 0;
    uint8_t t[6]{};
    for (const char c : s) {
        if (c == ':' || c == '-' || c == ' ') continue;
        const int v = hexval(c);
        if (v < 0 || n == 12) return false;
        t[n / 2] = t[n / 2] << 4 | v;
        n++;
    }
    if (n != 12 || (t[0] & 1)) return false; // multicast/broadcast is never a network card
    memcpy(mac, t, 6);
    return true;
}

std::string save(const std::string &body) {
    std::string ssid = field(body, "o");
    if (ssid.empty()) ssid = field(body, "s");
    const std::string key = field(body, "k"), second = field(body, "n");
    uint8_t mac[2][6]{};
    if (ssid.empty() || ssid.size() > 32) return form_page("Choose a Wi-Fi network or type its name.");
    if (!key.empty() && (key.size() < 8 || key.size() > 63)) return form_page("The Wi-Fi password must have 8 to 63 characters.");
    if (!parse_mac(field(body, "m"), mac[0])) return form_page("The MAC address should look like 00-11-22-33-44-55.");
    if (second.find_first_not_of(" ") != std::string::npos && !parse_mac(second, mac[1]))
        return form_page("The second MAC address is not valid. Correct it or leave it empty.");
    if (!wol_store(ssid.data(), ssid.size(), key.data(), key.size(), mac))
        return form_page("Could not save the settings. Please try again.");
    enter(SAVED);
    return saved_page();
}

// Returns true once the request is complete and c->out holds the answer.
bool handle(Conn *c) {
    const size_t end = c->in.find("\r\n\r\n");
    if (end == std::string::npos) return false;
    if (c->in.compare(0, 11, "POST /save ") == 0) {
        size_t want = 0;
        for (size_t p = c->in.find("\r\n"); p < end; p = c->in.find("\r\n", p + 2)) {
            static const char n[] = "content-length:";
            size_t i = 0;
            while (n[i] && p + 2 + i < end && (c->in[p + 2 + i] | 0x20) == (n[i] | 0x20)) i++;
            if (!n[i]) want = strtoul(c->in.c_str() + p + 2 + i, nullptr, 10);
        }
        if (want > MAX_REQUEST) { c->out = http("413 Payload Too Large", "", ""); return true; }
        if (c->in.size() - end - 4 < want) return false;
        c->out = http("200 OK", "", state == ON ? save(c->in.substr(end + 4, want)) : saved_page());
    } else if (c->in.compare(0, 6, "GET / ") == 0) {
        c->out = http("200 OK", "", form_page(show_error ? error_text() : nullptr));
    } else { // captive-portal probes and anything else
        c->out = http("302 Found", "Location: http://192.168.4.1/\r\n", "");
    }
    return true;
}

void release(tcp_pcb *pcb, Conn *c) {
    tcp_arg(pcb, nullptr);
    tcp_recv(pcb, nullptr);
    tcp_sent(pcb, nullptr);
    tcp_poll(pcb, nullptr, 0);
    tcp_err(pcb, nullptr);
    delete c;
    conns--;
}

err_t finish(tcp_pcb *pcb, Conn *c) {
    release(pcb, c);
    if (tcp_close(pcb) != ERR_OK) { tcp_abort(pcb); return ERR_ABRT; }
    return ERR_OK;
}

void pump(tcp_pcb *pcb, Conn *c) {
    while (c->queued < c->out.size()) {
        const size_t n = LWIP_MIN(c->out.size() - c->queued, (size_t) tcp_sndbuf(pcb));
        if (n == 0 || tcp_write(pcb, c->out.data() + c->queued, n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        c->queued += n;
    }
    tcp_output(pcb);
}

err_t on_recv(void *arg, tcp_pcb *pcb, pbuf *p, err_t) {
    auto *c = static_cast<Conn *>(arg);
    if (!p) return finish(pcb, c);
    last_request_ms = now_ms();
    c->idle = 0;
    tcp_recved(pcb, p->tot_len);
    const bool fresh = c->out.empty();
    if (fresh) for (pbuf *q = p; q; q = q->next) c->in.append(static_cast<char *>(q->payload), q->len);
    pbuf_free(p);
    if (!fresh) return ERR_OK;
    if (c->in.size() > MAX_REQUEST) { release(pcb, c); tcp_abort(pcb); return ERR_ABRT; }
    if (handle(c)) pump(pcb, c);
    return ERR_OK;
}

err_t on_sent(void *arg, tcp_pcb *pcb, u16_t len) {
    auto *c = static_cast<Conn *>(arg);
    c->idle = 0;
    c->acked += len;
    if (c->acked >= c->out.size()) return finish(pcb, c);
    pump(pcb, c);
    return ERR_OK;
}

err_t on_poll(void *arg, tcp_pcb *pcb) { // about once per second
    auto *c = static_cast<Conn *>(arg);
    if (++c->idle > 10) { release(pcb, c); tcp_abort(pcb); return ERR_ABRT; }
    if (!c->out.empty()) pump(pcb, c);
    return ERR_OK;
}

void on_err(void *arg, err_t) { // the pcb is already gone
    delete static_cast<Conn *>(arg);
    conns--;
}

err_t on_accept(void *, tcp_pcb *pcb, err_t err) {
    if (err != ERR_OK || !pcb) return ERR_VAL;
    if (conns >= MAX_CONNS) { tcp_abort(pcb); return ERR_ABRT; }
    conns++;
    tcp_arg(pcb, new Conn);
    tcp_recv(pcb, on_recv);
    tcp_sent(pcb, on_sent);
    tcp_poll(pcb, on_poll, 2);
    tcp_err(pcb, on_err);
    return ERR_OK;
}

void open_ap() {
    cyw43_wifi_ap_set_ssid(&cyw43_state, strlen(AP_SSID), reinterpret_cast<const uint8_t *>(AP_SSID));
    cyw43_wifi_ap_set_password(&cyw43_state, strlen(AP_KEY), reinterpret_cast<const uint8_t *>(AP_KEY));
    cyw43_wifi_ap_set_auth(&cyw43_state, CYW43_AUTH_WPA2_AES_PSK);
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, true, WOL_WIFI_COUNTRY);
    netif *nif = &cyw43_state.netif[CYW43_ITF_AP];
    ip_addr_t ip, mask;
    IP4_ADDR(ip_2_ip4(&ip), 192, 168, 4, 1);
    IP4_ADDR(ip_2_ip4(&mask), 255, 255, 255, 0);
    netif_set_addr(nif, ip_2_ip4(&ip), ip_2_ip4(&mask), ip_2_ip4(&ip));
    dhcp_server_init(&dhcp, nif, &ip, &mask);
    dns_server_init(&dns, nif, &ip);
    tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (pcb && tcp_bind(pcb, &ip, 80) == ERR_OK) {
        listener = tcp_listen_with_backlog(pcb, 4);
        if (listener) tcp_accept(listener, on_accept);
    }
    last_request_ms = now_ms();
    printf("[PORTAL] open\n");
}

void close_ap() {
    if (listener) { tcp_close(listener); listener = nullptr; }
    dhcp_server_deinit(&dhcp);
    dns_server_deinit(&dns);
    cyw43_wifi_set_up(&cyw43_state, CYW43_ITF_AP, false, WOL_WIFI_COUNTRY);
    printf("[PORTAL] closed\n");
}

} // namespace

bool portal_active() { return state == SCANNING || state == ON || state == SAVED; }

void portal_request() { requested = true; }

void portal_init() { if (!wol_is_configured()) requested = true; }

void portal_stop() {
    if (state == ON || state == SAVED) close_ap();
    if (portal_active()) wol_radio_down();
    enter(OFF);
}

void portal_task() {
    const uint32_t now = now_ms();
    switch (state) {
        case OFF:
            // The Bluetooth stack needs a moment after power-up.
            if (requested && now > 5000 && wol_idle()) {
                requested = false;
                wol_radio_up();
                net_count = 0;
                cyw43_wifi_scan_options_t o{};
                cyw43_wifi_scan(&cyw43_state, &o, nullptr, on_scan);
                enter(SCANNING);
            }
            break;
        case SCANNING:
            if (!cyw43_wifi_scan_active(&cyw43_state) || now - state_ms > 8000) {
                open_ap();
                enter(ON);
            }
            break;
        case ON:
            if (now - last_request_ms > IDLE_LIMIT_MS) portal_stop();
            break;
        case SAVED: // let the browser receive the "saved" page first
            if (now - state_ms > 3000) {
                portal_stop();
                wol_request_test();
                enter(TESTING);
            }
            break;
        case TESTING:
            if (now - state_ms > 500 && wol_idle()) {
                show_error = wol_last_result() != 2;
                if (show_error) requested = true;
                enter(OFF);
            }
            break;
    }
}

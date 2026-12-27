// =============================================================================
//  Connect app, two tabs:
//    iPhone   a QR code that opens NAV-1's page (WebService): on the shared Wi-Fi, or over NAV-1's own hotspot
//             (first code: join it, second: open the page). Switches for the hotspot and Bluetooth.
//    Wi-Fi    on/off, the network in use (tap: forget), the others (tap: connect)
//  Product UI only.
// =============================================================================
#include "App.h"

#include <Arduino.h>
#include "../services/BleService.h"
#include "../services/Settings.h"
#include "../services/WebService.h"
#include "../services/WifiService.h"
#include "../shell/Shell.h"
#include "../ui/NavUi.h"
#include "../ui/Ui.h"
#include "../ui/UiText.h"

namespace {

lv_obj_t *s_content = nullptr;
int s_tab = 0;
struct Parts {
  lv_obj_t *qrCard, *qr, *noQr, *title, *text;
  Ui::Row hotspot, ble, network;
  lv_obj_t *wifi, *list, *search, *others;
};
Parts s_ui = {};
String s_shownQr;
uint32_t s_listSerial = 0;
char s_ssid[33];

void build();
void onTab(lv_event_t *e) { s_tab = (int)(intptr_t)lv_event_get_user_data(e); Ui::later(build); }

// ---- iPhone ---------------------------------------------------------------------------------------
void onHotspot(lv_event_t *) {
  const bool on = !Settings::hotspotEnabled();
  WifiService::setHotspot(on);
  Ui::setToggle(s_ui.hotspot.toggle, on);
}
void onBle(lv_event_t *) {
  BleService::setEnabled(!BleService::enabled());
  if (!BleService::enabled() && BleService::refusal().length()) Shell::toast(BleService::refusal().c_str(), Ui::AMBER);
  Ui::setToggle(s_ui.ble.toggle, BleService::enabled());
}

void buildPhone() {
  s_ui.qrCard = Ui::box(s_content, 105, 210, 270, 270, Ui::TEXT, 28);
  s_ui.qr = lv_qrcode_create(s_ui.qrCard);
  lv_qrcode_set_size(s_ui.qr, 226);
  lv_qrcode_set_dark_color(s_ui.qr, lv_color_hex(Ui::BG));
  lv_qrcode_set_light_color(s_ui.qr, lv_color_white());
  lv_obj_center(s_ui.qr);
  s_ui.noQr = Ui::label(s_ui.qrCard, IC_PHONE, &nav_icons_42, Ui::DIM, 0, 0);
  lv_obj_center(s_ui.noQr);
  s_shownQr = "?";
  s_ui.title = Ui::centred(s_content, "", &nav_28, Ui::TEXT, 10, 492, 460);
  s_ui.text = Ui::centred(s_content, "", &nav_18, Ui::DIM, 10, 532, 460);
  s_ui.hotspot = Ui::toggleRow(s_content, Ui::X, 582, Ui::CW, 84, IC_WIFI, "NAV-1 hotspot", "For use outdoors", Settings::hotspotEnabled(), onHotspot);
  s_ui.ble = Ui::toggleRow(s_content, Ui::X, 678, Ui::CW, 84, IC_BT, "Bluetooth", " ", BleService::enabled(), onBle);
}

void updatePhone() {
  String qr, title, text;
  const String url = WebService::url();
  if (WifiService::hotspotOn()) {
    if (WifiService::hotspotClients() == 0) {
      qr = "WIFI:T:WPA;S:" + WifiService::hotspotSsid() + ";P:" + WifiService::hotspotPass() + ";;";
      title = "1. Join NAV-1";
      text = "Scan with the iPhone camera";
    } else {
      qr = WebService::hotspotUrl();
      title = "2. Open your page";
      text = "Scan again, or open " + qr;
    }
  } else if (url.length()) {
    qr = url;
    title = "Scan with your iPhone";
    text = "Opens your map, trips and places";
  } else {
    title = "Connect the iPhone";
    text = "Turn on the hotspot, or join a Wi-Fi network";
  }
  if (qr != s_shownQr) {
    s_shownQr = qr;
    if (qr.length()) lv_qrcode_update(s_ui.qr, qr.c_str(), qr.length());
    lv_obj_set_hidden(s_ui.qr, !qr.length());
    lv_obj_set_hidden(s_ui.noQr, qr.length());
    lv_obj_set_style_bg_color(s_ui.qrCard, lv_color_hex(qr.length() ? Ui::TEXT : Ui::PANEL), 0);
  }
  Apps::setText(s_ui.title, title.c_str());
  Apps::setText(s_ui.text, text.c_str());
  Apps::setText(s_ui.hotspot.sub, WifiService::hotspotOn() ? ("Password " + WifiService::hotspotPass()).c_str() : "For use outdoors");
  Apps::setText(s_ui.ble.sub, !BleService::enabled() ? "Off" : BleService::connectedCount() ? "Phone connected" : ("Visible as " + BleService::name()).c_str());
}

// ---- Wi-Fi ----------------------------------------------------------------------------------------
const char *signalWord(int rssi) { return rssi >= -60 ? "Strong signal" : rssi >= -70 ? "Good signal" : rssi >= -80 ? "Fair signal" : "Weak signal"; }

void onWifi(lv_event_t *) {
  const bool on = !WifiService::enabled();
  WifiService::setEnabled(on);
  if (on) WifiService::startScan();
  Ui::later(build);
}
void onSearch(lv_event_t *) { WifiService::startScan(); }

void onForget(lv_event_t *e) {
  if (!WifiService::hasSavedNetwork()) return;
  Ui::ask(lv_event_get_target_obj(e), "Forget this network?", (WifiService::ssid() + ". To use it again you will need its password.").c_str(),
          "Forget", Ui::DANGER, "Keep it", [](bool yes) { if (yes) { WifiService::forget(); Ui::later(build); } });
}

void onNetwork(lv_event_t *e) {
  const int i = (int)(intptr_t)lv_event_get_user_data(e);
  if (i >= WifiService::networkCount()) return;
  const WifiService::Network &n = WifiService::network(i);
  strlcpy(s_ssid, n.ssid, sizeof(s_ssid));
  if (n.open) { WifiService::connect(s_ssid, ""); return; }
  NavUi::keyboard(s_content, s_ssid, "", 63, [](const char *pass) { if (pass) WifiService::connect(s_ssid, pass); }, NavUi::TEXT_PASSWORD);
}

void fillList() {
  s_listSerial = WifiService::scanSerial();
  lv_obj_clean(s_ui.list);
  const String mine = WifiService::hasSavedNetwork() ? WifiService::ssid() : String();
  int y = 0;
  for (int i = 0; i < WifiService::networkCount(); i++) {
    const WifiService::Network &n = WifiService::network(i);
    if (mine == n.ssid) continue;
    const Ui::Row r = Ui::row(s_ui.list, 0, y, Ui::CW, 78, n.open ? IC_WIFI : IC_LOCK, "", signalWord(n.rssi), onNetwork, (void *)(intptr_t)i);
    UiText::setName(r.title, n.ssid);
    y += 88;
  }
  Apps::setText(s_ui.others, y ? "Other networks" : WifiService::scanning() || !s_listSerial ? "Searching for networks" : "No other networks found");
}

void buildWifi() {
  const bool on = WifiService::enabled();
  lv_obj_t *t = Ui::group(s_content, 380, 56, 90, 64);         // a big area around the switch
  lv_obj_set_clickable(t, true);
  lv_obj_add_event_cb(t, onWifi, LV_EVENT_CLICKED, nullptr);
  s_ui.wifi = Ui::toggle(t, 16, 12, on);
  if (!on) {
    Ui::centred(s_content, "Wi-Fi is off", &nav_28, Ui::TEXT, 30, 380, 420);
    Ui::centred(s_content, "NAV-1 needs it only for the iPhone page and for updates.", &nav_20, Ui::DIM, 50, 428, 380);
    return;
  }
  s_ui.network = Ui::row(s_content, Ui::X, 206, Ui::CW, 84, IC_WIFI, "", " ", onForget, nullptr, Ui::LIME, false);
  s_ui.others = Ui::label(s_content, "", &nav_18, Ui::DIM, 24, 304);
  s_ui.list = Ui::group(s_content, Ui::X, 334, Ui::CW, 356);
  lv_obj_set_scrollable(s_ui.list, true);
  lv_obj_set_scroll_dir(s_ui.list, LV_DIR_VER);
  s_ui.search = Ui::button(s_content, Ui::X, 706, Ui::CW, 72, "Search again", Ui::PLAIN, onSearch);
  fillList();
  if (!s_listSerial) WifiService::startScan();
}

void updateWifi() {
  if (!s_ui.list) return;
  const WifiService::State st = WifiService::state();
  const String ssid = WifiService::ssid();
  UiText::setName(s_ui.network.title, ssid.length() ? ssid.c_str() : "Not connected");
  String sub;
  if (st == WifiService::State::Connected) sub = String("Connected, ") + signalWord(WifiService::rssi());
  else if (st == WifiService::State::Connecting) sub = "Connecting";
  else if (WifiService::lastError().length()) sub = WifiService::lastError();
  else sub = "Choose a network below";
  Apps::setText(s_ui.network.sub, sub.c_str());
  const bool ok = st == WifiService::State::Connected;
  lv_obj_set_style_text_color(s_ui.network.icon, lv_color_hex(ok ? Ui::LIME : Ui::DIM), 0);
  Ui::setButton(s_ui.search, WifiService::scanning() ? "Searching" : "Search again", Ui::PLAIN);
  if (WifiService::scanSerial() != s_listSerial) fillList();
}

// ---------------------------------------------------------------------------------------------------
void update() {
  static uint32_t last = 0;
  if (NavUi::keyboardOpen() || Ui::asking() || millis() - last < 500) return;
  last = millis();
  if (s_tab) updateWifi(); else updatePhone();
}

void build() {
  if (!s_content) return;
  lv_obj_clean(s_content);
  s_ui = {};
  Ui::header(s_content, "Connect");
  static const char *const TABS[] = { "iPhone", "Wi-Fi" };
  Ui::tabs(s_content, TABS, 2, s_tab, onTab);
  if (s_tab) { buildWifi(); updateWifi(); } else { buildPhone(); updatePhone(); }
}

void create(lv_obj_t *content) { s_content = content; build(); }
void destroy() { NavUi::keyboardClose(); s_content = nullptr; s_ui = {}; }

}  // namespace

void connectAppSetPage(int page) { s_tab = constrain(page, 0, 1); }

extern const AppImpl CONNECT_APP = { "Connect", create, update, destroy };

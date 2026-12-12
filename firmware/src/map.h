#pragma once
// Map app: turn-by-turn guidance from the Waze Mod app on an Android phone (Waze Mod > Settings > Devices > HUD Link,
// transport "BLE GATT"). The phone writes HLP/1 frames (one JSON object per line) into a BLE GATT service; we answer
// with a "dev" declaration after the phone subscribes, and "pong" to its "ping". Same service and UUIDs as WazeHUD-C3.
//
// The app is a switch more than a screen: while it is on ("open"), Bluetooth runs and the home screen shows the
// guidance in place of the month calendar; while it is off, the calendar is back and Bluetooth is not started.
// Bluetooth needs ~50 KB of RAM that the Arduino core hands to the heap at boot when nothing uses it (btInUse()),
// so that RAM is kept only if the map was on when the board started: switching the map on from off restarts the board.
// Wi-Fi is switched off while the map is on (wifiSuspend): Wi-Fi + Bluetooth left only ~20 KB of heap, without Wi-Fi
// ~50 KB. The clock keeps running from the last time sync; weather and the web setup page wait until the map is off.
// Included by main.cpp after pages.h and statusbar.h, before home.h.
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include <nvs.h>
#include <esp_bt.h>
#include <freertos/stream_buffer.h>

static const char *MAP_BLE_NAME = "Zin100 HUD";
static const char *MAP_UUID_SVC = "8a7e0001-4d6e-4c48-9a9d-484c504c0001";
static const char *MAP_UUID_TX = "8a7e0002-4d6e-4c48-9a9d-484c504c0001";    // phone -> HUD (write)
static const char *MAP_UUID_RX = "8a7e0003-4d6e-4c48-9a9d-484c504c0001";    // HUD -> phone (notify)
static const char *MAP_UUID_CAPS = "8a7e0004-4d6e-4c48-9a9d-484c504c0001";  // read
static const size_t MAP_MAX_FRAME = 512;

// ---------- the boot-time switch (read before setup(), see btInUse below) ----------
static bool mapNvsOn() {
  nvs_handle_t h;
  uint8_t v = 0;
  if (nvs_open("map", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u8(h, "on", &v);
    nvs_close(h);
  }
  return v != 0;
}
// ota.h: with the map on there is too little RAM for HTTPS, so once a day (while idle) the device restarts once
// without Bluetooth to look for updates, then restarts back into the map.
static bool otaProbeNvs() {
  nvs_handle_t h;
  uint8_t v = 0;
  if (nvs_open("ota", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u8(h, "probe", &v);
    nvs_close(h);
  }
  return v != 0;
}
static void mapNvsSet(bool on) {
  Preferences p;
  p.begin("map", false);
  p.putUChar("on", on ? 1 : 0);
  p.end();
}
// initArduino() asks this after nvs_flash_init(): false = the Bluetooth controller's RAM goes to the heap for good.
// Defining btStarted() here too keeps the core's esp32-hal-bt.c (whose btInUse() always says true) out of the link.
extern "C" bool btInUse() { return mapNvsOn() && !otaProbeNvs(); }
extern "C" bool btStarted() { return esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED; }

// ---------- navigation state (written and read on the loop() task only) ----------
struct MapNav {
  bool conn = false;     // a phone is connected
  bool live = false;     // state frames are arriving (none for 3 s = stale)
  bool nav = false;      // a route is being followed
  bool over = false;     // over the speed limit
  int spd = -1, lim = 0, trn = 0, trn2 = 0, dst = -1, exit = 0, rmin = -1, rm = -1, alr = 0, alrD = -1, alrV = 0, avg = 0, avgL = 0;
  float rkm = -1;
  char st[100] = "", st2[100] = "", eta[8] = "";
  uint32_t at = 0;   // millis() of the last state frame
  uint32_t ver = 0;  // bumped on every change, the screens redraw when it moves
};
static MapNav mapNav;
static bool mapOn = false;      // the app is "open": Bluetooth runs, home shows the guidance
static bool mapBtMem = false;   // the Bluetooth RAM was kept at boot
static bool mapBleUp = false;
static void otaSerial(const char *cmd);  // ota.h: "ota check" | "ota install" | "ota state"  // ota.h: the update check that runs before Bluetooth takes the Wi-Fi away
static uint32_t mapBootWait = 0;  // booted with the map on: Wi-Fi syncs first, Bluetooth starts after (millis)
static NimBLECharacteristic *mapRx = nullptr;
static StreamBufferHandle_t mapIn = nullptr;   // bytes written by the phone (NimBLE task -> loop)
static volatile bool mapEvConn = false, mapEvDisc = false, mapEvSub = false;
static volatile uint16_t mapMtu = 23;
static uint32_t mapSubAt = 0;
static char mapLineBuf[MAP_MAX_FRAME];
static size_t mapLineLen = 0;
static bool mapLineDrop = false;

struct MapSrvCb : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *, ble_gap_conn_desc *) override { mapEvConn = true; }
  void onDisconnect(NimBLEServer *, ble_gap_conn_desc *) override {
    mapEvDisc = true;
    mapMtu = 23;
  }
  void onMTUChange(uint16_t mtu, ble_gap_conn_desc *) override { mapMtu = mtu; }
};
struct MapTxCb : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c) override {
    NimBLEAttValue v = c->getValue();
    if (mapIn && v.size()) xStreamBufferSend(mapIn, v.data(), v.size(), 0);  // full: dropped, the next frame resyncs
  }
};
struct MapRxCb : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic *, ble_gap_conn_desc *, uint16_t sub) override {
    if (sub & 1) mapEvSub = true;
  }
};

// One line to the phone, cut to the negotiated MTU.
static void mapSend(const char *line) {
  if (!mapRx || !mapNav.conn) return;
  static char buf[MAP_MAX_FRAME + 1];
  size_t n = strlcpy(buf, line, sizeof(buf) - 1);
  buf[n++] = '\n';
  size_t chunk = mapMtu > 3 ? mapMtu - 3 : 20;
  for (size_t o = 0; o < n; o += chunk) {
    mapRx->setValue((const uint8_t *)buf + o, min(chunk, n - o));
    mapRx->notify();
    if (o + chunk < n) delay(3);
  }
}

static void mapSendDev() {
  mapSend("{\"v\":1,\"t\":\"dev\",\"name\":\"Zin100 HUD\",\"fw\":\"zin100-" FW_VERSION "\",\"proto\":[1],"
          "\"disp\":{\"w\":480,\"h\":320,\"color\":1},\"can\":[\"speed\",\"limit\",\"turn\",\"street\",\"eta\",\"avgzone\",\"alerts\"],"
          "\"want\":{\"rate\":2,\"fields\":[\"nav\",\"spd\",\"lim\",\"over\",\"trn\",\"trn2\",\"dst\",\"exit\",\"st\",\"st2\",\"eta\","
          "\"rmin\",\"rm\",\"rkm\",\"avg\",\"avgL\",\"alr\",\"alrD\",\"alrV\"]},\"transport\":\"ble\"}");
}

static bool mapBleStart() {
  if (mapBleUp) return true;
  if (!mapBtMem) return false;
  if (!mapIn) mapIn = xStreamBufferCreate(1536, 1);
  if (!mapIn) return false;
  gWifiForceSleep = true;  // Wi-Fi + Bluetooth: the coexistence needs Wi-Fi modem sleep
  WiFi.setSleep(true);
  NimBLEDevice::init(MAP_BLE_NAME);
  NimBLEDevice::setMTU(247);
  NimBLEServer *srv = NimBLEDevice::createServer();
  srv->setCallbacks(new MapSrvCb());
  srv->advertiseOnDisconnect(true);
  NimBLEService *svc = srv->createService(MAP_UUID_SVC);
  NimBLECharacteristic *tx = svc->createCharacteristic(MAP_UUID_TX, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR, MAP_MAX_FRAME);
  tx->setCallbacks(new MapTxCb());
  mapRx = svc->createCharacteristic(MAP_UUID_RX, NIMBLE_PROPERTY::NOTIFY, MAP_MAX_FRAME);
  mapRx->setCallbacks(new MapRxCb());
  NimBLECharacteristic *caps = svc->createCharacteristic(MAP_UUID_CAPS, NIMBLE_PROPERTY::READ);
  static const char CAPS[] = "{\"v\":1,\"caps\":{\"transport\":\"ble\",\"maxFrame\":512}}\n";
  caps->setValue((const uint8_t *)CAPS, sizeof(CAPS) - 1);
  svc->start();
  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->addServiceUUID(MAP_UUID_SVC);
  adv->setScanResponse(true);  // the 128-bit UUID fills the advertisement: the name goes in the scan response
  adv->start();
  mapBleUp = true;
  Serial.printf("MAP BLE up as \"%s\" (free heap %u)\n", MAP_BLE_NAME, (unsigned)ESP.getFreeHeap());
  return true;
}

static void mapBleStop() {
  if (!mapBleUp) return;
  NimBLEDevice::deinit(true);
  mapRx = nullptr;
  mapBleUp = false;
  mapNav = MapNav();
  mapNav.ver = millis();
  gWifiForceSleep = false;
  if (!screenOff) WiFi.setSleep(false);  // power.h puts it back to sleep while the screen is off
  Serial.printf("MAP BLE off (free heap %u)\n", (unsigned)ESP.getFreeHeap());
}

// setup(), before wifiBegin().
static void mapBegin() {
  mapBtMem = btInUse();
  Serial.printf("MAP boot: on=%d free heap %u largest %u\n", (int)mapBtMem, (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  mapOn = mapBtMem;
  // Wi-Fi + Bluetooth leave ~20 KB of RAM, so the map runs without Wi-Fi. Booting with the map on, Wi-Fi first gets
  // the time and the weather (at most 25 s, mapLoop), then makes way for Bluetooth.
  if (mapOn) mapBootWait = millis() | 1;
}

// The user opens / closes the map. Turning it on without the Bluetooth RAM needs a restart.
static void mapSetOn(bool on) {
  mapNvsSet(on);
  if (on && !mapBtMem) {
    uiToast(DL("Đang khởi động lại để bật Bluetooth...", "Restarting to turn Bluetooth on..."));
    lv_refr_now(nullptr);
    delay(900);
    ESP.restart();
  }
  mapOn = on;
  mapBootWait = 0;
  if (on) {
    wifiSuspend(true);
    mapBleStart();
  } else {
    mapBleStop();
    wifiSuspend(false);
  }
  mapNav.ver++;
}

// ---------- HLP/1 frames ----------
// Numbers may come as integers, decimals or booleans (0/1 fields): anything else is "absent".
static int mapInt(JsonVariantConst v, int def) {
  if (v.is<bool>()) return v.as<bool>() ? 1 : 0;
  if (v.is<float>()) return (int)lroundf(v.as<float>());
  return def;
}
static void mapCopy(char *dst, size_t n, JsonVariantConst v) {
  const char *s = v | "";
  strlcpy(dst, s, n);
}

static void mapFrame(const char *line, size_t len) {
  JsonDocument d;
  if (deserializeJson(d, line, len)) return;  // broken line: skip, the next '\n' resyncs
  if (mapInt(d["v"], 0) != 1) return;
  const char *t = d["t"] | "";
  if (!strcmp(t, "ping")) {
    mapSend("{\"v\":1,\"t\":\"pong\"}");
    return;
  }
  if (!strcmp(t, "bye")) {
    mapNav.live = false;
    mapNav.ver++;
    return;
  }
  if (strcmp(t, "s") != 0) return;  // hi, cfg...: nothing to answer, the producer sends defaults
  MapNav &n = mapNav;
  n.nav = (mapInt(d["nav"], 0)) != 0;
  n.spd = mapInt(d["spd"], -1);
  n.lim = mapInt(d["lim"], 0);
  n.over = (mapInt(d["over"], 0)) != 0;
  n.trn = mapInt(d["trn"], 0);
  n.trn2 = mapInt(d["trn2"], 0);
  n.dst = mapInt(d["dst"], -1);
  n.exit = mapInt(d["exit"], 0);
  n.rmin = mapInt(d["rmin"], -1);
  n.rm = mapInt(d["rm"], -1);
  n.rkm = d["rkm"].is<float>() ? d["rkm"].as<float>() : -1.0f;
  n.avg = mapInt(d["avg"], 0);
  n.avgL = mapInt(d["avgL"], 0);
  n.alr = mapInt(d["alr"], 0);
  n.alrD = mapInt(d["alrD"], -1);
  n.alrV = mapInt(d["alrV"], 0);
  mapCopy(n.st, sizeof(n.st), d["st"]);
  mapCopy(n.st2, sizeof(n.st2), d["st2"]);
  mapCopy(n.eta, sizeof(n.eta), d["eta"]);
  n.live = true;
  n.at = millis();
  n.ver++;
}

static void pageMap();  // below

// Serial console, for testing without a phone: "map on" / "map off", "hlp {json}" feeds one HLP frame,
// "tap x y" touches the screen, "shot" dumps it.
static void mapSerial() {
  static char buf[MAP_MAX_FRAME];
  static size_t n = 0;
  while (Serial.available()) {
    char ch = (char)Serial.read();
    if (ch != '\n' && ch != '\r') {
      if (n < sizeof(buf) - 1) buf[n++] = ch;
      continue;
    }
    buf[n] = 0;
    if (!strcmp(buf, "map on") || !strcmp(buf, "map off")) mapSetOn(buf[5] == 'n');
    else if (!strncmp(buf, "hlp ", 4) && mapOn) mapFrame(buf + 4, n - 4);
    else if (!strncmp(buf, "ota ", 4)) otaSerial(buf + 4);
    else if (!strncmp(buf, "tap ", 4)) {  // "tap x y [x2 y2 ms]": a touch or a swipe, as /api/touch does
      int x = 0, y = 0, x2 = -1, y2 = -1, ms = 120;
      int k = sscanf(buf + 4, "%d %d %d %d %d", &x, &y, &x2, &y2, &ms);
      if (k >= 2) touchInject(x, y, k >= 4 ? x2 : x, k >= 4 ? y2 : y, ms);
    } else if (!strncmp(buf, "tile ", 5)) {  // "tile n": show main screen tile n (0 = home)
      int t = atoi(buf + 5);
      if (t >= 0 && t < tileCount) {
        if (lv_scr_act() != mainScr) lv_scr_load(mainScr);
        lv_obj_set_tile(tv, tileAt[t], LV_ANIM_OFF);
      }
    } else if (!strcmp(buf, "page map")) {
      pageMap();
    } else if (!strcmp(buf, "shot")) {  // the screen as raw RGB565 (big-endian), 480 x 320, after a "SHOT" line
      static uint16_t line[480];
      Serial.print("SHOT\n");
      for (int y = 0; y < 320; y++) {
        tftIdle();
        tft.readRect(0, y, 480, 1, line);
        Serial.write((const uint8_t *)line, sizeof(line));
      }
      Serial.flush();
    }
    n = 0;
  }
}

// loop(): Bluetooth events, incoming bytes, staleness. While guiding, the screen stays awake.
static void mapLoop() {
  mapSerial();
  if (mapBootWait) {
    bool timeOk = time(nullptr) > 1700000000;
    uint32_t el = millis() - mapBootWait;
    if (el > 25000 || (timeOk && (weatherGet().valid || el > 15000) && el > 3000)) {
      mapBootWait = 0;
      Serial.printf("MAP Wi-Fi done (time %s), starting Bluetooth\n", timeOk ? "ok" : "not synced");
      if (mapOn) {
        wifiSuspend(true);
        mapBleStart();
      }
    }
  }
  if (!mapBleUp) return;
  if (mapEvConn) {
    mapEvConn = false;
    mapNav.conn = true;
    mapNav.ver++;
    Serial.println("MAP phone connected");
  }
  if (mapEvDisc) {
    mapEvDisc = false;
    mapNav = MapNav();
    mapNav.ver = millis();
    mapLineLen = 0;
    if (mapIn) xStreamBufferReset(mapIn);
    Serial.println("MAP phone disconnected");
  }
  if (mapEvSub) {  // give Android a moment to raise the MTU, then declare ourselves (HLP: within 500 ms)
    mapEvSub = false;
    mapSubAt = millis() | 1;
  }
  if (mapSubAt && millis() - mapSubAt > 150) {
    mapSubAt = 0;
    mapSendDev();
  }
  uint8_t b[128];
  size_t n;
  while (mapIn && (n = xStreamBufferReceive(mapIn, b, sizeof(b), 0)) > 0) {
    for (size_t i = 0; i < n; i++) {
      if (b[i] == '\n') {
        if (!mapLineDrop && mapLineLen) mapFrame(mapLineBuf, mapLineLen);
        mapLineLen = 0;
        mapLineDrop = false;
      } else if (b[i] != '\r') {
        if (mapLineLen < sizeof(mapLineBuf) - 1) mapLineBuf[mapLineLen++] = (char)b[i];
        else mapLineDrop = true;  // oversized frame: thrown away up to its '\n'
      }
    }
  }
  if (mapNav.live && millis() - mapNav.at > 3000) {
    mapNav.live = false;
    mapNav.ver++;
  }
  static uint32_t awakeAt = 0;
  if (mapNav.live && mapNav.nav && millis() - awakeAt > 5000) {
    awakeAt = millis();
    if (!screenOff) lv_disp_trig_activity(nullptr);
  }
}

// ---------- drawing helpers (used by the home card and the Map page) ----------
static void mapDistText(char *b, size_t n, int m) {
  if (m < 0) b[0] = 0;
  else if (m < 1000) snprintf(b, n, "%d m", m < 100 ? m / 5 * 5 : m / 10 * 10);
  else if (m < 10000) snprintf(b, n, "%d.%d km", m / 1000, m % 1000 / 100);
  else snprintf(b, n, "%d km", (m + 500) / 1000);
}

static const char *mapAlertText(int k) {
  switch (k) {
    case 1: return DL("Công an", "Police");
    case 2: return DL("Camera tốc độ", "Speed camera");
    case 3: return DL("Camera đèn đỏ", "Red light camera");
    case 4: case 18: return DL("Nguy hiểm", "Hazard");
    case 5: return DL("Tai nạn", "Accident");
    case 6: return DL("Kẹt xe", "Traffic jam");
    case 7: return DL("Đường cấm", "Road closed");
    case 8: return DL("Giảm tốc", "Lower limit");
    case 9: return DL("Cấm vượt", "No passing");
    case 11: return DL("Đường sắt", "Railway");
    case 12: return DL("Trạm thu phí", "Toll booth");
    case 13: return DL("Xe dừng", "Stopped vehicle");
    case 14: return DL("Công trình", "Road works");
    case 15: return DL("Ổ gà", "Pothole");
    case 17: return DL("Làn bị chặn", "Blocked lane");
    default: return k >= 40 && k <= 48 ? DL("Camera", "Camera") : DL("Cảnh báo", "Alert");
  }
}

// Text clipped to a box: lv_draw_label() only stops at the clip area, not at the box.
static void mapText(lv_draw_ctx_t *ctx, const char *txt, const lv_font_t *f, lv_color_t col, int x1, int y1, int x2, int y2,
                    lv_text_align_t al = LV_TEXT_ALIGN_LEFT, lv_text_flag_t flag = LV_TEXT_FLAG_NONE) {
  if (!txt || !*txt) return;
  lv_draw_label_dsc_t ld;
  lv_draw_label_dsc_init(&ld);
  ld.font = f;
  ld.color = col;
  ld.align = al;
  ld.flag = flag;  // LV_TEXT_FLAG_EXPAND: one line, cut at the box
  lv_area_t a = {(lv_coord_t)x1, (lv_coord_t)y1, (lv_coord_t)x2, (lv_coord_t)y2}, clip;
  if (!_lv_area_intersect(&clip, ctx->clip_area, &a)) return;
  const lv_area_t *old = ctx->clip_area;
  ctx->clip_area = &clip;
  lv_draw_label(ctx, &ld, &a, txt, nullptr);
  ctx->clip_area = old;
}

static void mapLine(lv_draw_ctx_t *ctx, int x1, int y1, int x2, int y2, int w, lv_color_t col) {
  lv_draw_line_dsc_t d;
  lv_draw_line_dsc_init(&d);
  d.width = w;
  d.color = col;
  d.round_start = d.round_end = 1;
  lv_point_t p1 = {(lv_coord_t)x1, (lv_coord_t)y1}, p2 = {(lv_coord_t)x2, (lv_coord_t)y2};
  lv_draw_line(ctx, &d, &p1, &p2);
}

static void mapDisc(lv_draw_ctx_t *ctx, int cx, int cy, int r, lv_color_t fill, int border = 0, lv_color_t bcol = lv_color_hex(0)) {
  lv_draw_rect_dsc_t d;
  lv_draw_rect_dsc_init(&d);
  d.radius = LV_RADIUS_CIRCLE;
  d.bg_color = fill;
  d.bg_opa = LV_OPA_COVER;
  d.border_width = border;
  d.border_color = bcol;
  lv_area_t a = {(lv_coord_t)(cx - r), (lv_coord_t)(cy - r), (lv_coord_t)(cx + r - 1), (lv_coord_t)(cy + r - 1)};
  lv_draw_rect(ctx, &d, &a);
}

// Speed limit sign: white disc, red ring, the number.
static void mapLimitSign(lv_draw_ctx_t *ctx, int cx, int cy, int r, int lim, const lv_font_t *f) {
  mapDisc(ctx, cx, cy, r, lv_color_hex(0xFFFFFF), max(3, r / 5), lv_color_hex(0xE53935));
  char b[8];
  snprintf(b, sizeof(b), "%d", lim);
  int h = lv_font_get_line_height(f);
  mapText(ctx, b, f, lv_color_hex(0x111111), cx - r, cy - h / 2, cx + r, cy + h, LV_TEXT_ALIGN_CENTER);
}

// The manoeuvre arrow in a box of side s at (x, y). Paths are on a 100x100 grid, drawn for the left-hand turns and
// mirrored for the right-hand ones.
static void mapArrow(lv_draw_ctx_t *ctx, int x, int y, int s, int trn, int exitNo, lv_color_t col) {
  bool right = trn == 3 || trn == 5 || trn == 7 || trn == 9 || trn == 12 || trn == 14 || trn == 16;
  auto X = [&](float gx) { return x + (int)((right ? 100 - gx : gx) * s / 100.0f); };
  auto Y = [&](float gy) { return y + (int)(gy * s / 100.0f); };
  int w = max(4, s * 13 / 100);
  lv_color_t faint = lv_color_hex(0x5A6488);
  // a polyline ending in an arrow head
  auto path = [&](const float (*p)[2], int n) {
    for (int i = 0; i + 1 < n; i++) {
      float x2 = p[i + 1][0], y2 = p[i + 1][1];
      if (i + 2 == n) {  // stop the shaft short of the tip so the head stays sharp
        float dx = x2 - p[i][0], dy = y2 - p[i][1], l = sqrtf(dx * dx + dy * dy);
        x2 -= dx / l * 14;
        y2 -= dy / l * 14;
      }
      mapLine(ctx, X(p[i][0]), Y(p[i][1]), X(x2), Y(y2), w, col);
    }
    float ex = p[n - 1][0], ey = p[n - 1][1], dx = ex - p[n - 2][0], dy = ey - p[n - 2][1], l = sqrtf(dx * dx + dy * dy);
    dx /= l;
    dy /= l;
    float bx = ex - dx * 26, by = ey - dy * 26;  // head: 26 long, 44 wide
    lv_point_t tri[3] = {{(lv_coord_t)X(ex), (lv_coord_t)Y(ey)},
                         {(lv_coord_t)X(bx - dy * 22), (lv_coord_t)Y(by + dx * 22)},
                         {(lv_coord_t)X(bx + dy * 22), (lv_coord_t)Y(by - dx * 22)}};
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = col;
    rd.bg_opa = LV_OPA_COVER;
    lv_draw_polygon(ctx, &rd, tri, 3);
  };
  switch (trn) {
    case 2: case 3: {  // turn
      static const float p[][2] = {{58, 94}, {58, 48}, {12, 48}};
      path(p, 3);
      break;
    }
    case 4: case 5: {  // slight
      static const float p[][2] = {{60, 94}, {60, 58}, {22, 20}};
      path(p, 3);
      break;
    }
    case 6: case 7: {  // sharp
      static const float p[][2] = {{64, 94}, {64, 34}, {20, 78}};
      path(p, 3);
      break;
    }
    case 8: case 9: {  // U-turn: up, over, down
      static const float p[][2] = {{72, 94}, {72, 44}, {68, 30}, {58, 22}, {46, 22}, {36, 30}, {32, 44}, {32, 82}};
      path(p, 8);
      break;
    }
    case 13: case 14: case 15: case 16: {  // keep / exit: the other branch faint
      mapLine(ctx, X(58), Y(60), X(80), Y(12), w, faint);
      static const float p[][2] = {{58, 94}, {58, 60}, {30, 34}, {30, 10}};
      path(p, 4);
      break;
    }
    case 10: case 11: case 12: case 19: case 20: {  // roundabout: ring, entry, the exit
      int r = s * 20 / 100;
      lv_draw_arc_dsc_t ad;
      lv_draw_arc_dsc_init(&ad);
      ad.width = w * 3 / 4;
      ad.color = col;
      lv_point_t c = {(lv_coord_t)(x + s / 2), (lv_coord_t)Y(46)};
      lv_draw_arc(ctx, &ad, &c, r, 0, 360);
      mapLine(ctx, x + s / 2, Y(94), x + s / 2, Y(68), w, col);
      if (trn == 19) {
        static const float p[][2] = {{50, 26}, {50, 2}};
        path(p, 2);
      } else if (trn == 20) {
        static const float p[][2] = {{40, 64}, {40, 66}, {36, 96}};
        path(p, 3);
      } else if (trn == 10) {
        static const float p[][2] = {{63, 30}, {84, 8}};
        path(p, 2);
      } else {
        static const float p[][2] = {{30, 46}, {4, 46}};
        path(p, 2);
      }
      if (exitNo > 0) {
        char b[4];
        snprintf(b, sizeof(b), "%d", exitNo);
        mapText(ctx, b, s >= 100 ? F_TITLE : F_BODY, col, x, Y(46) - (s >= 100 ? 11 : 8), x + s, Y(70), LV_TEXT_ALIGN_CENTER);
      }
      break;
    }
    case 17: {  // arrived: a pin
      mapDisc(ctx, X(50), Y(38), s * 26 / 100, col);
      lv_point_t tri[3] = {{(lv_coord_t)X(28), (lv_coord_t)Y(48)}, {(lv_coord_t)X(72), (lv_coord_t)Y(48)}, {(lv_coord_t)X(50), (lv_coord_t)Y(94)}};
      lv_draw_rect_dsc_t rd;
      lv_draw_rect_dsc_init(&rd);
      rd.bg_color = col;
      rd.bg_opa = LV_OPA_COVER;
      lv_draw_polygon(ctx, &rd, tri, 3);
      mapDisc(ctx, X(50), Y(38), s * 10 / 100, C_CARD);
      break;
    }
    default: {  // straight on (and "no manoeuvre")
      static const float p[][2] = {{50, 94}, {50, 6}};
      path(p, 2);
      break;
    }
  }
}

static void mapSpeedText(char *b, size_t n) {
  if (mapNav.spd >= 0) snprintf(b, n, "%d", mapNav.spd);
  else strlcpy(b, "--", n);
}

static void mapEtaText(char *b, size_t n) {  // "12.4 km · 25 phút"
  char dist[16] = "";
  if (mapNav.rm >= 0) mapDistText(dist, sizeof(dist), mapNav.rm);
  else if (mapNav.rkm >= 0) snprintf(dist, sizeof(dist), "%.1f km", mapNav.rkm);
  if (mapNav.rmin >= 0) {
    if (mapNav.rmin >= 60) snprintf(b, n, "%s%s%dh%02d", dist, dist[0] ? " · " : "", mapNav.rmin / 60, mapNav.rmin % 60);
    else snprintf(b, n, "%s%s%d %s", dist, dist[0] ? " · " : "", mapNav.rmin, DL("phút", "min"));
  } else {
    strlcpy(b, dist, n);
  }
}

// The waiting / connected-but-idle message, shared by both screens.
static const char *mapIdleTitle() {
  if (!mapBleUp) return DL("Bluetooth chưa bật", "Bluetooth is off");
  if (!mapNav.conn) return DL("Chờ điện thoại kết nối", "Waiting for the phone");
  return DL("Đã kết nối - mở Waze", "Connected - open Waze");
}
static const char *mapIdleHint() {
  if (!mapNav.conn)
    return DL("Waze Mod > Cài đặt Mod > Thiết bị > HUD Link: chọn BLE GATT, chọn \"Zin100 HUD\" rồi bật HUD Link.",
              "Waze Mod > Mod settings > Devices > HUD Link: pick BLE GATT, choose \"Zin100 HUD\", switch HUD Link on.");
  return DL("Chưa nhận dữ liệu. Mở Waze trên điện thoại và chọn điểm đến.", "No data yet. Open Waze on the phone and pick a destination.");
}

// ---------- home card (in place of the month calendar, 220 x 166) ----------
static lv_obj_t *hNav = nullptr;
static uint32_t hNavVer = 0;

static void mapCardDraw(lv_event_t *e) {
  lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
  lv_area_t g;
  lv_obj_get_coords(hNav, &g);
  int x = g.x1, y = g.y1, W = lv_area_get_width(&g);
  char b[48];
  const MapNav &n = mapNav;
  if (!n.live) {  // waiting
    mapText(ctx, LV_SYMBOL_GPS "  " , F_LABEL, C_ACCENT, x + 12, y + 10, x + 40, y + 30);
    mapText(ctx, DL("Bản đồ", "Map"), F_LABEL, C_TEXT, x + 34, y + 10, x + W - 12, y + 30);
    mapText(ctx, LV_SYMBOL_BLUETOOTH, F_LABEL, n.conn ? C_OK : C_MUTED, x + W - 34, y + 10, x + W - 12, y + 30, LV_TEXT_ALIGN_RIGHT);
    mapText(ctx, mapIdleTitle(), F_LABEL, n.conn ? C_OK : C_WARN, x + 12, y + 44, x + W - 12, y + 66);
    mapText(ctx, mapIdleHint(), F_CAPTION, C_MUTED, x + 12, y + 72, x + W - 12, y + 160);
    return;
  }
  if (n.nav) {
    mapArrow(ctx, x + 10, y + 12, 66, n.trn, n.exit, C_TEXT);
    mapDistText(b, sizeof(b), n.dst);
    mapText(ctx, b, F_HEADING, C_ACCENT, x + 86, y + 10, x + W - 8, y + 42);
    mapText(ctx, n.st2[0] ? n.st2 : n.st, F_BODY, C_TEXT, x + 86, y + 46, x + W - 8, y + 88);
  } else {  // free drive: the street we are on
    mapText(ctx, DL("Đang chạy tự do", "Free drive"), F_CAPTION, C_MUTED, x + 12, y + 10, x + W - 12, y + 26);
    mapText(ctx, n.st[0] ? n.st : DL("(chưa rõ tên đường)", "(unknown street)"), F_LABEL, C_TEXT, x + 12, y + 30, x + W - 12, y + 88);
  }
  lv_draw_rect_dsc_t ln;
  lv_draw_rect_dsc_init(&ln);
  ln.bg_color = lv_color_hex(0xFFFFFF);
  ln.bg_opa = LV_OPA_10;
  lv_area_t la = {(lv_coord_t)(x + 10), (lv_coord_t)(y + 96), (lv_coord_t)(x + W - 10), (lv_coord_t)(y + 96)};
  lv_draw_rect(ctx, &ln, &la);
  // bottom: speed, limit sign, then the arrival time - or the nearest alert
  mapSpeedText(b, sizeof(b));
  mapText(ctx, b, F_HEADING, n.over ? C_DANGER : C_TEXT, x + 10, y + 104, x + 70, y + 136, LV_TEXT_ALIGN_CENTER);
  mapText(ctx, "km/h", F_CAPTION, C_MUTED, x + 10, y + 136, x + 70, y + 152, LV_TEXT_ALIGN_CENTER);
  int rx = x + 74;
  if (n.lim > 0) {
    mapLimitSign(ctx, x + 92, y + 130, 18, n.lim, F_BODY);
    rx = x + 116;
  }
  if (n.alr > 0 && n.alrD >= 0 && n.alrD <= 1000) {
    mapText(ctx, LV_SYMBOL_WARNING, F_BODY, C_WARN, rx, y + 106, rx + 20, y + 124);
    mapText(ctx, mapAlertText(n.alr), F_CAPTION, C_WARN, rx + 20, y + 108, x + W - 4, y + 124, LV_TEXT_ALIGN_LEFT, LV_TEXT_FLAG_EXPAND);
    mapDistText(b, sizeof(b), n.alrD);
    mapText(ctx, b, F_BODY, C_TEXT, rx, y + 134, x + W - 8, y + 154);
  } else if (n.nav && n.eta[0]) {
    snprintf(b, sizeof(b), "%s %s", DL("Đến", "ETA"), n.eta);
    mapText(ctx, b, F_LABEL, C_TEXT, rx, y + 108, x + W - 8, y + 130);
    mapEtaText(b, sizeof(b));
    mapText(ctx, b, F_CAPTION, C_MUTED, rx, y + 132, x + W - 8, y + 150);
  }
}

// Home: the card shows the guidance while the map is on, the month calendar otherwise.
static lv_obj_t *mapCalObj = nullptr;  // home.h's calendar drawing object
static void mapHomeApply() {
  if (!hNav || !mapCalObj) return;
  if (mapOn) {
    lv_obj_add_flag(mapCalObj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(hNav, LV_OBJ_FLAG_HIDDEN);
  } else {
    lv_obj_clear_flag(mapCalObj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(hNav, LV_OBJ_FLAG_HIDDEN);
  }
}
static void mapHomeTick(lv_timer_t *) {  // 4x a second: redraw the card when the state moved
  mapHomeApply();
  if (!mapOn || mapNav.ver == hNavVer || screenOff || lv_scr_act() != mainScr) return;
  hNavVer = mapNav.ver;
  lv_obj_invalidate(hNav);
}
static void mapHomeBuild(lv_obj_t *card, lv_obj_t *calObj, int w, int h) {
  mapCalObj = calObj;
  hNav = lv_obj_create(card);
  lv_obj_remove_style_all(hNav);
  lv_obj_set_size(hNav, w, h);
  lv_obj_clear_flag(hNav, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(hNav, mapCardDraw, LV_EVENT_DRAW_MAIN, nullptr);
  mapHomeApply();
  lv_timer_create(mapHomeTick, 250, nullptr);
}

// ---------- the Map page ----------
static lv_obj_t *mpHud = nullptr, *mpStatus = nullptr, *mpBtn = nullptr, *mpBtnLbl = nullptr;
static uint32_t mpVer = 0;

static void mapPageDraw(lv_event_t *e) {
  lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
  lv_area_t g;
  lv_obj_get_coords(mpHud, &g);
  int x = g.x1, y = g.y1, W = lv_area_get_width(&g), H = lv_area_get_height(&g);
  char b[48];
  const MapNav &n = mapNav;
  if (!mapOn) {
    mapText(ctx, LV_SYMBOL_GPS, F_HEADING, C_ACCENT, x + 18, y + 18, x + 60, y + 52);
    mapText(ctx, DL("Dẫn đường từ Waze lên màn hình này", "Waze guidance on this screen"), F_TITLE, C_TEXT, x + 60, y + 22, x + W - 16, y + 50);
    mapText(ctx,
            DL("Bật bản đồ: thiết bị phát Bluetooth tên \"Zin100 HUD\". Trên điện thoại Android cài Waze Mod, vào Cài đặt Mod > "
               "Thiết bị > HUD Link, chọn BLE GATT, chọn \"Zin100 HUD\" rồi bật HUD Link.\n\nKhi bản đồ đang bật, màn hình chính "
               "hiện hướng rẽ thay cho lịch tháng; Wi-Fi tạm tắt để đủ bộ nhớ. Tắt bản đồ thì lịch và Wi-Fi trở lại.",
               "Turn the map on: the device shows up over Bluetooth as \"Zin100 HUD\". On the Android phone, in Waze Mod open "
               "Mod settings > Devices > HUD Link, pick BLE GATT, choose \"Zin100 HUD\" and switch HUD Link on.\n\nWhile the map "
               "is on, the home screen shows the next turn in place of the month calendar and Wi-Fi pauses to free memory. Turn it "
               "off to get the calendar and Wi-Fi back."),
            F_BODY, C_MUTED, x + 18, y + 64, x + W - 16, y + H - 8);
    return;
  }
  if (!n.live) {
    mapText(ctx, LV_SYMBOL_BLUETOOTH, F_HEADING, n.conn ? C_OK : C_MUTED, x + 18, y + 18, x + 50, y + 52);
    mapText(ctx, mapIdleTitle(), F_TITLE, n.conn ? C_OK : C_WARN, x + 56, y + 22, x + W - 16, y + 50);
    mapText(ctx, mapIdleHint(), F_BODY, C_MUTED, x + 18, y + 66, x + W - 16, y + H - 8);
    return;
  }
  if (n.nav) {
    mapArrow(ctx, x + 22, y + 10, 112, n.trn, n.exit, C_TEXT);
    mapDistText(b, sizeof(b), n.dst);
    mapText(ctx, b, F_DISPLAY, C_ACCENT, x + 164, y + 8, x + W - 12, y + 66);
    mapText(ctx, n.st2[0] ? n.st2 : n.st, F_TITLE, C_TEXT, x + 166, y + 70, x + W - 12, y + 122);
  } else {
    mapText(ctx, DL("Đang chạy tự do - chưa có lộ trình", "Free drive - no route"), F_BODY, C_MUTED, x + 18, y + 14, x + W - 16, y + 34);
    mapText(ctx, n.st[0] ? n.st : DL("(chưa rõ tên đường)", "(unknown street)"), F_HEADING, C_TEXT, x + 18, y + 40, x + W - 16, y + 120);
  }
  // bottom strip
  int by = y + 130;
  mapSpeedText(b, sizeof(b));
  mapText(ctx, b, F_DISPLAY, n.over ? C_DANGER : C_TEXT, x + 8, by, x + 120, by + 56, LV_TEXT_ALIGN_CENTER);
  mapText(ctx, "km/h", F_CAPTION, C_MUTED, x + 120, by + 30, x + 160, by + 46);
  int rx = x + 166;
  if (n.lim > 0) {
    mapLimitSign(ctx, x + 196, by + 28, 26, n.lim, F_TITLE);
    rx = x + 236;
  }
  if (n.alr > 0 && n.alrD >= 0 && n.alrD <= 1500) {
    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.radius = 12;
    rd.bg_color = lv_color_hex(0x3A2A08);
    rd.bg_opa = LV_OPA_COVER;
    lv_area_t a = {(lv_coord_t)rx, (lv_coord_t)(by + 2), (lv_coord_t)(x + W - 8), (lv_coord_t)(by + 56)};
    lv_draw_rect(ctx, &rd, &a);
    mapText(ctx, LV_SYMBOL_WARNING, F_TITLE, C_WARN, rx + 10, by + 8, rx + 36, by + 30);
    if (n.alr == 8 && n.alrV > 0) snprintf(b, sizeof(b), "%s %d", mapAlertText(n.alr), n.alrV);
    else strlcpy(b, mapAlertText(n.alr), sizeof(b));
    mapText(ctx, b, F_LABEL, C_WARN, rx + 38, by + 8, x + W - 14, by + 28);
    mapDistText(b, sizeof(b), n.alrD);
    mapText(ctx, b, F_LABEL, C_TEXT, rx + 38, by + 32, x + W - 14, by + 52);
  } else if (n.nav) {
    if (n.eta[0]) {
      snprintf(b, sizeof(b), "%s %s", DL("Đến lúc", "Arrive"), n.eta);
      mapText(ctx, b, F_TITLE, C_TEXT, rx, by + 6, x + W - 12, by + 30);
    }
    mapEtaText(b, sizeof(b));
    mapText(ctx, b, F_BODY, C_MUTED, rx, by + 34, x + W - 12, by + 54);
  } else if (n.avg) {
    snprintf(b, sizeof(b), "%s", DL("Đang trong vùng cấm vượt", "No-passing zone"));
    mapText(ctx, b, F_BODY, C_WARN, rx, by + 18, x + W - 12, by + 40);
  }
}

static void mapPageRefresh() {
  if (!mpHud) return;
  char b[96];
  if (!mapOn) snprintf(b, sizeof(b), "%s", DL("Bản đồ đang tắt", "The map is off"));
  else if (mapNav.conn) snprintf(b, sizeof(b), LV_SYMBOL_BLUETOOTH " %s", DL("Đã kết nối điện thoại", "Phone connected"));
  else snprintf(b, sizeof(b), LV_SYMBOL_BLUETOOTH " %s \"%s\"", DL("Đang phát:", "Visible as"), MAP_BLE_NAME);
  setText(mpStatus, b);
  lv_obj_set_style_text_color(mpStatus, mapOn ? (mapNav.conn ? C_OK : C_ACCENT) : C_MUTED, 0);
  setText(mpBtnLbl, mapOn ? DL("Tắt bản đồ", "Turn the map off") : DL("Bật bản đồ", "Turn the map on"));
  lv_obj_set_style_bg_color(mpBtn, mapOn ? C_CARD : C_ACCENT, 0);
  lv_obj_set_style_text_color(mpBtnLbl, mapOn ? C_TEXT : lv_color_hex(0x04101A), 0);
  lv_obj_invalidate(mpHud);
  mpVer = mapNav.ver;
}

static void pageMap() {
  lv_obj_t *c;
  lv_obj_t *s = pageBegin("Map", &c);
  lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
  mpHud = makeCard(c, 456, 196);
  lv_obj_add_event_cb(mpHud, mapPageDraw, LV_EVENT_DRAW_MAIN_END, nullptr);
  lv_obj_t *row = lv_obj_create(c);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 456, 40);
  lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
  mpStatus = makeLabel(row, "", F_BODY, C_MUTED);
  lv_obj_set_width(mpStatus, 270);
  lv_label_set_long_mode(mpStatus, LV_LABEL_LONG_DOT);
  lv_obj_align(mpStatus, LV_ALIGN_LEFT_MID, 4, 0);
  mpBtn = lv_btn_create(row);
  lv_obj_set_size(mpBtn, 170, 38);
  lv_obj_align(mpBtn, LV_ALIGN_RIGHT_MID, 0, 0);
  lv_obj_set_style_radius(mpBtn, 19, 0);
  lv_obj_set_style_shadow_width(mpBtn, 0, 0);
  lv_obj_set_style_border_width(mpBtn, 1, 0);
  lv_obj_set_style_border_color(mpBtn, C_BORDER, 0);
  mpBtnLbl = makeLabel(mpBtn, "", F_LABEL, C_TEXT);
  lv_obj_center(mpBtnLbl);
  lv_obj_add_event_cb(
      mpBtn,
      [](lv_event_t *) {
        soundPlay(SND(SND_TAP), 0, false);
        mapSetOn(!mapOn);
        mapPageRefresh();
      },
      LV_EVENT_CLICKED, nullptr);
  lv_obj_add_event_cb(
      s,
      [](lv_event_t *) {
        mpHud = mpStatus = mpBtn = mpBtnLbl = nullptr;
      },
      LV_EVENT_DELETE, nullptr);
  mapPageRefresh();
  pageTimer(s, [](lv_timer_t *) {
    if (mpHud && mapNav.ver != mpVer) mapPageRefresh();
  }, 250);
  pageShow(s);
}

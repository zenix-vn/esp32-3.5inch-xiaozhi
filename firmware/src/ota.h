#pragma once
// Automatic firmware updates from ai.hocde.vn, through the microSD card.
//
// The app partition (app0) takes nearly all of the 4 MB flash, so there is no room for a second copy of the
// firmware. Instead:
//   1. a background task asks https://ai.hocde.vn/api/ota/zin100?b=<FW_BUILD> every 6 hours (and when the user taps
//      "Check for updates"); the answer names the newest build, its URL, size and SHA-256,
//   2. a newer build is downloaded to /update/zin100.bin on the card (checked against the SHA-256 as it arrives),
//      with /update/zin100.json beside it,
//   3. once the device is idle (screen off or ambient, nothing playing, map off, battery fine) - or right away when
//      the user taps "Install now" - it boots the small "updater" app (../updater, partition ota_1), which checks
//      the file again, writes it into app0, verifies it from flash and boots it,
//   4. the new firmware finds /update/result.txt and says how it went.
// min_build > FW_BUILD in the answer means the new build needs a flash by cable (new partition table...): the device
// only tells the user. Automatic installs can be turned off in Settings > Software update.
// Included by main.cpp after power.h (uses sdOk, screenOff, ambOn, mapOn, mapNav, micUp, aBgOn, batUsb, batPct).
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_ota_ops.h>
#include <mbedtls/sha256.h>
#include "net_lock.h"
#include "ota_roots.h"

#define OTA_SLUG "zin100"
#define OTA_API "https://ai.hocde.vn/api/ota/" OTA_SLUG
static const char *OTA_BIN = "/update/zin100.bin", *OTA_TMP = "/update/zin100.tmp", *OTA_MAN = "/update/zin100.json",
                  *OTA_RES = "/update/result.txt";

enum OtaState : uint8_t { OTA_IDLE, OTA_CHECKING, OTA_LATEST, OTA_DOWNLOADING, OTA_READY, OTA_NEEDS_CARD, OTA_NEEDS_CABLE, OTA_FAILED };
static volatile OtaState otaState = OTA_IDLE;
static volatile int otaPct = 0;                    // download progress
static volatile bool otaCheckReq = false;          // "Check for updates" tapped
static bool otaAuto = true;                        // Settings: download and install by itself
static int otaNewBuild = 0;                        // build offered by the server (0: none)
static char otaNewVer[24] = "", otaErr[64] = "";   // written by the task before otaState changes
static char otaNotes[200] = "";
static char otaResult[48] = "";                    // /update/result.txt of the last install, shown once after boot

static const esp_partition_t *otaUpdaterPart() {
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, nullptr);
}

static void otaFail(const char *why) {
  strlcpy(otaErr, why, sizeof(otaErr));
  otaState = OTA_FAILED;
  Serial.printf("OTA failed: %s\n", why);
}

static void otaHex(const uint8_t *h, char *out) {
  for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
}

// The file already on the card is this build (an earlier download that was not installed yet).
static bool otaHaveFile(int build, const char *sha, size_t size) {
  File m = SD.open(OTA_MAN, FILE_READ);
  if (!m) return false;
  String s = m.readString();
  m.close();
  JsonDocument d;
  if (deserializeJson(d, s) || (d["build"] | 0) != build || strcmp(d["sha256"] | "", sha) != 0) return false;
  File f = SD.open(OTA_BIN, FILE_READ);
  bool ok = f && f.size() == size;
  if (f) f.close();
  return ok;
}

// Stream url into OTA_TMP, hashing as it goes; on a match rename it to OTA_BIN and write OTA_MAN.
static bool otaDownload(const char *url, size_t size, const char *sha, int build) {
  if (!SD.exists("/update")) SD.mkdir("/update");
  if (SD.totalBytes() - SD.usedBytes() < (uint64_t)size + 256 * 1024) {
    otaFail(DL("Thẻ nhớ đầy", "The card is full"));
    return false;
  }
  SD.remove(OTA_TMP);
  File f = SD.open(OTA_TMP, FILE_WRITE);
  if (!f) {
    otaFail(DL("Không ghi được thẻ nhớ", "Cannot write to the card"));
    return false;
  }
  WiFiClientSecure tls;
  tls.setCACert(OTA_ROOTS_PEM);
  HTTPClient http;
  http.setTimeout(15000);
  http.useHTTP10(true);  // no chunked encoding: the body is read raw below
  bool ok = false;
  if (http.begin(tls, url) && http.GET() == 200 && (http.getSize() < 0 || (size_t)http.getSize() == size)) {
    WiFiClient *c = http.getStreamPtr();
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts_ret(&ctx, 0);
    static uint8_t b[2048];
    size_t got = 0;
    uint32_t lastData = millis();
    while (got < size && millis() - lastData < 20000 && wifiConnected()) {
      int n = c->available();
      if (n <= 0) {
        if (!c->connected()) break;
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }
      n = c->readBytes(b, n < (int)sizeof(b) ? n : (int)sizeof(b));
      if (n <= 0) continue;
      if (f.write(b, n) != (size_t)n) break;
      mbedtls_sha256_update_ret(&ctx, b, n);
      got += n;
      otaPct = got * 100 / size;
      lastData = millis();
    }
    uint8_t h[32];
    mbedtls_sha256_finish_ret(&ctx, h);
    mbedtls_sha256_free(&ctx);
    char hex[65];
    otaHex(h, hex);
    ok = got == size && strcasecmp(hex, sha) == 0;
    if (!ok) Serial.printf("OTA download: %u of %u bytes, sha %s\n", (unsigned)got, (unsigned)size, hex);
  }
  http.end();
  f.close();
  if (!ok) {
    SD.remove(OTA_TMP);
    otaFail(DL("Tải về bị lỗi, sẽ thử lại sau", "Download failed, will try again later"));
    return false;
  }
  SD.remove(OTA_BIN);
  SD.rename(OTA_TMP, OTA_BIN);
  File m = SD.open(OTA_MAN, FILE_WRITE);
  if (m) {
    m.printf("{\"build\":%d,\"size\":%u,\"sha256\":\"%s\"}", build, (unsigned)size, sha);
    m.close();
  }
  return true;
}

// One check (and download, when wanted). Runs in otaTask with the network lock held.
static void otaCheck(bool download) {
  otaState = OTA_CHECKING;
  Serial.printf("OTA check: free heap %u, largest %u\n", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());
  if (ESP.getFreeHeap() < 45000 || ESP.getMaxAllocHeap() < 20000) {  // TLS: ~40 KB in all, its 16 KB input buffer in one piece
    otaFail(DL("Thiếu bộ nhớ, sẽ thử lại sau", "Low memory, will try again later"));
    return;
  }
  char url[160];
  snprintf(url, sizeof(url), OTA_API "?b=%d&id=%s&hw=esp32-2432s035", FW_BUILD, WiFi.macAddress().c_str());
  WiFiClientSecure tls;
  tls.setCACert(OTA_ROOTS_PEM);
  HTTPClient http;
  http.setTimeout(10000);
  http.useHTTP10(true);
  int st = http.begin(tls, url) ? http.GET() : -1;
  String body = st == 200 ? http.getString() : String();
  http.end();
  JsonDocument d;
  if (st == 404) {  // updates not published for this device yet
    otaNewBuild = 0;
    otaState = OTA_LATEST;
    return;
  }
  if (st != 200 || deserializeJson(d, body)) {
    otaFail(DL("Không kết nối được ai.hocde.vn", "Cannot reach ai.hocde.vn"));
    return;
  }
  int build = d["build"] | 0, minBuild = d["min_build"] | 0;
  size_t size = d["size"] | 0;
  const char *sha = d["sha256"] | "", *bin = d["url"] | "";
  strlcpy(otaNewVer, d["version"] | "", sizeof(otaNewVer));
  strlcpy(otaNotes, d["notes"] | "", sizeof(otaNotes));
  Serial.printf("OTA server build %d (min %d), this is %d\n", build, minBuild, FW_BUILD);
  if (build <= FW_BUILD) {
    otaNewBuild = 0;
    otaState = OTA_LATEST;
    return;
  }
  otaNewBuild = build;
  if (minBuild > FW_BUILD) {
    otaState = OTA_NEEDS_CABLE;
    return;
  }
  if (!sdOk) {
    otaState = OTA_NEEDS_CARD;
    return;
  }
  if (strlen(sha) != 64 || !size || strncmp(bin, "https://", 8) != 0) {
    otaFail(DL("Thông tin bản mới không hợp lệ", "Bad update info"));
    return;
  }
  if (otaHaveFile(build, sha, size)) {
    otaState = OTA_READY;
    return;
  }
  if (!download) {  // auto updates off: wait for the user to tap the button
    otaState = OTA_IDLE;
    return;
  }
  otaPct = 0;
  otaState = OTA_DOWNLOADING;
  Serial.printf("OTA downloading build %d, %u bytes\n", build, (unsigned)size);
  if (otaDownload(bin, size, sha, build)) {
    otaState = OTA_READY;
    Serial.println("OTA ready on the card");
  }
}

// Map on: Bluetooth leaves ~30 KB of heap, too little for HTTPS. Once a day, while nobody uses the device, otaLoop()
// restarts it once without Bluetooth (the "probe" boot, map.h btInUse()); that boot checks, downloads, installs if
// there is something new and otherwise restarts back into the map.
static bool otaProbe = false;
static bool otaInstallNow();

static void otaTask(void *) {
  uint32_t nextAt = millis() + (otaProbe ? 0 : 90000);  // 1.5 min after boot: time sync and weather go first
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    bool manual = otaCheckReq;
    if (!manual && (!otaAuto || (int32_t)(millis() - nextAt) < 0)) continue;
    if (otaState == OTA_READY && !manual) continue;  // waiting for an idle moment to install
    if (!wifiConnected() || wifiSuspended()) {
      if (otaProbe && millis() > 90000) {  // probe boot without Wi-Fi: back to the map
        Serial.println("OTA probe: no Wi-Fi, back to the map");
        esp_restart();
      }
      if (manual) {
        otaCheckReq = false;
        otaFail(DL("Chưa có Wi-Fi", "No Wi-Fi"));
      }
      continue;
    }
    otaCheckReq = false;
    xSemaphoreTake(netMutex(), portMAX_DELAY);
    otaCheck(otaAuto || manual);
    xSemaphoreGive(netMutex());
    if (otaProbe) {  // install right away (the device is idle), else back to the map
      if (otaState == OTA_READY) otaInstallNow();
      Serial.println("OTA probe done, back to the map");
      delay(500);
      esp_restart();
    }
    nextAt = millis() + (otaState == OTA_FAILED ? 30UL : 360UL) * 60000UL;  // retry a failure after 30 min
  }
}

// Boots the updater. Returns false (and says why) if the updater partition is missing or empty.
static bool otaInstallNow() {
  if (otaState != OTA_READY) return false;
  const esp_partition_t *u = otaUpdaterPart();
  if (!u || esp_ota_set_boot_partition(u) != ESP_OK) {
    otaFail(DL("Thiếu phần cài đặt: cần nạp lại bằng cáp một lần", "No updater: flash once by USB cable"));
    return false;
  }
  Serial.printf("OTA installing build %d: restarting into the updater\n", otaNewBuild);
  soundStop();
  SD.end();
  delay(200);
  esp_restart();
  return true;
}

// The board is not in use: install without interrupting anyone.
static bool otaIdleMoment() {
  if (!otaAuto || otaState != OTA_READY || (mapOn && mapNav.conn) || micUp || aBgOn || aFxOn) return false;
  if (batPresent && !batUsb && batPct >= 0 && batPct < 30) return false;  // ~40 s of flash writing on a low battery
  return screenOff || ambOn || lv_disp_get_inactive_time(nullptr) > 20UL * 60000UL;
}

static void otaBegin() {
  Preferences p;
  p.begin("ota", true);
  otaAuto = p.getBool("auto", true);
  p.end();
  if (otaProbeNvs()) {  // clear it first: whatever happens, the next boot is a normal one
    otaProbe = true;
    p.begin("ota", false);
    p.putUChar("probe", 0);
    p.end();
    Serial.println("OTA probe boot (Bluetooth off for this boot)");
    screenOff = true;  // it started while the screen was off: keep it dark (a touch wakes it as usual)
    gTouchWake = false;
    gTouchSwallow = true;
    ledcWrite(0, 0);
  }
  if (sdOk && SD.exists(OTA_RES)) {  // the updater has run: remember what it said, tell the user once the UI is up
    File f = SD.open(OTA_RES, FILE_READ);
    String r = f ? f.readString() : String();
    if (f) f.close();
    SD.remove(OTA_RES);
    strlcpy(otaResult, r.c_str(), sizeof(otaResult));
    Serial.printf("OTA updater said: %s\n", otaResult);
  }
  xTaskCreatePinnedToCore(otaTask, "ota", 8192, nullptr, 0, nullptr, 0);  // priority 0, as the weather task
}

static void otaSetAuto(bool on) {
  otaAuto = on;
  Preferences p;
  p.begin("ota", false);
  p.putBool("auto", on);
  p.end();
}

static void otaLoop() {  // from loop()
  static bool told = false;
  if (!told && otaResult[0] && lv_scr_act() == mainScr) {
    told = true;
    if (!strncmp(otaResult, "ok", 2)) {
      static char b[64];
      snprintf(b, sizeof(b), DL("Đã cập nhật phần mềm lên bản %s", "Updated to firmware %s"), FW_VERSION);
      uiToast(b, C_OK);
    } else {
      uiToast(DL("Cập nhật phần mềm không thành công", "The software update failed"), C_WARN);
    }
  }
  static uint32_t at = 0;
  if (millis() - at < 5000) return;
  at = millis();
  if (otaIdleMoment()) otaInstallNow();
  // map on (Bluetooth RAM kept): a probe boot once a day, while the screen is off and no phone is connected
  if (otaAuto && mapOn && mapBtMem && !mapNav.conn && (screenOff || ambOn) && millis() > 10UL * 60000UL &&
      !(batPresent && !batUsb && batPct >= 0 && batPct < 30)) {
    time_t now = time(nullptr);
    if (now < 1700000000) return;
    Preferences p;
    p.begin("ota", false);
    uint32_t last = p.getULong("probeT", 0);
    if ((uint32_t)now - last < 24UL * 3600UL) {
      p.end();
      return;
    }
    p.putULong("probeT", (uint32_t)now);
    p.putUChar("probe", 1);
    p.end();
    Serial.println("OTA probe: restarting without Bluetooth to look for updates");
    delay(200);
    esp_restart();
  }
}

static void otaSerial(const char *cmd) {  // debug console (map.h mapSerial)
  if (!strcmp(cmd, "check")) otaCheckReq = true;
  else if (!strcmp(cmd, "install")) otaInstallNow();
  else if (!strcmp(cmd, "probe")) {  // what otaLoop() does once a day with the map on
    Preferences p;
    p.begin("ota", false);
    p.putUChar("probe", 1);
    p.end();
    esp_restart();
  }
  Serial.printf("OTA state %d, offered %d (%s), this %d, %d%%, auto %d, err \"%s\"\n", otaState, otaNewBuild, otaNewVer, FW_BUILD, otaPct, otaAuto, otaErr);
}

// Short status for the Settings hub row / the update page.
static const char *otaStatusText(char *b, size_t n) {
  switch (otaState) {
    case OTA_CHECKING: return DL("Đang kiểm tra...", "Checking...");
    case OTA_LATEST: return DL("Đã là bản mới nhất", "Up to date");
    case OTA_DOWNLOADING: snprintf(b, n, DL("Đang tải bản %s: %d%%", "Downloading %s: %d%%"), otaNewVer, otaPct); return b;
    case OTA_READY:
      snprintf(b, n, otaAuto ? DL("Bản %s sẽ tự cài khi không dùng", "%s installs when idle") : DL("Bản %s đã sẵn sàng", "%s is ready"), otaNewVer);
      return b;
    case OTA_NEEDS_CARD: snprintf(b, n, DL("Có bản %s - cần thẻ nhớ", "%s available - needs a microSD card"), otaNewVer); return b;
    case OTA_NEEDS_CABLE: snprintf(b, n, DL("Bản %s cần nạp bằng cáp", "%s needs a USB cable flash"), otaNewVer); return b;
    case OTA_FAILED: return otaErr;
    default:
      if (otaNewBuild) {
        snprintf(b, n, DL("Có bản mới %s", "Version %s available"), otaNewVer);
        return b;
      }
      return "";
  }
}

// ---------- Settings > Software update ----------
static lv_obj_t *otaStLbl = nullptr, *otaBtn = nullptr, *otaBtnLbl = nullptr, *otaNotesLbl = nullptr;
static lv_timer_t *otaTimer = nullptr;

static void otaPageRefresh(lv_timer_t *) {
  if (!otaStLbl) return;
  char b[96];
  const char *s = otaStatusText(b, sizeof(b));
  lv_label_set_text(otaStLbl, s[0] ? s : (sdOk ? DL("Chưa kiểm tra", "Not checked yet") : DL("Cần thẻ nhớ để cập nhật", "A microSD card is needed")));
  lv_obj_set_style_text_color(otaStLbl, otaState == OTA_FAILED || otaState == OTA_NEEDS_CARD || otaState == OTA_NEEDS_CABLE ? C_WARN
                                         : otaState == OTA_READY ? C_OK : C_MUTED, 0);
  bool ready = otaState == OTA_READY, busy = otaState == OTA_CHECKING || otaState == OTA_DOWNLOADING || otaCheckReq;
  lv_label_set_text(otaBtnLbl, ready ? DL("Cài đặt ngay", "Install now")
                               : (otaNewBuild && otaState == OTA_IDLE) ? DL("Tải bản mới", "Download")
                                                                        : DL("Kiểm tra cập nhật", "Check for updates"));
  if (busy) lv_obj_add_state(otaBtn, LV_STATE_DISABLED);
  else lv_obj_clear_state(otaBtn, LV_STATE_DISABLED);
  lv_label_set_text(otaNotesLbl, otaNewBuild && otaNotes[0] ? otaNotes : "");
}

static void otaDoInstall() { otaInstallNow(); }

static void pageSettingsUpdate() {
  lv_obj_t *c;
  lv_obj_t *s = pageBegin(DL("Cập nhật phần mềm", "Software update"), &c);
  lv_obj_add_event_cb(s, [](lv_event_t *) {
    if (otaTimer) lv_timer_del(otaTimer);
    otaTimer = nullptr;
    otaStLbl = otaBtn = otaBtnLbl = otaNotesLbl = nullptr;
  }, LV_EVENT_DELETE, nullptr);
  char b[48];
  lv_obj_t *g = stGroup(c);
  snprintf(b, sizeof(b), "%s (build %d)", FW_VERSION, FW_BUILD);
  stRow(g, "i", 0x6C7A99, DL("Phiên bản", "Version"), b, C_MUTED, nullptr, false);
  lv_obj_t *r = stRow(g, LV_SYMBOL_REFRESH, 0x2FB67C, DL("Tự động cập nhật", "Automatic updates"), "", C_MUTED, nullptr, false);
  lv_obj_t *sw = lv_switch_create(r);
  lv_obj_set_size(sw, 52, 28);
  lv_obj_align(sw, LV_ALIGN_RIGHT_MID, -14, 0);
  lv_obj_set_style_bg_color(sw, C_BORDER, LV_PART_MAIN);
  lv_obj_set_style_bg_color(sw, C_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
  if (otaAuto) lv_obj_add_state(sw, LV_STATE_CHECKED);
  lv_obj_add_event_cb(sw, [](lv_event_t *e) {
    otaSetAuto(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
    if (otaAuto && otaState != OTA_READY) otaCheckReq = true;
  }, LV_EVENT_VALUE_CHANGED, nullptr);

  lv_obj_t *card = makeCard(c, 456, LV_SIZE_CONTENT);
  lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_all(card, 14, 0);
  lv_obj_set_style_pad_row(card, 10, 0);
  otaStLbl = makeLabel(card, "", F_BODY, C_MUTED);
  lv_obj_set_width(otaStLbl, 420);
  lv_label_set_long_mode(otaStLbl, LV_LABEL_LONG_WRAP);
  otaNotesLbl = makeLabel(card, "", F_CAPTION, C_MUTED);
  lv_obj_set_width(otaNotesLbl, 420);
  lv_label_set_long_mode(otaNotesLbl, LV_LABEL_LONG_WRAP);
  otaBtn = smallBtn(card, "", C_ACCENT, [](lv_event_t *) {
    if (otaState == OTA_READY) {
      confirmDialog(DL("Cài bản mới?", "Install the update?"),
                    DL("Thiết bị sẽ khởi động lại và cài trong khoảng 1 phút. Không tắt nguồn.",
                       "The device restarts and installs it in about a minute. Keep the power on."),
                    otaDoInstall);
      return;
    }
    if (!sdOk) {
      uiToast(DL("Hãy cắm thẻ nhớ microSD rồi khởi động lại", "Insert a microSD card and restart"), C_WARN);
      return;
    }
    if (wifiSuspended()) {
      uiToast(DL("Wi-Fi đang tắt vì đang bật Bản đồ", "Wi-Fi is off while the Map is on"), C_WARN);
      return;
    }
    otaCheckReq = true;
    otaPageRefresh(nullptr);
  }, nullptr, 220);
  lv_obj_set_height(otaBtn, 40);
  otaBtnLbl = lv_obj_get_child(otaBtn, 0);
  lv_obj_t *h = makeLabel(c, "", F_CAPTION, C_MUTED);
  lv_obj_set_width(h, 440);
  lv_label_set_long_mode(h, LV_LABEL_LONG_WRAP);
  lv_label_set_text(h, DL("Bản mới được tải từ ai.hocde.vn vào thẻ nhớ, rồi tự cài khi màn hình tắt hoặc không dùng (pin trên 30%). "
                          "Khi cài, thiết bị khởi động lại khoảng 1 phút.",
                          "New versions are downloaded from ai.hocde.vn to the microSD card and installed when the screen is off or "
                          "idle (battery above 30%). Installing restarts the device for about a minute."));
  otaPageRefresh(nullptr);
  otaTimer = lv_timer_create(otaPageRefresh, 500, nullptr);
  pageShow(s);
}

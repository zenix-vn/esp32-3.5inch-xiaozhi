// Zin100 updater. Runs from the "updater" partition (ota_1) when the main firmware has downloaded a new image to the
// microSD card and asked for it (ota.h in ../firmware). It:
//   1. reads /update/zin100.json ({"build":N,"size":S,"sha256":"<hex>"}) and checks /update/zin100.bin against it,
//   2. writes the image into app0 (ota_0), reads it back from flash and checks the SHA-256 again,
//   3. writes /update/result.txt ("ok <build>" or "fail <reason>") and boots app0.
// The boot partition stays "updater" until app0 holds a checked image, so a power cut while writing simply runs this
// again at the next power-up. If app0 is intact and there is nothing (valid) to install, it boots app0 straight away.
#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>

static TFT_eSPI tft;
static SPIClass sdSPI(VSPI);
static const char *F_BIN = "/update/zin100.bin", *F_MAN = "/update/zin100.json", *F_RES = "/update/result.txt";
static uint8_t buf[4096];

// ---------- screen (ASCII fonts only: no Vietnamese marks here) ----------
static void screen(const char *title, const char *line, uint16_t col) {
  tft.fillScreen(0x0841);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(col, 0x0841);
  tft.drawString(title, 240, 110, 4);
  tft.setTextColor(0xBDF7, 0x0841);
  tft.drawString(line, 240, 150, 2);
}
static void bar(int pct, const char *what) {
  static int last = -1;
  if (pct == last) return;
  last = pct;
  tft.drawRoundRect(60, 190, 360, 22, 6, 0x6B4D);
  tft.fillRoundRect(63, 193, 354 * pct / 100, 16, 4, 0x2D7F);
  char b[48];
  snprintf(b, sizeof(b), "  %s %d%%  ", what, pct);
  tft.setTextColor(0xFFFF, 0x0841);
  tft.drawString(b, 240, 232, 2);
}

// ---------- helpers ----------
static void result(const char *text) {
  File f = SD.open(F_RES, FILE_WRITE);
  if (f) {
    f.print(text);
    f.close();
  }
  Serial.printf("UPDATER %s\n", text);
}
static const esp_partition_t *app0() { return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr); }

// Boot app0 if it holds a valid image (esp_ota_set_boot_partition checks it). Returns only if it does not.
static void bootApp0() {
  if (esp_ota_set_boot_partition(app0()) == ESP_OK) {
    delay(1500);
    esp_restart();
  }
}
static void stuck(const char *why) {  // nothing to boot: stay here, the user flashes again by cable
  screen("Update failed", why, 0xF9E7);
  tft.setTextColor(0xBDF7, 0x0841);
  tft.drawString("Flash the firmware again by USB cable: ai.hocde.vn", 240, 270, 2);
  for (;;) delay(1000);
}

static bool hexEq(const uint8_t *h, const char *hex) {
  static const char *d = "0123456789abcdef";
  for (int i = 0; i < 32; i++)
    if (tolower(hex[i * 2]) != d[h[i] >> 4] || tolower(hex[i * 2 + 1]) != d[h[i] & 15]) return false;
  return true;
}
static long jsonNum(const String &j, const char *key) {
  int k = j.indexOf(String("\"") + key + "\"");
  if (k < 0) return -1;
  k = j.indexOf(':', k);
  return k < 0 ? -1 : j.substring(k + 1).toInt();
}
static String jsonStr(const String &j, const char *key) {
  int k = j.indexOf(String("\"") + key + "\"");
  if (k < 0) return "";
  k = j.indexOf('"', j.indexOf(':', k));
  int e = j.indexOf('"', k + 1);
  return k < 0 || e < 0 ? "" : j.substring(k + 1, e);
}

// SHA-256 of the file (pct 0..100 on the bar)
static bool fileSha(size_t size, uint8_t out[32]) {
  File f = SD.open(F_BIN, FILE_READ);
  if (!f || f.size() != size) return false;
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts_ret(&c, 0);
  size_t done = 0;
  while (done < size) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    mbedtls_sha256_update_ret(&c, buf, n);
    done += n;
    bar(done * 100 / size, "Checking");
  }
  f.close();
  mbedtls_sha256_finish_ret(&c, out);
  mbedtls_sha256_free(&c);
  return done == size;
}

// Write the file into app0, then hash app0 back. Returns an error text, or nullptr when it is in place and checked.
static const char *install(size_t size, const char *sha) {
  const esp_partition_t *p = app0();
  if (!p || size > p->size) return "image too big";
  File f = SD.open(F_BIN, FILE_READ);
  if (!f) return "cannot open file";
  esp_ota_handle_t h;
  if (esp_ota_begin(p, size, &h) != ESP_OK) return "erase failed";
  size_t done = 0;
  while (done < size) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    if (esp_ota_write(h, buf, n) != ESP_OK) {
      f.close();
      esp_ota_abort(h);
      return "flash write failed";
    }
    done += n;
    bar(done * 100 / size, "Installing");
  }
  f.close();
  if (done != size) {
    esp_ota_abort(h);
    return "card read failed";
  }
  if (esp_ota_end(h) != ESP_OK) return "image invalid";
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts_ret(&c, 0);
  for (size_t o = 0; o < size; o += sizeof(buf)) {
    size_t n = size - o < sizeof(buf) ? size - o : sizeof(buf);
    if (esp_partition_read(p, o, buf, n) != ESP_OK) return "flash read failed";
    mbedtls_sha256_update_ret(&c, buf, n);
    bar((o + n) * 100 / size, "Verifying");
  }
  uint8_t d[32];
  mbedtls_sha256_finish_ret(&c, d);
  mbedtls_sha256_free(&c);
  return hexEq(d, sha) ? nullptr : "verify failed";
}

void setup() {
  Serial.begin(115200);
  Serial.println("\nUPDATER start");
  tft.init();
  tft.setRotation(1);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);
  screen("Zin100 update", "Please keep the power on", 0xFFFF);

  sdSPI.begin(18, 19, 23, 5);
  if (!SD.begin(5, sdSPI, 10000000, "/sd", 2)) {
    bootApp0();
    stuck("No microSD card");
  }
  File m = SD.open(F_MAN, FILE_READ);
  String man = m ? m.readString() : String();
  if (m) m.close();
  long build = jsonNum(man, "build"), size = jsonNum(man, "size");
  String sha = jsonStr(man, "sha256");
  if (build <= 0 || size <= 0 || sha.length() != 64 || !SD.exists(F_BIN)) {
    result("fail no update on the card");
    bootApp0();
    stuck("No update file on the card");
  }
  char line[48];
  snprintf(line, sizeof(line), "Build %ld  -  %ld KB", build, size / 1024);
  screen("Zin100 update", line, 0xFFFF);

  uint8_t d[32];
  File f = SD.open(F_BIN, FILE_READ);
  int first = f ? f.read() : -1;
  if (f) f.close();
  if (first != 0xE9 || !fileSha(size, d) || !hexEq(d, sha.c_str())) {
    SD.remove(F_BIN);
    SD.remove(F_MAN);
    result("fail file damaged");
    screen("Update skipped", "The downloaded file was damaged", 0xFD20);
    bootApp0();
    stuck("The downloaded file was damaged");
  }

  const char *err = nullptr;
  for (int tryNo = 0; tryNo < 3; tryNo++) {
    err = install(size, sha.c_str());
    if (!err) break;
    Serial.printf("UPDATER try %d: %s\n", tryNo + 1, err);
  }
  if (err) {
    char b[64];
    snprintf(b, sizeof(b), "fail %s", err);
    result(b);
    stuck(err);  // app0 was erased: the boot partition stays here, the next power-up tries again
  }
  SD.remove(F_BIN);
  SD.remove(F_MAN);
  snprintf(line, sizeof(line), "ok %ld", build);
  result(line);
  screen("Update done", "Starting the new firmware...", 0x47E8);
  bootApp0();
  stuck("New image does not boot");
}

void loop() {}

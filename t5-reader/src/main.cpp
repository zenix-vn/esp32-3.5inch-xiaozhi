// T5 Reader - minimal .txt e-reader for LilyGo T5 E-Paper Basic (ESP32-S3, 960x540 parallel EPD).
//
// Keys (XL9555 P00..P04):
//   KEY1 up / previous page     KEY2 down / next page     KEY3 open / select / next page
//   KEY4 back to file list      KEY5 force clean full refresh (list: rescan SD)
//
// Design rules (a previous firmware hung on boot with an SD card inserted):
//  - SD is mounted with bounded retries and never blocks boot; the UI works without a card.
//  - Directory scans are capped (kMaxFiles) and yield; no unbounded loops.
//  - Files are never loaded whole: pages are streamed from byte offsets.
#include <Arduino.h>
#include <Preferences.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>
#include <vector>

#include <M5GFX.h>
#include <IoExpanderXL9555.hpp>
#include <lgfx/v1/platforms/esp32/Bus_EPD.h>
#include <lgfx/v1/platforms/esp32/Panel_EPD.hpp>

namespace board {
constexpr int kI2cSda = 3, kI2cScl = 2, kExtIrq = 1;
constexpr int kEpdDb[8] = {6, 14, 7, 12, 9, 11, 8, 10};
constexpr int kEpdXstl = 13, kEpdSpv = 17, kEpdCkv = 18, kEpdPwr = 45, kBstEn = 46;
constexpr int kEpdXle = 15, kEpdXcl = 16;
constexpr int kSdMosi = 38, kSdSck = 39, kSdMiso = 40, kSdCs = 47;
constexpr int kPanelW = 960, kPanelH = 540;
}  // namespace board

class Display : public lgfx::LGFX_Device {
 public:
  Display() {
    auto b = _bus.config();
    b.bus_speed = 16000000;
    for (int i = 0; i < 8; ++i) b.pin_data[i] = board::kEpdDb[i];
    b.pin_pwr = board::kBstEn;
    b.pin_spv = board::kEpdSpv;
    b.pin_ckv = board::kEpdCkv;
    b.pin_sph = board::kEpdXstl;
    b.pin_oe = board::kEpdPwr;
    b.pin_le = board::kEpdXle;
    b.pin_cl = board::kEpdXcl;
    b.bus_width = 8;
    _bus.config(b);
    _panel.setBus(&_bus);
    auto d = _panel.config_detail();
    d.line_padding = 8;
    _panel.config_detail(d);
    auto p = _panel.config();
    p.memory_width = p.panel_width = board::kPanelW;
    p.memory_height = p.panel_height = board::kPanelH;
    p.offset_rotation = 3;
    p.offset_x = p.offset_y = 0;
    p.bus_shared = false;
    _panel.config(p);
    setPanel(&_panel);
  }

 private:
  lgfx::Bus_EPD _bus;
  lgfx::Panel_EPD _panel;
};

namespace {
constexpr uint8_t kCardDetectBit = 5;
constexpr uint16_t kButtonMask = 0x001F;
constexpr uint16_t kCardMask = 1U << kCardDetectBit;
constexpr uint16_t kUsedMask = kButtonMask | kCardMask;
constexpr size_t kMaxFiles = 200;
constexpr int kHeaderH = 44, kFooterH = 34, kMargin = 20, kRowH = 44;
constexpr int kFullRefreshEvery = 12;

enum Key { K_UP = 0, K_DOWN = 1, K_OK = 2, K_BACK = 3, K_CLEAN = 4, K_NONE = 255 };
enum Screen { S_LIST, S_READ };

Display gfx;
IoExpanderXL9555 io;
Preferences prefs;

bool ioReady = false, sdReady = false;
uint16_t lastPort = 0xFFFF;
Screen screen = S_LIST;
int fastRefreshes = 0;

// ---- file list ----
std::vector<String> files;
int selected = 0, listTop = 0;

// ---- reader ----
String bookPath;
File book;
std::vector<uint32_t> pageStarts;  // byte offset of the start of every visited page
uint32_t nextOffset = 0;
bool atEnd = false;

uint32_t hashPath(const String& s) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < s.length(); ++i) h = (h ^ (uint8_t)s[i]) * 16777619u;
  return h;
}

String posKey() { return String(hashPath(bookPath), HEX); }

void refresh(bool clean) {
  if (clean || fastRefreshes >= kFullRefreshEvery) {
    gfx.setEpdMode(lgfx::epd_quality);
    fastRefreshes = 0;
  } else {
    gfx.setEpdMode(lgfx::epd_text);
    ++fastRefreshes;
  }
  gfx.display(0, 0, gfx.width(), gfx.height());
  gfx.waitDisplay();
}

void header(const char* title) {
  gfx.fillRect(0, 0, gfx.width(), kHeaderH, TFT_BLACK);
  gfx.setTextColor(TFT_WHITE, TFT_BLACK);
  gfx.setFont(&fonts::DejaVu18);
  gfx.setCursor(kMargin, 10);
  gfx.print(title);
}

void footer(const String& left, const String& right) {
  int y = gfx.height() - kFooterH;
  gfx.drawFastHLine(0, y, gfx.width(), TFT_BLACK);
  gfx.setTextColor(TFT_BLACK, TFT_WHITE);
  gfx.setFont(&fonts::DejaVu12);
  gfx.setCursor(kMargin, y + 10);
  gfx.print(left);
  gfx.setCursor(gfx.width() - kMargin - gfx.textWidth(right), y + 10);
  gfx.print(right);
}

void message(const char* title, const char* l1, const char* l2 = "") {
  gfx.fillScreen(TFT_WHITE);
  header(title);
  gfx.setTextColor(TFT_BLACK, TFT_WHITE);
  gfx.setFont(&fonts::DejaVu18);
  gfx.setCursor(kMargin, 120);
  gfx.print(l1);
  gfx.setCursor(kMargin, 160);
  gfx.print(l2);
  refresh(true);
}

// ---------------- SD ----------------
bool mountSd() {
  pinMode(board::kSdCs, OUTPUT);
  digitalWrite(board::kSdCs, HIGH);
  SPI.begin(board::kSdSck, board::kSdMiso, board::kSdMosi, board::kSdCs);
  const uint32_t speeds[] = {16000000, 8000000, 4000000};
  for (uint32_t hz : speeds) {
    SD.end();
    delay(20);
    if (SD.begin(board::kSdCs, SPI, hz) && SD.cardType() != CARD_NONE) {
      Serial.printf("SD ok @%lu Hz, %llu MB\n", (unsigned long)hz, SD.cardSize() / (1024ULL * 1024ULL));
      return true;
    }
  }
  SD.end();
  return false;
}

bool isBook(const String& name) {
  String n = name;
  n.toLowerCase();
  return n.endsWith(".txt") && !name.startsWith(".") && !name.startsWith("_");
}

void scanFiles() {
  files.clear();
  selected = listTop = 0;
  if (!sdReady) return;
  const char* dirs[] = {"/", "/books"};
  for (const char* d : dirs) {
    File dir = SD.open(d);
    if (!dir || !dir.isDirectory()) continue;
    for (File e = dir.openNextFile(); e && files.size() < kMaxFiles; e = dir.openNextFile()) {
      if (!e.isDirectory() && isBook(e.name())) {
        String p = e.path();
        files.push_back(p.startsWith("/") ? p : "/" + p);
      }
      e.close();
      yield();
    }
    dir.close();
  }
}

// ---------------- list screen ----------------
int rowsPerScreen() { return (gfx.height() - kHeaderH - kFooterH) / kRowH; }

void drawList() {
  gfx.fillScreen(TFT_WHITE);
  header("T5 Reader - Books");
  gfx.setFont(&fonts::DejaVu18);
  gfx.setTextColor(TFT_BLACK, TFT_WHITE);
  if (!sdReady) {
    gfx.setCursor(kMargin, 100);
    gfx.print("No SD card (or mount failed).");
    gfx.setCursor(kMargin, 140);
    gfx.print("Insert a FAT32 card, then press KEY5.");
  } else if (files.empty()) {
    gfx.setCursor(kMargin, 100);
    gfx.print("No .txt files in / or /books.");
  } else {
    const int rows = rowsPerScreen();
    for (int r = 0; r < rows && listTop + r < (int)files.size(); ++r) {
      int idx = listTop + r;
      int y = kHeaderH + 4 + r * kRowH;
      bool sel = idx == selected;
      gfx.fillRect(0, y, gfx.width(), kRowH - 2, sel ? TFT_BLACK : TFT_WHITE);
      gfx.setTextColor(sel ? TFT_WHITE : TFT_BLACK, sel ? TFT_BLACK : TFT_WHITE);
      gfx.setCursor(kMargin, y + 10);
      String name = files[idx];
      int slash = name.lastIndexOf('/');
      if (slash >= 0) name = name.substring(slash + 1);
      while (name.length() > 3 && gfx.textWidth(name) > gfx.width() - 2 * kMargin) name.remove(name.length() - 1);
      gfx.print(name);
    }
  }
  footer("1/2 move  3 open  5 rescan", sdReady ? String(files.size()) + " files" : "no card");
}

// ---------------- reader ----------------
// Draw the page that starts at byte `start`; sets nextOffset / atEnd.
void drawPage(uint32_t start) {
  gfx.fillScreen(TFT_WHITE);
  gfx.setFont(&fonts::DejaVu18);
  gfx.setTextColor(TFT_BLACK, TFT_WHITE);
  const int lineH = gfx.fontHeight() + 6;
  const int maxW = gfx.width() - 2 * kMargin;
  const int bodyTop = 14, bodyBottom = gfx.height() - kFooterH - 6;

  book.seek(start);
  String word, line;
  int y = bodyTop;
  uint32_t pos = start, wordStart = start;
  bool full = false;
  atEnd = false;

  auto flushLine = [&]() {
    gfx.setCursor(kMargin, y);
    gfx.print(line);
    y += lineH;
    line = "";
  };
  auto roomForLine = [&]() { return y + lineH <= bodyBottom; };

  for (;;) {
    int c = book.read();
    if (c < 0) {
      atEnd = true;
      break;
    }
    ++pos;
    if (c == '\r') continue;
    bool brk = (c == ' ' || c == '\n' || c == '\t');
    if (!brk) {
      if (word.length() == 0) wordStart = pos - 1;
      word += (char)c;
      if (word.length() < 200) continue;  // else force a break on pathological runs
    }
    if (word.length()) {
      String trial = line.length() ? line + " " + word : word;
      if (line.length() && gfx.textWidth(trial) > maxW) {
        if (!roomForLine()) {  // page ends before this word
          pos = wordStart;
          full = true;
          break;
        }
        flushLine();
        trial = word;
      }
      line = trial;
      word = "";
    }
    if (c == '\n') {
      if (!roomForLine()) {
        full = true;
        break;
      }
      flushLine();
      if (!roomForLine()) {
        full = true;
        break;
      }
    }
    if ((pos & 0xFF) == 0) yield();
  }
  if (!full && roomForLine() && (line.length() || word.length())) {
    if (word.length()) line = line.length() ? line + " " + word : word;
    flushLine();
  }
  nextOffset = pos;

  uint32_t size = book.size();
  int pct = size ? (int)((uint64_t)start * 100 / size) : 0;
  String name = bookPath.substring(bookPath.lastIndexOf('/') + 1);
  footer(name, String(pct) + "%  p." + String(pageStarts.size()) + (atEnd ? "  END" : ""));
}

void savePos() {
  prefs.putUInt(posKey().c_str(), pageStarts.empty() ? 0 : pageStarts.back());
}

bool openBook(const String& path) {
  if (book) book.close();
  book = SD.open(path, FILE_READ);
  if (!book) return false;
  bookPath = path;
  pageStarts.clear();
  uint32_t off = prefs.getUInt(posKey().c_str(), 0);
  if (off >= book.size()) off = 0;
  pageStarts.push_back(off);
  drawPage(off);
  screen = S_READ;
  refresh(true);
  return true;
}

// ---------------- input ----------------
Key readKey() {
  if (!ioReady) return K_NONE;
  uint16_t port = io.digitalReadPort() & kUsedMask;
  uint16_t pressed = (lastPort & ~port) & kButtonMask;  // 1 -> 0 transitions (active low)
  lastPort = port;
  for (int i = 0; i < 5; ++i)
    if (pressed & (1U << i)) return (Key)i;
  return K_NONE;
}

void onKeyList(Key k) {
  const int rows = rowsPerScreen();
  switch (k) {
    case K_UP:
      if (selected > 0) --selected;
      if (selected < listTop) listTop = selected;
      drawList();
      refresh(false);
      break;
    case K_DOWN:
      if (selected + 1 < (int)files.size()) ++selected;
      if (selected >= listTop + rows) listTop = selected - rows + 1;
      drawList();
      refresh(false);
      break;
    case K_OK:
      if (!files.empty() && sdReady) {
        String path = files[selected];
        message("Opening...", path.c_str());
        if (!openBook(path)) {
          message("Error", "Cannot open file.");
          delay(1500);
          drawList();
          refresh(true);
        }
      }
      break;
    case K_CLEAN:
      message("Scanning...", "Mounting SD card");
      sdReady = mountSd();
      scanFiles();
      drawList();
      refresh(true);
      break;
    default:
      break;
  }
}

void onKeyRead(Key k) {
  switch (k) {
    case K_DOWN:
    case K_OK:
      if (!atEnd) {
        pageStarts.push_back(nextOffset);
        savePos();
        drawPage(nextOffset);
        refresh(false);
      }
      break;
    case K_UP:
      if (pageStarts.size() > 1) {
        pageStarts.pop_back();
        savePos();
        drawPage(pageStarts.back());
        refresh(false);
      }
      break;
    case K_CLEAN:
      drawPage(pageStarts.back());
      refresh(true);
      break;
    case K_BACK:
      savePos();
      book.close();
      screen = S_LIST;
      drawList();
      refresh(true);
      break;
    default:
      break;
  }
}
}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);
  pinMode(board::kExtIrq, INPUT_PULLUP);

  if (!gfx.init()) {
    Serial.println("EPD init failed");
    while (true) delay(1000);
  }
  gfx.setRotation(0);  // portrait 540x960
  gfx.setAutoDisplay(false);

  ioReady = io.begin(Wire, XL9555_SLAVE_ADDRESS0, board::kI2cSda, board::kI2cScl);
  if (ioReady) {
    Wire.setClock(400000);
    io.configPins(kUsedMask, INPUT);
    io.configPins(static_cast<uint16_t>(~kUsedMask), OUTPUT);
    io.digitalWritePort(static_cast<uint16_t>(~kUsedMask), static_cast<uint16_t>(~kUsedMask));
    lastPort = io.digitalReadPort() & kUsedMask;
  }
  Serial.printf("XL9555 %s\n", ioReady ? "ok" : "FAILED");

  prefs.begin("reader", false);

  message("T5 Reader", "Starting...", "Mounting SD card");
  sdReady = mountSd();
  scanFiles();
  drawList();
  refresh(true);
}

void loop() {
  Key k = readKey();
  if (k != K_NONE) {
    if (screen == S_LIST) onKeyList(k);
    else onKeyRead(k);
  }
  delay(20);
}

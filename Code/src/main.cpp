#include <Arduino.h>
#include <Wire.h>
#include <stdarg.h>
#include <algorithm>
#include <razeOLED.h>  // ваша библиотека: lib/razeOLED/ (локально) или lib_deps = ВАШ_НИК/razeOLED (из реестра)
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <time.h>
#include "proxy_ca.h"
#include "voice.h"
#include <WiFiClientSecure.h>
#include <DNSServer.h>
#include <esp_system.h>
#if __has_include(<esp_random.h>)
#include <esp_random.h>
#endif
#include <LittleFS.h>
#include <algorithm>
#include <esp_sleep.h>
#include <math.h>

// ---- Иконки ИИ 48x48 из image.h (формат Adafruit, как у image2cpp). Если имена массивов у вас другие - поправьте пять строк ниже
#if __has_include("image.h")
#include "image.h"
#define ICON_DEEPSEEK deepseek
#define ICON_GPT chat_gpt
#define ICON_GEMINI gemini
#define ICON_CLAUDE claude
#define ICON_QWEN qwen
#else
#define ICON_DEEPSEEK nullptr
#define ICON_GPT nullptr
#define ICON_GEMINI nullptr
#define ICON_CLAUDE nullptr
#define ICON_QWEN nullptr
#endif

// ---- Каталог текстовых моделей ProxyAPI (id в формате вендор/модель, как на proxyapi.ru/models).
// ПЕРВАЯ модель в списке каждого ИИ - рекомендуемая, остальные дальше по убыванию "умности".
// Строки можно свободно вставлять, удалять и переставлять (до 12 моделей на ИИ), ничего считать не нужно.
namespace cat {
constexpr int MAXM = 12;
struct M { const char *id, *name; };
struct P { const char *name; const uint8_t *icon; M m[MAXM]; };
static const P PROV[] = {
  {"DeepSeek", ICON_DEEPSEEK, {
    {"deepseek/deepseek-v4.1-flash-1017", "V4.1 Flash 1017"},
    {"deepseek/deepseek-v4-pro-0813", "V4 Pro 0813"}, {"deepseek/deepseek-v4-pro", "V4 Pro"},
    {"deepseek/deepseek-v4.1-flash", "V4.1 Flash"}, {"deepseek/deepseek-v4-flash-0731", "V4 Flash 0731"},
    {"deepseek/deepseek-v3.2", "V3.2"}}},
  {"ChatGPT", ICON_GPT, {
    {"openai/gpt-6-luna", "GPT-6 Luna"},
    {"openai/gpt-6.2-astra", "GPT-6.2 Astra"}, {"openai/gpt-6.1-terra", "GPT-6.1 Terra"},
    {"openai/gpt-5.5", "GPT-5.5"}, {"openai/gpt-6.2-sol", "GPT-6.2 Sol"},
    {"openai/gpt-5.4-mini", "GPT-5.4 mini"}, {"openai/gpt-5-mini", "GPT-5 mini"},
    {"openai/gpt-4o-mini", "GPT-4o mini"}}},
  {"Gemini", ICON_GEMINI, {
    {"google/gemini-3.5-flash-lite", "3.5 Flash-Lite"},
    {"google/gemini-4-carbon", "4 Carbon"}, {"google/gemini-4-hydrogen", "4 Hydrogen"},
    {"google/gemini-3.8-flash", "3.8 Flash"}, {"google/gemini-3.7-flash", "3.7 Flash"},
    {"google/gemini-4-neon", "4 Neon"}}},
  {"Claude", ICON_CLAUDE, {
    {"anthropic/claude-haiku-5-5", "Haiku 5.5"},
    {"anthropic/claude-fable-5-2", "Fable 5.2"}, {"anthropic/claude-opus-5-5", "Opus 5.5"},
    {"anthropic/claude-sonnet-5-5", "Sonnet 5.5"}, {"anthropic/claude-sonnet-4-6", "Sonnet 4.6"},
    {"anthropic/claude-haiku-4-5", "Haiku 4.5"}}},
  {"Qwen", ICON_QWEN, {
    {"qwen/qwen3.8-flash", "3.8 Flash"},
    {"qwen/qwen4-max", "4 Max"}, {"qwen/qwen3.8-max-prime", "3.8 Max Prime"},
    {"qwen/qwen3.8-max", "3.8 Max"}, {"qwen/qwen3.7-max", "3.7 Max"},
    {"qwen/qwen3.7-plus", "3.7 Plus"}, {"qwen/qwen3.6-plus", "3.6 Plus"}}},
};  
constexpr int NP = sizeof PROV / sizeof PROV[0];
inline int cnt(const P &p) { int n = 0; while (n < MAXM && p.m[n].id) n++; return n; }  // сколько моделей записано
inline const M &at(const P &p, int k) { return p.m[k]; }
inline const M *find(const char *id, int *prov = nullptr) {
  for (int i = 0; i < NP; i++) for (int k = 0; k < MAXM && PROV[i].m[k].id; k++)
    if (!strcmp(PROV[i].m[k].id, id)) { if (prov) *prov = i; return &PROV[i].m[k]; }
  return nullptr;
}
inline int provOf(const char *id) { int p = -1; find(id, &p); return p; }
}  // namespace cat


namespace cfg {
constexpr uint8_t PIN_SDA = 11, PIN_SCL = 13, PIN_UP = 5, PIN_DOWN = 7, PIN_OK = 6, PIN_RGB = 48;  // PIN_RGB - встроенный WS2812 на ESP32-S3 SuperMini
constexpr int PIN_MIC_SCK = 8, PIN_MIC_WS = 10, PIN_MIC_SD = 9;  // микрофон INMP441 (I2S); L/R - на GND
constexpr uint8_t PIN_BAT = 2;         // делитель аккумулятора (ADC1)
constexpr float BAT_RATIO = 2.0f;      // делитель 1:1; подстройка по мультиметру: 2.0 -> 2.03 и т.п.
constexpr int BAT_MAH = 350;           // ёмкость аккумулятора
constexpr float BAT_MIN_OK = 3.0f, BAT_MAX_OK = 4.0f;  // замеры вне диапазона (заряд, выключатель) игнорируются
constexpr uint32_t BAT_FIRST_MS = 2000, BAT_STEP_MS = 5000;  // первый замер через 2 с, дальше каждые 5 с
constexpr int MODEL_MAX = 12, MODEL_LEN = 40;          // список моделей ИИ
constexpr const char *MODELS_PATH = "/_models.txt";
constexpr int PRESET_MAX = 12, PRESET_LEN = 64;        // заготовки запросов для ИИ
constexpr const char *PRESETS_PATH = "/_presets.txt";
constexpr const char *BAT_PATH = "/_batt.txt";         // последнее показанное напряжение
constexpr int SCREEN_ROWS = 8;         // строк текста на экране
constexpr int CHARS_PER_LINE = 21;     // символов в строке
constexpr int PATH_LEN = 128;          // макс. длина пути в байтах (кириллица = 2 байта на букву)
constexpr int TITLE_LEN = 96;          // макс. длина заголовка в списке
constexpr int MAX_FILES = 256;         // файлов в одной папке (лишние не показываются)
constexpr int MAX_PAGES = 4096;        // страниц в одном файле (по 8 строк)
constexpr int MAX_MARKS = 64;          // макс. выделенных для удаления
constexpr size_t IMG_BYTES = 1024;     // 128x64 бит
constexpr uint32_t SCROLL_MS = 300;    // скорость бегущей строки
constexpr uint32_t SAVE_DELAY_MS = 800;
constexpr const char *SETTINGS_PATH = "/_cfg.txt";
constexpr const char *AI_PATH = "/_ai.txt";  // временный файл с ответом ИИ
constexpr int AI_HIST_N = 15;                // пар вопрос/ответ в памяти чата
constexpr size_t AI_HIST_BYTES = 100000;     // макс. объём истории, байт
constexpr int AI_Q_BYTES = 1000;             // макс. длина вопроса к ИИ в байтах (кириллица - 2 байта на символ, т.е. ~500 символов)
}  

using Oled = razeOLED;

// большие массивы - в PSRAM (освобождает внутреннюю ОЗУ для Wi-Fi и TLS); без PSRAM - обычная память, обнулено
template <class T> static T *bigAlloc(size_t n) {
  T *p = (T *)heap_caps_calloc(n, sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : (T *)calloc(n, sizeof(T));
}

// строка в PSRAM (без PSRAM - в обычной памяти): для истории чата ИИ
class PsStr {
 public:
  PsStr() = default;
  PsStr(PsStr &&o) noexcept : p(o.p), n(o.n) { o.p = nullptr; o.n = 0; }
  PsStr &operator=(PsStr &&o) noexcept { if (this != &o) { release(); p = o.p; n = o.n; o.p = nullptr; o.n = 0; } return *this; }
  PsStr(const PsStr &) = delete;
  PsStr &operator=(const PsStr &) = delete;
  ~PsStr() { release(); }
  PsStr &operator=(const char *s) { set(s, strlen(s)); return *this; }
  PsStr &operator=(const String &s) { set(s.c_str(), s.length()); return *this; }
  size_t length() const { return n; }
  const char *c_str() const { return p ? p : ""; }

 private:
  char *p = nullptr;
  size_t n = 0;
  void release() { if (p) free(p); p = nullptr; n = 0; }
  void set(const char *s, size_t l) {
    release();
    p = (char *)heap_caps_malloc(l + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = (char *)malloc(l + 1);
    if (!p) return;
    memcpy(p, s, l); p[l] = 0; n = l;
  }
};

// растущий буфер в PSRAM (без PSRAM - в обычной памяти): для тела запроса к ИИ
class PsBuf {
 public:
  ~PsBuf() { if (p) free(p); }
  void reserve(size_t c) { if (c > cap) grow(c); }
  PsBuf &operator+=(const char *s) { append(s, strlen(s)); return *this; }
  PsBuf &operator+=(char c) { append(&c, 1); return *this; }
  PsBuf &operator+=(const String &s) { append(s.c_str(), s.length()); return *this; }
  size_t length() const { return n; }
  const uint8_t *data() const { return (const uint8_t *)p; }

 private:
  char *p = nullptr;
  size_t n = 0, cap = 0;
  void grow(size_t need) {
    const size_t nc = max(need, max(cap * 2, (size_t)1024));
    char *q = (char *)heap_caps_realloc(p, nc, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!q && !p) q = (char *)malloc(nc);
    if (q) { p = q; cap = nc; }
  }
  void append(const char *s, size_t l) {
    if (n + l + 1 > cap) grow(n + l + 1);
    if (n + l + 1 > cap) return;
    memcpy(p + n, s, l); n += l; p[n] = 0;
  }
};

// Режимы заливки прямоугольника
enum : uint8_t { OLED_CLEAR = 0, OLED_FILL = 1, OLED_STROKE = 2 };
// Прямоугольник по двум углам (оба включительно): OLED_FILL - залить, OLED_CLEAR - стереть, OLED_STROKE - рамка
static inline void ro_rect(Oled &d, int x0, int y0, int x1, int y1, uint8_t m = OLED_FILL) {
  if (x1 < x0) { int t = x0; x0 = x1; x1 = t; }
  if (y1 < y0) { int t = y0; y0 = y1; y1 = t; }
  const int w = x1 - x0 + 1, h = y1 - y0 + 1;
  if (m == OLED_STROKE) d.drawRect(x0, y0, w, h, WHITE);
  else d.fillRect(x0, y0, w, h, m == OLED_FILL ? WHITE : BLACK);
}
// Текстовый курсор: x в пикселях, строка - номер "страницы" (по 8 px), как в прежней разметке экранов
static inline void ro_cur(Oled &d, int x, int page) { d.setCursor(x, page * 8); }

namespace str {
inline void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == '\t')) s[--n] = 0;
  size_t i = 0;
  while (s[i] == ' ' || s[i] == '\t') i++;
  if (i) memmove(s, s + i, n - i + 1);
}
inline bool safeChars(const char *s) {
  for (; *s; s++) {
    uint8_t c = (uint8_t)*s;
    if (c < 0x20 || strchr("'\"<>&\\%?#", c)) return false;
  }
  return true;
}
inline bool safePath(const char *p) {
  return p && p[0] == '/' && strcmp(p, voice::PATH) && strlen(p) < (size_t)cfg::PATH_LEN && !strstr(p, "..") && safeChars(p);
}
inline bool endsWith(const char *s, const char *suffix) {
  size_t a = strlen(s), b = strlen(suffix);
  return a >= b && !strcmp(s + a - b, suffix);
}
inline const char *baseName(const char *p) {
  const char *s = strrchr(p, '/');
  return s ? s + 1 : p;
}
inline void urlEncode(char *out, size_t cap, const char *in) {
  static const char DIGITS[] = "0123456789ABCDEF";
  size_t n = 0;
  for (; *in && n + 4 < cap; in++) {
    uint8_t c = (uint8_t)*in;
    if (isalnum(c) || strchr("/-_.", c)) out[n++] = (char)c;
    else { out[n++] = '%'; out[n++] = DIGITS[c >> 4]; out[n++] = DIGITS[c & 15]; }
  }
  out[n] = 0;
}
} 

namespace u8 {
inline bool isCont(uint8_t c) { return (c & 0xC0) == 0x80; }
inline int length(const char *s) {
  int n = 0;
  for (; *s; s++) if (!isCont((uint8_t)*s)) n++;
  return n;
}
inline const char *next(const char *p) {
  if (*p) { p++; while (isCont((uint8_t)*p)) p++; }
  return p;
}

inline void copy(char *dst, size_t cap, const char *src, int start, int count) {
  const char *p = src;
  for (int i = 0; i < start && *p; i++) p = next(p);
  size_t n = 0;
  for (int i = 0; i < count && *p; i++) {
    const char *e = next(p);
    size_t l = (size_t)(e - p);
    if (n + l + 1 > cap) break;
    memcpy(dst + n, p, l);
    n += l;
    p = e;
  }
  dst[n] = 0;
}

inline void trimPartial(char *s) {
  size_t n = strlen(s), i = n;
  while (i > 0 && isCont((uint8_t)s[i - 1])) i--;
  if (i == 0) { s[0] = 0; return; }
  uint8_t lead = (uint8_t)s[i - 1];
  size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
  if (n - (i - 1) < need) s[i - 1] = 0;
}
}  

namespace fsx {
inline bool hasSpace(long extra) {
  return (long)LittleFS.totalBytes() - (long)LittleFS.usedBytes() - extra > 512;
}
// вызывает fn(путь, файл) для каждого элемента папки (служебный файл настроек пропускается)
template <class Fn> void scanDir(const char *dir, Fn fn) {
  File root = LittleFS.open(dir);
  if (!root) return;
  char tmp[2 * cfg::PATH_LEN];
  File f = root.openNextFile();
  while (f) {
    const char *p = f.path();
    if (!p || !*p) { snprintf(tmp, sizeof tmp, "%s%s", dir, f.name()); p = tmp; }
    static const char *const HIDDEN[] = {cfg::SETTINGS_PATH, "/_cfg.tmp", "/_up.tmp", cfg::AI_PATH, cfg::BAT_PATH, cfg::MODELS_PATH, cfg::PRESETS_PATH, voice::PATH};
    bool hide = false;
    for (const char *h : HIDDEN) if (!strcmp(p, h) || !strcmp(p, h + 1)) { hide = true; break; }  // только точное совпадение пути
    if (!hide) fn(p, f);
    f = root.openNextFile();
  }
}

inline size_t readLine(File &f, char *buf, size_t cap) {
  size_t n = f.readBytesUntil('\n', buf, cap - 1);
  buf[n] = 0;
  if (n == cap - 1) {
    int c, guard = 256;
    while (guard-- > 0 && f.available() && (c = f.read()) != '\n' && c != -1) {}
  }
  return n;
}
inline bool removeDirRecursive(const char *path, int depth = 0) {
  if (depth > 8) return false;  
  char child[cfg::PATH_LEN * 2];
  bool ok = true;
  for (;;) {
    bool isDir = false, found = false;
    {
      File d = LittleFS.open(path);
      if (!d || !d.isDirectory()) return false;
      File c = d.openNextFile();
      if (c) {
        const char *p = c.path();
        if (!p || !*p) snprintf(child, sizeof child, "%s/%s", path, c.name());
        else strlcpy(child, p, sizeof child);
        isDir = c.isDirectory();
        found = true;
      }
    }
    if (!found) break;
    bool r = isDir ? removeDirRecursive(child, depth + 1) : LittleFS.remove(child);
    if (!r) { ok = false; break; }  // не удалось - выходим, чтобы не зациклиться
  }
  return LittleFS.rmdir(path) && ok;
}
}  

class Button {
 public:
  void begin(uint8_t p) {
    pin = p;
    pinMode(pin, INPUT_PULLUP);
    stable = lastRaw = digitalRead(pin) == LOW;
  }
  void update(uint32_t now) {  // антидребезг по времени, а не по числу циклов
    pressed = released = longPress = repeat = false;
    bool raw = digitalRead(pin) == LOW;
    if (raw != lastRaw) { lastRaw = raw; rawAt = now; }
    if (raw != stable && now - rawAt >= DEBOUNCE_MS) {
      stable = raw;
      if (stable) { tPress = tRepeat = now; longFired = false; pressed = true; }
      else released = true;
    }
    if (stable) {
      uint32_t held = now - tPress;
      if (!longFired && held >= LONGPRESS_MS) { longFired = true; longPress = true; }
      if (held >= REPEAT_START_MS && now - tRepeat >= REPEAT_MS) { tRepeat = now; repeat = true; }
    }
  }
  bool stable = false, pressed = false, released = false, longPress = false, repeat = false, longFired = false;

 private:
  static const uint32_t DEBOUNCE_MS = 12, LONGPRESS_MS = 600, REPEAT_START_MS = 500, REPEAT_MS = 180;
  uint8_t pin = 0;
  bool lastRaw = false;
  uint32_t rawAt = 0, tPress = 0, tRepeat = 0;
};

class Settings {
 public:
  uint8_t brightness = 200;
  bool leftHanded = false;
  bool sleepEnabled = false;
  int sleepMin = 0, sleepSec = 0;
  int webTheme = 0;
  int best = 0;  // рекорд Flappy Bird
  int tetBest = 0;  // рекорд Tetris
  int marBest = 0;  // рекорд Mario
  bool rgbBoot = false;  // подсветка включается при старте (код 1010)
  int promptCs = 100;  // суфлёр: секунд на строку, в сотых (100 = 1.00 с)
  char ssid[33];
  char pass[65];
  char lastFile[cfg::PATH_LEN];
  char staSsid[33] = "", staPass[65] = "", apiKey[128] = "", model[40] = "openai/gpt-4o-mini";  // ИИ: сеть для запросов и ключ ProxyAPI
  char sttEndpoint[128] = "", sttModel[40] = "";  // голосовой ввод: свой эндпоинт и модель (пусто - по умолчанию)
  char endpoint[128] = "";  // свой эндпоинт ИИ (пусто - ProxyAPI)
  bool aiReady() const { return staSsid[0] && (apiKey[0] || endpoint[0]); }
  bool batShow = true;  // индикатор заряда в списке файлов
  bool resume = true;   // после включения открыть тот же файл на той же странице
  bool lastOpen = false;  // на момент последнего сохранения файл был открыт в читалке
  uint32_t lastPos = 0;   // смещение начала страницы открытого файла
  bool calOn = false;   // калибровка напряжения аккумулятора включена
  float calDev[3] = {0, 0, 0}, calTrue[3] = {0, 0, 0};  // три точки: исходное показание устройства -> мультиметр (по возрастанию)

  bool setCal(const float dev[3], const float tru[3]) {  // false - значения не годятся
    int o[3] = {0, 1, 2};
    std::sort(o, o + 3, [&](int a, int b) { return dev[a] < dev[b]; });
    float d[3], t[3];
    for (int i = 0; i < 3; i++) {
      d[i] = dev[o[i]]; t[i] = tru[o[i]];
      if (!(d[i] >= 2.5f && d[i] <= 4.6f && t[i] >= 2.5f && t[i] <= 4.6f)) return false;  // заодно ловит NaN и пустые поля
    }
    for (int i = 0; i < 2; i++) {
      const float dd = d[i + 1] - d[i], sl = (t[i + 1] - t[i]) / dd;
      if (dd < 0.03f || sl < 0.5f || sl > 2.0f) return false;
    }
    memcpy(calDev, d, sizeof d); memcpy(calTrue, t, sizeof t);
    calOn = true;
    return true;
  }
  void clearCal() { calOn = false; }
  // ломаная через три точки; за крайними точками продолжается крайний отрезок
  float calibrate(float v) const {
    if (!calOn) return v;
    const int s = v < calDev[1] ? 0 : 1;
    return calTrue[s] + (v - calDev[s]) * (calTrue[s + 1] - calTrue[s]) / (calDev[s + 1] - calDev[s]);
  }
  char models[cfg::MODEL_MAX][cfg::MODEL_LEN];  // список моделей ИИ
  int nModels = 0;

  static bool modelOk(const char *m) {
    size_t n = strlen(m);
    if (!n || n >= (size_t)cfg::MODEL_LEN) return false;
    for (; *m; m++) if (!isalnum((uint8_t)*m) && !strchr("._:/-", *m)) return false;
    return true;
  }
  int modelIndex() const { for (int i = 0; i < nModels; i++) if (!strcmp(models[i], model)) return i; return -1; }
  bool addModel(const char *m) {  // true - модель есть в списке (добавлена или уже была)
    if (!modelOk(m)) return false;
    for (int i = 0; i < nModels; i++) if (!strcmp(models[i], m)) return true;
    if (nModels >= cfg::MODEL_MAX) return false;
    strlcpy(models[nModels++], m, cfg::MODEL_LEN);
    return true;
  }
  void loadModels() {
    if (!LittleFS.exists(cfg::MODELS_PATH)) return;
    File f = LittleFS.open(cfg::MODELS_PATH, "r");
    if (!f) return;
    nModels = 0;
    char t[cfg::MODEL_LEN + 8];
    while (f.available() && nModels < cfg::MODEL_MAX) { fsx::readLine(f, t, sizeof t); str::trim(t); addModel(t); }
    f.close();
  }
  char presets[cfg::PRESET_MAX][cfg::PRESET_LEN];  // заготовки запросов для ИИ
  int nPresets = 0;
  bool addPreset(const char *p) {
    const size_t n = strlen(p);
    if (!n || n >= (size_t)cfg::PRESET_LEN || nPresets >= cfg::PRESET_MAX) return false;
    for (int i = 0; i < nPresets; i++) if (!strcmp(presets[i], p)) return true;
    strlcpy(presets[nPresets++], p, cfg::PRESET_LEN);
    return true;
  }
  void loadPresets() {
    if (!LittleFS.exists(cfg::PRESETS_PATH)) return;  // файла нет - остаются заготовки по умолчанию
    File f = LittleFS.open(cfg::PRESETS_PATH, "r");
    if (!f) return;
    nPresets = 0;
    char t[cfg::PRESET_LEN + 8];
    while (f.available() && nPresets < cfg::PRESET_MAX) { fsx::readLine(f, t, sizeof t); str::trim(t); addPreset(t); }
    f.close();
  }
  void savePresets() const {
    File f = LittleFS.open(cfg::PRESETS_PATH, "w");
    if (!f) return;
    for (int i = 0; i < nPresets; i++) f.println(presets[i]);
    f.close();
  }
  void saveModels() const {
    File f = LittleFS.open(cfg::MODELS_PATH, "w");
    if (!f) return;
    for (int i = 0; i < nModels; i++) f.println(models[i]);
    f.close();
  }

  Settings() {
    strcpy(ssid, "Шпаргалка");
    strcpy(pass, "12345678");
    lastFile[0] = 0;
    addModel("openai/gpt-4o-mini"); addModel("deepseek/deepseek-v4.1-flash-1017");
    addPreset("Объясни кратко"); addPreset("Переведи на английский"); addPreset("Реши по шагам");
    addPreset("Дай пример"); addPreset("Исправь ошибки"); addPreset("Сократи");
  }
  uint32_t sleepTimeoutMs() const { return ((uint32_t)sleepMin * 60 + (uint32_t)sleepSec) * 1000UL; }

  void touch(uint32_t now) { dirty = true; changedAt = now; }       // отложенное сохранение
  void tick(uint32_t now) {
    if (dirty && now - changedAt > cfg::SAVE_DELAY_MS) { save(); dirty = false; }
  }

  void load() {
    loadModels();
    loadPresets();
    if (!LittleFS.exists(cfg::SETTINGS_PATH) && LittleFS.exists("/_cfg.tmp")) LittleFS.rename("/_cfg.tmp", cfg::SETTINGS_PATH);  // питание пропало между удалением и переименованием
    if (!LittleFS.exists(cfg::SETTINGS_PATH)) return;
    File f = LittleFS.open(cfg::SETTINGS_PATH, "r");
    if (!f) return;
    static char l[26][cfg::PATH_LEN];  // static: не занимать ~3 КБ стека
    int got = 0;
    while (got < 26 && f.available()) {
      fsx::readLine(f, l[got], cfg::PATH_LEN);
      str::trim(l[got]);
      got++;
    }
    f.close();
    if (got > 0 && l[0][0]) { int v = atoi(l[0]); if (v >= 5 && v <= 255) brightness = (uint8_t)v; }
    if (got > 1) strlcpy(lastFile, l[1], sizeof lastFile);
    if (got > 2 && l[2][0]) leftHanded = atoi(l[2]) == 1;
    if (got > 3 && l[3][0]) strlcpy(ssid, l[3], sizeof ssid);
    if (got > 4) strlcpy(pass, l[4], sizeof pass);
    if (got > 5 && l[5][0]) sleepMin = constrain(atoi(l[5]), 0, 60);
    if (got > 6 && l[6][0]) sleepSec = constrain(atoi(l[6]), 0, 59);
    if (got > 7 && l[7][0]) sleepEnabled = atoi(l[7]) == 1;
    if (got > 8 && l[8][0]) webTheme = constrain(atoi(l[8]), 0, 8);
    if (got > 9 && l[9][0]) best = constrain(atoi(l[9]), 0, 99999);
    if (got > 10 && l[10][0]) promptCs = constrain(atoi(l[10]), 5, 6000);
    if (got > 11 && l[11][0]) tetBest = constrain(atoi(l[11]), 0, 999999);
    if (got > 12 && l[12][0]) marBest = constrain(atoi(l[12]), 0, 999999);
    if (got > 13 && l[13][0]) rgbBoot = atoi(l[13]) == 1;
    if (got > 14) strlcpy(staSsid, l[14], sizeof staSsid);
    if (got > 15) strlcpy(staPass, l[15], sizeof staPass);
    if (got > 16) strlcpy(apiKey, l[16], sizeof apiKey);
    if (got > 17 && l[17][0]) strlcpy(model, l[17], sizeof model);
    if (got > 18 && l[18][0]) batShow = atoi(l[18]) == 1;
    if (got > 19) { float d[3], t[3]; if (sscanf(l[19], "%f %f %f %f %f %f", &d[0], &d[1], &d[2], &t[0], &t[1], &t[2]) == 6) setCal(d, t); }
    if (got > 20 && l[20][0]) resume = atoi(l[20]) == 1;
    if (got > 21 && l[21][0]) lastOpen = atoi(l[21]) == 1;
    if (got > 22 && l[22][0]) lastPos = (uint32_t)strtoul(l[22], nullptr, 10);
    if (got > 23) strlcpy(endpoint, l[23], sizeof endpoint);
    if (got > 24) strlcpy(sttEndpoint, l[24], sizeof sttEndpoint);
    if (got > 25) strlcpy(sttModel, l[25], sizeof sttModel);
    if (!cat::find(model)) addModel(model);  // своя модель - в личный список (модели каталога туда не попадают)
  }
  void save() const {
    File f = LittleFS.open("/_cfg.tmp", "w");  // пишем во временный файл: обрыв питания не испортит настройки
    if (!f) return;
    f.println((int)brightness);
    f.println(lastFile);
    f.println(leftHanded ? 1 : 0);
    f.println(ssid);
    f.println(pass);
    f.println(sleepMin);
    f.println(sleepSec);
    f.println(sleepEnabled ? 1 : 0);
    f.println(webTheme);
    f.println(best);
    f.println(promptCs);
    f.println(tetBest);
    f.println(marBest);
    f.println(rgbBoot ? 1 : 0);
    f.println(staSsid);
    f.println(staPass);
    f.println(apiKey);
    f.println(model);
    f.println(batShow ? 1 : 0);
    if (calOn) f.printf("%.3f %.3f %.3f %.3f %.3f %.3f\n", calDev[0], calDev[1], calDev[2], calTrue[0], calTrue[1], calTrue[2]);
    else f.println("-");
    f.println(resume ? 1 : 0);
    f.println(lastOpen ? 1 : 0);
    f.println((unsigned long)lastPos);
    f.println(endpoint);
    f.println(sttEndpoint);
    f.println(sttModel);
    const bool wrote = f.getWriteError() == 0;
    f.close();
    if (wrote) { LittleFS.remove(cfg::SETTINGS_PATH); LittleFS.rename("/_cfg.tmp", cfg::SETTINGS_PATH); }
    else LittleFS.remove("/_cfg.tmp");
    saveModels();
    savePresets();
  }

 private:
  bool dirty = false;
  uint32_t changedAt = 0;
};

class Calculator {
 public:
  Calculator() { reset(); }
  void reset() { disp[0] = 0; result[0] = 0; sel = 0; }
  void moveSel(int dir) {
    int row = sel / COLS, col = sel % COLS;
    int v = col * ROWS + row + dir;
    if (v < 0) v = ROWS * COLS - 1;
    if (v >= ROWS * COLS) v = 0;
    sel = (v % ROWS) * COLS + v / ROWS;
  }
  const char *text() const { return disp; }
  const char *selectedKey() const { return KEYS[sel / COLS][sel % COLS]; }
  void pressSelected() { press(KEYS[sel / COLS][sel % COLS]); }

  void press(const char *key) {
    if (!strcmp(key, "DEL")) {
      size_t n = strlen(disp);
      if (n >= 4 && !strcmp(disp + n - 4, "sqrt")) disp[n - 4] = 0;
      else if (n) disp[n - 1] = 0;
      result[0] = 0;
    } else if (!strcmp(key, "C")) {
      disp[0] = 0; result[0] = 0;
    } else if (!strcmp(key, "=")) {
      if (!disp[0]) return;
      Parser p(disp);
      double r = p.expr();
      p.skip();
      if (p.error || *p.s) strlcpy(result, "Ошибка", sizeof result);
      else format(r, result, sizeof result);
    } else {
      if (strlen(disp) < 20) strlcat(disp, key, sizeof disp);
      result[0] = 0;
    }
  }

  // вычисление строки без UI (удобно для проверки)
  static bool eval(const char *text, double &out) {
    Parser p(text);
    out = p.expr();
    p.skip();
    return !p.error && !*p.s;
  }

  void draw(Oled &oled) const {
    // Только оформление. Масштаб 1, весь текст на границах страниц (8 px) - так текст рисуется чисто.
    // Дисплей: рамка, ввод или результат слева направо
    char line[32];
    if (result[0]) snprintf(line, sizeof line, "=%s", result);
    else strlcpy(line, disp, sizeof line);
    int len = u8::length(line);
    if (len > 19) { char t[32]; u8::copy(t, sizeof t, line, len - 19, 19); strlcpy(line, t, sizeof line); len = 19; }
    // Скруглённая рамка из сплошных линий (углы - короткие диагонали, без отдельных точек)
    oled.drawLine(2, 1, 125, 1);   oled.drawLine(2, 21, 125, 21);
    oled.drawLine(0, 3, 0, 19);    oled.drawLine(127, 3, 127, 19);
    oled.drawLine(0, 3, 2, 1);     oled.drawLine(125, 1, 127, 3);
    oled.drawLine(0, 19, 2, 21);   oled.drawLine(125, 21, 127, 19);
    ro_cur(oled, 5, 1);
    oled.print(line);
    if (!result[0]) oled.drawLine(5 + len * 6, 8, 5 + len * 6, 14);  // курсор ввода

    const int BTN_W = 32, CHAR_W = 6, CHAR_H = 8, BTN_CHARS = 5, FIRST_ROW = 3;

    for (int row = 0; row < ROWS; row++) {
      for (int col = 0; col < COLS; col++) {
        const char *label = KEYS[row][col];
        int len2 = (int)strlen(label);
        if (len2 > BTN_CHARS) len2 = BTN_CHARS;
        // Печатаем только саму надпись, без пробелов-отступов: инвертированные пробелы
        // закрашивали углы плашки и скругление не было видно.
        int colX = col * BTN_W, textX = colX + (BTN_W - len2 * CHAR_W) / 2;
        int lineY = FIRST_ROW + row, btnY = lineY * CHAR_H;
        bool isSel = (row * COLS + col) == sel;
        if (isSel) {
          // плашка: по одному срезанному пикселю в каждом углу (сплошные прямоугольники, без отдельных точек)
          ro_rect(oled, colX + 2, btnY - 1, colX + BTN_W - 3, btnY + 7, OLED_FILL);
          ro_rect(oled, colX + 1, btnY,     colX + BTN_W - 2, btnY + 6, OLED_FILL);
          oled.setTextColor(BLACK, WHITE);
        }
        ro_cur(oled, textX, lineY);
        oled.print(label);
        if (isSel) oled.setTextColor(WHITE);
      }
    }
  }

 private:
  enum { COLS = 4, ROWS = 5 };
  static const char *const KEYS[ROWS][COLS];
  char disp[24];
  char result[24];
  int sel;
  struct Parser {
    const char *s;
    bool error;
    explicit Parser(const char *str) : s(str), error(false) {}
    void skip() { while (*s == ' ') s++; }
    double expr() {
      double v = term();
      skip();
      while (*s == '+' || *s == '-') {
        char op = *s++;
        double r = term();
        v = (op == '+') ? v + r : v - r;
        skip();
      }
      return v;
    }
    double term() {
      double v = unary();
      skip();
      while (*s == '*' || *s == '/') {
        char op = *s++;
        double r = unary();
        if (op == '*') v *= r;
        else if (r == 0) { error = true; v = 0; }
        else v /= r;
        skip();
      }
      return v;
    }
    double unary() {
      skip();
      if (*s == '-') { s++; return -unary(); }
      if (*s == '+') { s++; return unary(); }
      return power();
    }
    double power() {
      double b = primary();
      skip();
      if (*s == '^') { s++; return pow(b, unary()); }
      return b;
    }
    double primary() {
      skip();
      if (!strncmp(s, "sqrt", 4)) { s += 4; return sqrt(unary()); }
      char *end;
      double v = strtod(s, &end);
      if (end == s) { error = true; return 0; }
      s = end;
      return v;
    }
  };

  static void format(double v, char *out, size_t cap) {
    if (isnan(v) || isinf(v)) { strlcpy(out, "Ошибка", cap); return; }
    const int MAX_LEN = cfg::CHARS_PER_LINE - 1;
    char buf[48];
    snprintf(buf, sizeof buf, "%.14g", v);
    char *dot = strchr(buf, '.');
    if ((int)strlen(buf) > MAX_LEN && dot && !strchr(buf, 'e')) {
      int keep = MAX_LEN - (int)(dot - buf) - 1;
      if (keep < 0) keep = 0;
      snprintf(buf, sizeof buf, "%.*f", keep, v);
      if (strchr(buf, '.')) {
        size_t n = strlen(buf);
        while (n && buf[n - 1] == '0') buf[--n] = 0;
        if (n && buf[n - 1] == '.') buf[--n] = 0;
      }
    }
    strlcpy(out, buf, cap);
  }
};
const char *const Calculator::KEYS[Calculator::ROWS][Calculator::COLS] = {
  {"C", "^", "sqrt", "DEL"},
  {"7", "8", "9", "/"},
  {"4", "5", "6", "*"},
  {"1", "2", "3", "-"},
  {"0", ".", "=", "+"}
};

// ---- Формулы в тексте: LaTeX между $...$ (дроби, корни, степени, \\sum, \\int, \\log ...) рисует движок формул библиотеки.
// Работает и для ответов ИИ, и для файлов-шпаргалок.
namespace rich {

// ИИ иногда пишет LaTeX без знаков $: \text{CuO} + \text{H}_2\text{O} \neq ...
// Находим такие места (начинаются с \команды и тянутся по "формульным" словам) и сами берём их в $...$
static bool op(char c) { return c == '+' || c == '-' || c == '*' || c == '/' || c == '=' || c == '<' || c == '>'; }
static bool mathy(const String &s, size_t a, size_t b) {  // слово [a,b) похоже на часть формулы
  bool allOp = true;
  for (size_t i = a; i < b; i++) {
    const char c = s[i];
    if (c == '\\' || c == '^' || c == '_' || c == '{' || c == '}' || c == '=' || c == '<' || c == '>' || c == '+') return true;
    if (!op(c)) allOp = false;
  }
  return allOp;
}
static void wrap(String &s) {
  String out;
  const size_t n = s.length();
  bool in = false;
  for (size_t i = 0; i < n;) {
    const char c = s[i];
    if (c == '$') { in = !in; out += c; i++; continue; }
    if (c == '\n') { in = false; out += c; i++; continue; }
    if (in || c != '\\' || i + 1 >= n || !isalpha((uint8_t)s[i + 1])) { out += c; i++; continue; }
    size_t ts = i;  // начало слова, в котором стоит команда (например x=\frac...)
    while (ts > 0 && s[ts - 1] != ' ' && s[ts - 1] != '\n' && s[ts - 1] != '$') ts--;
    if (ts < i) out.remove(out.length() - (i - ts));
    size_t j = ts, good = ts;
    for (;;) {
      size_t k = j;
      while (k < n && s[k] != ' ' && s[k] != '\n' && s[k] != '$') k++;
      bool allOp = true;
      for (size_t t = j; t < k; t++) if (!op(s[t])) { allOp = false; break; }
      if (!allOp || j == ts) good = k;   // слово из одних знаков в конце формулы не берём
      if (k >= n || s[k] != ' ') break;
      size_t m = k;
      while (m < n && s[m] == ' ') m++;
      size_t e = m;
      while (e < n && s[e] != ' ' && s[e] != '\n' && s[e] != '$') e++;
      if (e == m || !mathy(s, m, e)) break;
      j = m;
    }
    size_t e = good;
    while (e > ts + 1 && strchr(",.;:!?", s[e - 1])) e--;   // знак препинания после формулы остаётся текстом
    out += '$'; out += s.substring(ts, e); out += '$';
    i = e;
  }
  s = out;
}


static void prep(String &s) {  // убрать то, чего нет в шрифте, и привести формулы к виду $...$
  static const char *const R[][2] = {
    {"\xC2\xA0", " "}, {"\xC2\xAB", "\""}, {"\xC2\xBB", "\""}, {"\xC2\xAD", ""},
    {"\xE2\x80\x93", "-"}, {"\xE2\x80\x94", "-"}, {"\xE2\x80\x95", "-"},
    {"\xE2\x80\x98", "'"}, {"\xE2\x80\x99", "'"}, {"\xE2\x80\x9A", "'"},
    {"\xE2\x80\x9C", "\""}, {"\xE2\x80\x9D", "\""}, {"\xE2\x80\x9E", "\""},
    {"\xE2\x80\xA6", "..."}, {"\xE2\x80\xA2", "*"},
    {"\xE2\x80\x8B", ""}, {"\xE2\x80\x8C", ""}, {"\xE2\x80\x8D", ""}, {"\xEF\xBB\xBF", ""},
    {"$$", "$"}, {"\\(", "$"}, {"\\)", "$"}, {"\\[", "$"}, {"\\]", "$"}};
  for (const auto &r : R) s.replace(r[0], r[1]);
  String t;                                   // чистка: перевод строки оставляем, управляющие убираем, табы в пробелы
  t.reserve(s.length());
  for (size_t i = 0; i < s.length();) {
    const uint8_t c = (uint8_t)s[i];
    if (c == '\t') { t += ' '; i++; }
    else if (c < 0x20 && c != '\n') i++;
    else if (c >= 0xF0) i += 4;               // эмодзи и прочие 4-байтные символы - в шрифте их нет
    else { t += (char)c; i++; }
  }
  s = t;
  wrap(s);
}

}  // namespace rich

class LineReader {
 public:
  void begin(File &file, uint32_t offset) {
    f = &file;
    f->seek(offset);
    pos = offset;
    bl = bi = 0;
    have = false;
  }
  uint32_t position() const { return pos; }
  void skipLine() { int c; while ((c = readByte()) != -1 && c != '\n') {} }
  bool nextLine(char *line, size_t cap, uint32_t *startOff) {
    line[0] = 0;
    int lc = 0;
    size_t lb = 0;
    bool got = false, started = false;
    for (;;) {
      if (!have) {
        if (!readWord()) return got;
        have = true;
      }
      if (!started) { if (startOff) *startOff = wstart; started = true; }
      if (wchars == 0) { have = false; if (wbreak) return true; continue; }  // пустая строка в тексте / слово целиком выброшено
      int extra = (lc > 0 ? 1 : 0) + wchars;
      if (lc + extra > cfg::CHARS_PER_LINE) return true;  // слово переносится на следующую строку
      if (lc > 0 && lb + 1 < cap) line[lb++] = ' ';
      if (lb + (size_t)wbytes < cap) { memcpy(line + lb, word, (size_t)wbytes); lb += (size_t)wbytes; }
      line[lb] = 0;
      lc += extra;
      got = true;
      have = false;
      if (wbreak) return true;
    }
  }

 private:
  File *f = nullptr;
  uint32_t pos = 0, wstart = 0;
  uint8_t buf[64];
  int bl = 0, bi = 0;
  char word[cfg::CHARS_PER_LINE * 4 + 1];
  int wbytes = 0, wchars = 0;
  bool wbreak = false, have = false;

  int readByte() {
    if (bi >= bl) {
      int n = (int)f->read(buf, sizeof buf);
      if (n <= 0) { bl = bi = 0; return -1; }
      bl = n;
      bi = 0;
    }
    pos++;
    return buf[bi++];
  }
  void unread() { bi--; pos--; }

  bool readWord() {
    wbytes = wchars = 0;
    wbreak = false;
    int c;
    while ((c = readByte()) == ' ' || c == '\r') {}
    if (c == -1) return false;
    wstart = pos - 1;
    if (c == '\n') { wbreak = true; word[0] = 0; return true; }
    for (;;) {
      if (c == ' ' || c == '\r') break;
      if (c == '\n') { wbreak = true; break; }
      bool lead = !u8::isCont((uint8_t)c);
      if (lead && wchars >= cfg::CHARS_PER_LINE) { unread(); break; }  
      if (wbytes < (int)sizeof word - 1) word[wbytes++] = (char)c;
      if (lead) wchars++;
      c = readByte();
      if (c == -1) break;
    }
    word[wbytes] = 0;
    normalize();
    return true;
  }

  // Убирает из слова всё, чего нет в шрифте OLED (даёт '?'): битый UTF-8, управляющие,
  // невидимые и типографские символы заменяются на ASCII-аналоги.
  void normalize() {
    char out[sizeof word];
    int o = 0;
    for (int i = 0; i < wbytes;) {
      uint8_t c = (uint8_t)word[i];
      if (c < 0x20 || c == 0x7F) { i++; continue; }
      if (c < 0x80) { out[o++] = (char)c; i++; continue; }
      int need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0;
      bool ok = need && i + need <= wbytes;
      for (int k = 1; ok && k < need; k++) ok = u8::isCont((uint8_t)word[i + k]);
      if (!ok) { i++; continue; }  // оборванный/битый символ — выкидываем
      uint8_t b1 = (uint8_t)word[i + 1], b2 = need > 2 ? (uint8_t)word[i + 2] : 0;
      const char *rep = nullptr;
      bool known = false;
      if (c == 0xC2 && b1 == 0xA0) { rep = " "; known = true; }
      else if (c == 0xC2 && (b1 == 0xAB || b1 == 0xBB)) { rep = "\""; known = true; }
      else if (c == 0xC2 && b1 == 0xAD) { rep = ""; known = true; }
      else if (c == 0xE2 && b1 == 0x80) {
        known = true;
        if (b2 >= 0x80 && b2 <= 0x8F) rep = "";            // zero-width и пр.
        else if (b2 >= 0x90 && b2 <= 0x95) rep = "-";
        else if (b2 == 0x98 || b2 == 0x99 || b2 == 0x9A) rep = "'";
        else if (b2 == 0x9C || b2 == 0x9D || b2 == 0x9E) rep = "\"";
        else if (b2 == 0xA6) rep = "...";
        else if (b2 == 0xA2) rep = "*";
        else known = false;
      }
      else if (c == 0xEF && b1 == 0xBB && b2 == 0xBF) { rep = ""; known = true; }  // BOM
      if (known) { for (const char *r = rep; *r && o < (int)sizeof out - 1; r++) out[o++] = *r; }
      else if (need == 2 && (c == 0xD0 || c == 0xD1) && o + 2 < (int)sizeof out) { out[o++] = (char)c; out[o++] = (char)b1; }
      else if (need >= 3) { /* прочие 3-4-байтные (эмодзи и т.п.) — не отображаются */ }
      else if (o + 2 < (int)sizeof out) { out[o++] = (char)c; out[o++] = (char)b1; }
      i += need;
    }
    memcpy(word, out, o);
    word[o] = 0;
    wbytes = o;
    wchars = u8::length(word);
  }
};

class Reader {
 public:
  bool bar = false;  // полоса прокрутки справа (для ответов ИИ)

  // Позиция в файле с формулами: off - начало строки файла у верхнего края экрана, y - сдвиг вниз внутри неё (px, всегда на границе
  // экранной строки). Страница показывает только целые строки; где начнётся следующая страница, считает draw (nOff, nY).
  struct RichPos { uint32_t off = 0; int y = 0; uint32_t nOff = 0; int nY = 0; int lineNext = 0; bool end = false, valid = false; };

  void openText(const char *path, bool md = false) {  // md: всегда режим с форматированием (ответы ИИ); иначе - если в файле есть формулы или markdown
    strlcpy(file, path, sizeof file);
    bar = false;
    isImage = false;
    richOn = false;
    mdOn = true;  // markdown работает во всех файлах, где он есть
    totalPages = 0;
    page = 0;
    hasNext = false;
    pageOff[0] = 0;
    File f = LittleFS.open(file, "r");
    if (!f) return;
    LineReader lr;
    lr.begin(f, 0);
    lr.skipLine();  
    pageOff[0] = lr.position();
    if (md || str::endsWith(path, ".md") || hasFormulas(f, pageOff[0])) {  // в файле есть markdown или формулы -> потоковый режим: файл любого размера, читается кусками
      richOn = true;
      rp = RichPos(); pp = RichPos(); histN = 0; rpIdx = 0; rpIdxOk = true;
      rp.off = pageOff[0];
    } else if (f.size() - pageOff[0] <= PLAIN_COUNT_MAX) {  // обычный файл: считаем страницы заранее для ровного бегунка
      LineReader lc;
      lc.begin(f, pageOff[0]);
      char ln[cfg::CHARS_PER_LINE * 4 + 1];
      int lines = 0;
      while (lc.nextLine(ln, sizeof ln, nullptr)) lines++;
      totalPages = lines ? (lines + cfg::SCREEN_ROWS - 1) / cfg::SCREEN_ROWS : 1;
    } else totalPages = -1;
  }
  bool isRich() const { return richOn; }
  void setRichPos(uint32_t off) { rp.off = off < pageOff[0] ? pageOff[0] : off; rp.y = 0; rp.valid = false; histN = 0; rpIdx = 0; rpIdxOk = false; }
  void openImage(const char *path) {
    strlcpy(file, path, sizeof file);
    bar = false;
    isImage = true;
    richOn = false;
    imgOk = false;
    File f = LittleFS.open(file, "r");
    if (!f) return;
    size_t n = f.read(img, cfg::IMG_BYTES);
    f.close();
    if (n < cfg::IMG_BYTES) memset(img + n, 0, cfg::IMG_BYTES - n);
    imgOk = true;
  }
  uint32_t pagePos() const { return richOn ? rp.off : pageOff[page]; }  // для файла с формулами - смещение строки наверху экрана
  bool next() {
    if (richOn) {  // следующая страница: целиком, как в обычном файле
      if (!rp.valid || rp.end) return false;
      if (histN == HIST) { memmove(hist, hist + 1, (HIST - 1) * sizeof(hist[0])); histN--; }
      hist[histN].off = rp.off; hist[histN].y = rp.y; histN++;
      rp.off = rp.nOff; rp.y = rp.nY; rp.valid = false; rpIdx++;
      return true;
    }
    if (!hasNext || page + 1 >= cfg::MAX_PAGES) return false;
    pageOff[++page] = nextOff;
    return true;
  }
  bool prev() {
    if (richOn) return richPrev();
    if (page <= 0) return false;
    page--;
    return true;
  }

  // ---- суфлёр: построчная прокрутка с первой страницы; страница и её смещения не меняются,
  // поэтому после выхода экран выглядит ровно как до запуска
  bool canPrompt() const { return !isImage && (richOn ? (rp.off <= pageOff[0] && rp.y <= 0) : page == 0); }
  void promptStart() { prompting = true; promptMore = false; promptOff = pageOff[0]; if (richOn) { pp = RichPos(); pp.off = pageOff[0]; } }
  void promptStop() { prompting = false; }
  bool promptAdvance() {  // false = текст закончился
    if (richOn) { if (!pp.valid || pp.end) return false; pp.y = pp.lineNext; pp.valid = false; return true; }  // на одну экранную строку
    if (!promptMore) return false;
    promptOff = promptNext;
    return true;
  }

  void draw(Oled &oled) {
    if (richOn && !isImage) { richDraw(oled, prompting ? pp : rp, prompting ? -1 : (rpIdxOk ? rpIdx : -1)); return; }
    if (prompting && !isImage) { drawPrompt(oled); return; }
    if (isImage) {
      if (!imgOk) { msg(oled, "Ошибка чтения"); return; }
      memcpy(oled.buffer(), img, cfg::IMG_BYTES);  // img уже в формате страниц SSD1306
      return;
    }
    File f = LittleFS.open(file, "r");
    if (!f) { msg(oled, "Ошибка чтения"); return; }
    LineReader lr;
    lr.begin(f, pageOff[page]);
    char line[cfg::CHARS_PER_LINE * 4 + 1];
    int rows = 0;
    for (; rows < cfg::SCREEN_ROWS; rows++) {
      if (!lr.nextLine(line, sizeof line, nullptr)) break;
      ro_cur(oled, 0, rows);
      oled.print(line);
    }
    uint32_t off = 0;
    hasNext = rows == cfg::SCREEN_ROWS && lr.nextLine(line, sizeof line, &off);
    if (hasNext) nextOff = off;
    if (page > 0 || hasNext) {  // бегунок: размер = доля файла на экране, положение = где этот кусок в файле
      const uint32_t sz = f.size(), base = pageOff[0];
      if (sz > base) drawBarPages(oled, page, totalPages > 0 ? totalPages : pagesTotal(page, !hasNext, (hasNext ? nextOff : pageOff[page]) - base, sz - base));
    }
    f.close();
    if (rows == 0 && page == 0) msg(oled, "Пусто");
  }

 private:
  static const int ROW_PX = 9;               // шаг прокрутки в режиме формул (одна строка текста)
  static const size_t MAX_LINE = 4000;       // строка файла длиннее режется по пробелу (защита памяти)
  static const uint32_t RICH_COUNT_MAX = 16384;   // файлы с формулами до этого размера: число страниц считаем точно
  static const uint32_t PLAIN_COUNT_MAX = 98304;  // обычные файлы: то же
  int totalPages = 0;                        // 0 - ещё не считали, -1 - файл большой, оцениваем
  uint32_t lastSz = 0;
  char file[cfg::PATH_LEN] = "";
  bool isImage = false;
  bool richOn = false, mdOn = false;
  RichPos rp, pp;                            // обычное чтение и суфлёр
  static const int HIST = 48;                // сколько последних страниц помним для листания назад
  struct { uint32_t off; int y; } hist[HIST];
  int histN = 0, rpIdx = 0;
  bool rpIdxOk = true;
  Oled *lastO = nullptr;
  int page = 0;
  bool hasNext = false;
  uint32_t nextOff = 0;
  bool prompting = false, promptMore = false;
  uint32_t promptOff = 0, promptNext = 0;

  // есть ли в файле формулы или markdown: пара $...$ в одной строке (открывающий $ без пробела после него, закрывающий без пробела перед ним,
  // чтобы "5$ и 3$" не считалось формулой), \команда (\frac, \sum, \log ...), заголовки #, списки - * +, цитаты >, **, ~~, `код`, [текст](ссылка).
  // Просматривается весь файл.
  static bool hasFormulas(File &f, uint32_t from) {
    f.seek(from);
    uint8_t b[256];
    bool bs = false, open = false, afterOpen = false, ls = true;
    uint8_t prev = 0, lm = 0;
    for (;;) {
      int n = (int)f.read(b, sizeof b);
      if (n <= 0) return false;
      for (int i = 0; i < n; i++) {
        const uint8_t c = b[i];
        if (bs && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return true;
        bs = (c == '\\');
        if (afterOpen) { afterOpen = false; if (c == ' ' || c == '\n') open = false; else if (c == '$') return true; }  // "$$" - формула
        if (lm) { if (c == ' ' || (c == lm && lm != '+' && lm != '>')) return true; lm = 0; }  // "# ", "- ", "> ", "---", "##"
        if (c == '\n') { ls = true; open = false; }
        else if (ls) { if (c == '#' || c == '-' || c == '*' || c == '+' || c == '>') { lm = c; ls = false; } else if (c != ' ') ls = false; }
        if ((c == '*' && prev == '*') || (c == '~' && prev == '~') || c == '`' || (c == '(' && prev == ']')) return true;
        if (c == '$') {
          if (!open) { open = true; afterOpen = true; }
          else if (prev != ' ') return true;
          else open = false;
        }
        prev = c;
      }
    }
  }

  // Читает с позиции from строки файла в out (включая '\n'): одну строку (oneLine) или несколько, пока не наберётся maxBytes.
  // Возвращает позицию после прочитанного.
  uint32_t readLines(File &f, uint32_t from, String &out, size_t maxBytes, bool oneLine) {
    out = "";
    out.reserve(maxBytes + 64);
    f.seek(from);
    uint8_t b[64];
    uint32_t pos = from;
    size_t lineLen = 0;
    for (;;) {
      int n = (int)f.read(b, sizeof b);
      if (n <= 0) return pos;
      for (int i = 0; i < n; i++) {
        const uint8_t c = b[i];
        out += (char)c; pos++; lineLen++;
        if (c == '\n') {
          lineLen = 0;
          if (oneLine || out.length() >= maxBytes) return pos;
        } else if (lineLen >= MAX_LINE && c == ' ') return pos;  // очень длинная строка: режем по пробелу
      }
    }
  }

  // Начало строки, которая идёт перед строкой, начавшейся с off (не дальше MAX_LINE байт назад).
  uint32_t prevLine(uint32_t off) {
    const uint32_t base = pageOff[0];
    if (off <= base) return base;
    File f = LittleFS.open(file, "r");
    if (!f) return base;
    const uint32_t limit = off > base + MAX_LINE ? off - MAX_LINE : base;
    uint32_t hi = off;
    uint8_t b[128];
    while (hi > limit) {
      const uint32_t lo = hi - limit > sizeof b ? hi - sizeof b : limit;
      f.seek(lo);
      const int n = (int)f.read(b, hi - lo);
      for (int k = n - 1; k >= 0; k--) {
        const uint32_t pos = lo + (uint32_t)k;
        if (pos == off - 1) continue;           // последний байт предыдущей строки ('\n')
        if (b[k] == '\n') return pos + 1;
      }
      hi = lo;
    }
    uint32_t r = limit;                          // перевода строки нет: начало текста или обрезка длинной строки
    if (r > base) {
      f.seek(r);
      uint8_t c;
      while (f.read(&c, 1) == 1 && u8::isCont(c)) r++;  // не начинать с середины символа
    }
    return r;
  }

  // Бегунок справа: [a, b) - какая часть из total байт текста видна. Высота пропорциональна видимой доле
  // (2 страницы - половина экрана), положение - месту в файле.
  // Бегунок по номерам страниц: высота = 1/N экрана, сдвиг на один шаг за страницу (2 страницы - половина экрана).
  static void drawBarPages(Oled &o, int idx, int n) {
    if (n < 2) return;
    if (idx < 0) idx = 0;
    if (idx > n - 1) idx = n - 1;
    int h = 64 / n;
    if (h < 6) h = 6;
    const int top = (idx * (64 - h) + (n - 1) / 2) / (n - 1);
    for (int y = 0; y < 64; y += 4) o.drawPixel(127, y, 1);  // дорожка
    ro_rect(o, 126, top, 127, top + h - 1, OLED_FILL);
  }
  // Сколько всего страниц: если конец уже виден - ровно столько, сколько прошли; иначе оценка по среднему размеру страницы.
  static int pagesTotal(int idx, bool end, uint32_t usedBytes, uint32_t totalBytes) {
    if (end) return idx + 1;
    const uint32_t avg = usedBytes / (uint32_t)(idx + 1);
    int n = avg ? (int)((totalBytes + avg - 1) / avg) : idx + 2;
    return n < idx + 2 ? idx + 2 : n;
  }
  static void drawBar(Oled &o, uint32_t a, uint32_t b, uint32_t total) {
    if (total == 0) return;
    int top = (int)(64ULL * a / total), bot = (int)(64ULL * b / total);
    int h = bot - top;
    if (h < 6) h = 6;
    if (h > 64) h = 64;
    if (top + h > 64) top = 64 - h;
    for (int y = 0; y < 64; y += 4) o.drawPixel(127, y, 1);  // дорожка
    ro_rect(o, 126, top, 127, top + h - 1, OLED_FILL);
  }

  bool richPrev() {  // предыдущая страница
    if (rp.off <= pageOff[0] && rp.y <= 0) return false;
    if (rpIdx > 0) rpIdx--;
    if (histN > 0) { histN--; rp.off = hist[histN].off; rp.y = hist[histN].y; rp.valid = false; return true; }
    return richBackFallback();
  }

  // Если история страниц пуста (например, после запуска с сохранённой позиции): отступаем назад примерно на экран.
  bool richBackFallback() {
    if (!lastO) return false;
    File f = LittleFS.open(file, "r");
    if (!f) return false;
    Oled &o = *lastO;
    const uint32_t base = pageOff[0];
    o.setTextSize(1); o.setRightMargin(4); o.setLineSpacing(0); o.setMarkdown(mdOn);
    String t;
    int acc = rp.y;
    uint32_t off = rp.off;
    while (acc < 64 && off > base) {
      off = prevLine(off);
      readLines(f, off, t, MAX_LINE, true);
      rich::prep(t);
      acc += o.measureRich(t.c_str());
    }
    o.setRightMargin(0); o.setLineSpacing(1); o.setMarkdown(false);
    rp.off = off; rp.y = acc > 64 ? acc - 64 : 0; rp.valid = false;
    return true;
  }

  // Раскладка одной страницы с формулами от p.off: рисует её (или только считает, если dry) и находит начало следующей.
  // Файл читается кусками - любой размер, память почти не растёт. Рисуются только целые строки.
  bool richLayout(Oled &o, RichPos &p, bool dry, int &stopYs) {
    File f = LittleFS.open(file, "r");
    if (!f) { if (!dry) msg(o, "Ошибка чтения"); return false; }
    const uint32_t sz = f.size(), base = pageOff[0];
    lastSz = sz;
    if (sz <= base) { if (!dry) msg(o, "Пусто"); return false; }
    if (p.off >= sz) { p.off = base; p.y = 0; }
    o.setTextSize(1);
    o.setTextColor(WHITE);
    o.setRightMargin(4);                         // справа место под бегунок
    o.setLineSpacing(0);                         // строки вплотную, как в обычном файле
    o.setMarkdown(mdOn);
    String t;
    uint32_t nOff = base;
    int nY = 0;
    bool stopped = false, eof = false;
    stopYs = 64;
    for (int guard = 0; guard < 8; guard++) {
      if (guard > 0 && !dry) o.clear();          // позицию уточнили - рисуем заново
      stopped = false; eof = false;
      uint32_t off = p.off;
      int cy = 0;
      bool first = true, redo = false;
      o.richBegin(64);
      for (;;) {
        const uint32_t no = readLines(f, off, t, MAX_LINE, true);
        if (no == off) { eof = true; break; }
        const bool hasN = no < sz;
        rich::prep(t);
        if (first && p.y > 0) {                  // сдвиг внутри верхней строки файла
          const int h = o.measureRich(t.c_str());
          if (p.y >= h && hasN) { p.y -= h; p.off = no; redo = true; break; }  // сдвиг больше строки -> берём следующую
        }
        const int startCy = cy - (first ? p.y : 0);
        o.setCursor(0, startCy);
        o.printRich(t.c_str());
        if (first) {
          if (p.y > 0 && o.richEdgeTop() < 0) { p.y += o.richEdgeTop(); redo = true; break; }  // встаём на границу экранной строки
          p.lineNext = p.y + o.richEdgeTop() + o.richEdgeH();                                   // где начнётся следующая экранная строка
          if (p.lineNext <= p.y) p.lineNext = p.y + ROW_PX;
        }
        if (o.richStopped()) { nOff = off; nY = o.richStopY() - startCy; stopYs = o.richStopY(); stopped = true; break; }
        cy = o.getCursorY();
        off = no;
        if (!hasN) { eof = true; break; }
        if (cy >= 64) { nOff = no; nY = 0; break; }
        first = false;
      }
      if (!redo) break;
    }
    o.setRightMargin(0);
    o.setLineSpacing(1);
    o.setMarkdown(false);
    p.end = eof && !stopped;
    p.nOff = nOff; p.nY = nY;
    if (!p.end && p.nOff == p.off && p.nY <= p.y) p.nY = p.y + ROW_PX;  // страница обязана сдвигаться вперёд
    p.valid = true;
    return true;
  }

  // Сколько всего страниц (без рисования): для небольших файлов считаем точно, чтобы бегунок был ровным.
  int richCount(Oled &o) {
    RichPos q;
    q.off = pageOff[0];
    int n = 1, sy = 64;
    o.setDry(true);
    while (n < cfg::MAX_PAGES && richLayout(o, q, true, sy) && !q.end) { q.off = q.nOff; q.y = q.nY; n++; }
    o.setDry(false);
    return n;
  }

  void richDraw(Oled &o, RichPos &p, int idx) {  // idx - номер страницы (если известен) для бегунка
    lastO = &o;
    if (totalPages == 0) {
      File f = LittleFS.open(file, "r");
      totalPages = (f && f.size() - pageOff[0] <= RICH_COUNT_MAX) ? richCount(o) : -1;  // -1: большой файл, число страниц оцениваем
    }
    int stopYs = 64;
    if (!richLayout(o, p, false, stopYs)) return;
    const uint32_t base = pageOff[0], sz = lastSz;
    if (!p.end && stopYs < 64) o.fillRect(0, stopYs, 128, 64 - stopYs, BLACK);  // под последней целой строкой ничего лишнего не остаётся
    if (!(p.off <= base && p.y <= 0 && p.end)) {   // весь текст на одном экране - бегунка нет
      if (idx >= 0 && totalPages > 0) drawBarPages(o, idx, totalPages);
      else if (idx >= 0) drawBarPages(o, idx, pagesTotal(idx, p.end, p.nOff - base, sz - base));
      else drawBar(o, p.off - base, p.end ? sz - base : p.nOff - base, sz - base);
    }
  }

  void drawPrompt(Oled &oled) {
    promptMore = false;
    File f = LittleFS.open(file, "r");
    if (!f) { msg(oled, "Ошибка чтения"); return; }
    LineReader lr;
    lr.begin(f, promptOff);
    char line[cfg::CHARS_PER_LINE * 4 + 1];
    uint32_t off = 0;
    int rows = 0;
    for (; rows < cfg::SCREEN_ROWS; rows++) {
      if (!lr.nextLine(line, sizeof line, rows == 1 ? &off : nullptr)) break;
      ro_cur(oled, 0, rows);
      oled.print(line);
    }
    // Боковая полоса прокрутки суфлёра: положение бегунка зависит
    // от текущего смещения в файле, как и в обычном режиме чтения.
    uint32_t sz = f.size();
    int ty = sz ? (int)((54ULL * promptOff) / sz) : 0;
    if (ty > 54) ty = 54;
    for (int y = 0; y < 64; y += 4) oled.drawPixel(127, y, 1);
    ro_rect(oled, 126, ty, 127, ty + 9, OLED_FILL);

    f.close();
    if (rows >= 2) { promptMore = true; promptNext = off; }  // есть вторая строка — можно сдвинуться
  }
  uint32_t *pageOff = bigAlloc<uint32_t>(cfg::MAX_PAGES);  // начало каждой посещённой страницы (16 КБ - в PSRAM)
  bool imgOk = false;
  uint8_t img[cfg::IMG_BYTES];
  static void msg(Oled &oled, const char *t) { ro_cur(oled, 0, 3); oled.print(t); }
};


struct Entry {
  char path[cfg::PATH_LEN];
  char title[cfg::TITLE_LEN];
  bool isDir;
  bool isImage;
  bool isVideo;
};

class FileBrowser {
 public:
  FileBrowser() { strcpy(dir, "/"); }

  int count() const { return n; }
  const Entry *current() const { return (n > 0 && sel < n) ? &items[sel] : nullptr; }

  void refresh() {
    n = 0;
    if (strcmp(dir, "/") != 0) add("..", ".. (Назад)", true, false);
    fsx::scanDir(dir, [this](const char *p, File &f) {
      const char *name = str::baseName(p);
      char t[cfg::TITLE_LEN];
      if (f.isDirectory()) {
        snprintf(t, sizeof t, "[%s]", name);
        add(p, t, true, false);
      }
      else if (str::endsWith(p, ".h")) {
        add(p, name, false, true);
      }
      else if (str::endsWith(p, ".hv")) {
        add(p, name, false, false, true);
      }
      else {
        fsx::readLine(f, t, sizeof t);
        str::trim(t);
        if (!t[0]) strlcpy(t, "Без названия", sizeof t);
        add(p, t, false, false);
      }
    });
    std::sort(items, items + n, [](const Entry &a, const Entry &b) {
      bool aUp = strcmp(a.path, "..") == 0, bUp = strcmp(b.path, "..") == 0;
      if (aUp || bUp) return aUp && !bUp;
      if (a.isDir != b.isDir) return a.isDir;
      return strcmp(a.title, b.title) < 0;
    });
    if (sel >= n) sel = n ? n - 1 : 0;
  }

  void move(int d) {
    if (n == 0) return;
    sel += d;
    if (sel < 0) sel = n - 1;
    if (sel >= n) sel = 0;
    scrollPos = 0;
  }
  // открыть папку последнего файла и встать на него
  void openAt(const char *p) {
    if (p[0] && LittleFS.exists(p)) {
      strlcpy(dir, p, sizeof dir);
      char *sl = strrchr(dir, '/');
      if (sl) sl[1] = 0; else strcpy(dir, "/");
    }
    refresh();
    selectByPath(p);
  }
  // если текущая папка удалена - подняться до существующей
  void fixDir() {
    char t[sizeof dir];
    while (strcmp(dir, "/")) {
      strlcpy(t, dir, sizeof t);
      t[strlen(t) - 1] = 0;
      if (LittleFS.exists(t)) break;
      char *sl = strrchr(t, '/');
      if (sl) sl[1] = 0; else strcpy(t, "/");
      strcpy(dir, t);
      sel = 0; top = 0;
    }
    refresh();
  }
  // выделение для удаления
  void beginMark() { markMode = true; nMarks = 0; }
  void endMark() { markMode = false; nMarks = 0; }
  int markCount() const { return nMarks; }
  const char *markAt(int i) const { return marks[i]; }
  bool isMarked(const char *p) const {
    for (int i = 0; i < nMarks; i++) if (!strcmp(marks[i], p)) return true;
    return false;
  }
  void toggleMark() {
    const Entry *e = current();
    if (!e || !strcmp(e->path, "..")) return;
    for (int i = 0; i < nMarks; i++)
      if (!strcmp(marks[i], e->path)) { strcpy(marks[i], marks[--nMarks]); return; }
    if (nMarks < cfg::MAX_MARKS) strlcpy(marks[nMarks++], e->path, sizeof marks[0]);
  }
  void selectByPath(const char *p) {
    if (!p[0]) return;
    for (int i = 0; i < n; i++) if (!strcmp(items[i].path, p)) { sel = i; break; }
  }

  bool enterSelected() {
    const Entry *e = current();
    if (!e || !e->isDir) return false;
    if (!strcmp(e->path, "..")) {
      size_t len = strlen(dir);
      if (len > 1) dir[len - 1] = 0;  
      char *slash = strrchr(dir, '/');
      if (slash) slash[1] = 0;
      else strcpy(dir, "/");
    } else {
      strlcpy(dir, e->path, sizeof dir);
      if (dir[strlen(dir) - 1] != '/') strlcat(dir, "/", sizeof dir);
    }
    sel = 0;
    top = 0;
    scrollPos = 0;
    refresh();
    return true;
  }

  bool tickScroll(uint32_t now) {
    if (n == 0 || sel >= n || now - scrollAt <= cfg::SCROLL_MS) return false;
    if (u8::length(items[sel].title) <= WIDTH - (sel == top ? trim0 : 0)) return false;
    scrollAt = now;
    scrollPos++;
    return true;
  }

  void draw(Oled &oled, int trim = 0) {  // trim - сколько символов освободить справа в первой строке (индикатор заряда)
    trim0 = trim;
    if (n == 0) { ro_cur(oled, 0, 3); oled.print("Нет файлов"); return; }
    const int VIS = cfg::SCREEN_ROWS, MARGIN = 1;
    if (sel < top + MARGIN) top = sel - MARGIN > 0 ? sel - MARGIN : 0;
    if (sel > top + VIS - 1 - MARGIN) top = sel - VIS + 1 + MARGIN;
    top = constrain(top, 0, n - VIS > 0 ? n - VIS : 0);
    char shown[cfg::TITLE_LEN * 2 + 16], line[cfg::TITLE_LEN * 2 + 24];
    for (int row = 0; row < VIS && top + row < n; row++) {
      int idx = top + row;
      const char *title = items[idx].title;
      const int w = row == 0 ? WIDTH - trim0 : WIDTH;
      if (u8::length(title) <= w) strlcpy(shown, title, sizeof shown);
      else if (idx == sel) marquee(shown, sizeof shown, title, scrollPos, w);
      else u8::copy(shown, sizeof shown, title, 0, w);
      snprintf(line, sizeof line, "%s%s", idx == sel ? "> " : "  ", shown);
      ro_cur(oled, 0, row);
      if (markMode && isMarked(items[idx].path)) {  // инверсия всей строки
        size_t l = strlen(line);
        for (int k = u8::length(line); k < cfg::CHARS_PER_LINE - (row == 0 ? trim0 : 0) && l + 1 < sizeof line; k++) line[l++] = ' ';
        line[l] = 0;
        oled.setTextColor(BLACK, WHITE);
        oled.print(line);
        oled.setTextColor(WHITE);
      } else oled.print(line);
    }
  }

 private:
  bool markMode = false;
  int nMarks = 0;
  char marks[cfg::MAX_MARKS][cfg::PATH_LEN];
  enum { WIDTH = cfg::CHARS_PER_LINE - 2 };
  Entry *items = bigAlloc<Entry>(cfg::MAX_FILES);  // ~46 КБ - в PSRAM
  int n = 0, sel = 0, top = 0, scrollPos = 0, trim0 = 0;
  uint32_t scrollAt = 0;
  char dir[cfg::PATH_LEN + 2];

  void add(const char *path, const char *title, bool isDir, bool isImage, bool isVideo = false) {
    if (n >= cfg::MAX_FILES || strlen(path) >= sizeof items[0].path) return;  
    Entry &e = items[n++];
    strlcpy(e.path, path, sizeof e.path);
    strlcpy(e.title, title, sizeof e.title);
    u8::trimPartial(e.title);
    e.isDir = isDir;
    e.isImage = isImage;
    e.isVideo = isVideo;
  }
  static void marquee(char *out, size_t cap, const char *title, int pos, int w) {
    char loop[cfg::TITLE_LEN * 2 + 8];
    snprintf(loop, sizeof loop, "%s    %s", title, title);
    int period = u8::length(title) + 4;
    u8::copy(out, cap, loop, pos % period, w);
  }
};

class HtmlOut {
 public:
  explicit HtmlOut(WebServer &s) : srv(s), n(0) {}
  void begin() {
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "text/html; charset=utf-8", "");
  }
  void raw(const char *s) {
    size_t l = strlen(s);
    while (l) {
      size_t room = sizeof buf - n, c = l < room ? l : room;
      memcpy(buf + n, s, c);
      n += c; s += c; l -= c;
      if (n == sizeof buf) flush();
    }
  }
  void num(long v) { char t[16]; snprintf(t, sizeof t, "%ld", v); raw(t); }
  void esc(const char *s) { escN(s, strlen(s)); }
  void escN(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
      switch (s[i]) {
        case '&': raw("&amp;"); break;
        case '<': raw("&lt;"); break;
        case '>': raw("&gt;"); break;
        case '"': raw("&quot;"); break;
        case '\'': raw("&#39;"); break;
        default: put(s[i]);
      }
    }
  }
  void url(const char *s) {
    char enc[cfg::PATH_LEN * 3 + 4];
    str::urlEncode(enc, sizeof enc, s);
    raw(enc);
  }
  void end() {
    flush();
    srv.sendContent("", 0);  
  }

 private:
  WebServer &srv;
  char buf[768];
  size_t n;
  void put(char c) { buf[n++] = c; if (n == sizeof buf) flush(); }
  void flush() { if (n) { srv.sendContent(buf, n); n = 0; } }  
};

namespace gfx {
constexpr int W = 128, H = 64, ROW_BYTES = W / 8;
inline void toOled(const uint8_t *src, uint8_t *dst) {
  memset(dst, 0, cfg::IMG_BYTES);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      if ((src[y * ROW_BYTES + x / 8] >> (7 - x % 8)) & 1) dst[(y / 8) * W + x] |= (uint8_t)(1 << (y % 8));
}
inline void fromOled(const uint8_t *src, uint8_t *dst) {
  memset(dst, 0, cfg::IMG_BYTES);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      if ((src[(y / 8) * W + x] >> (y % 8)) & 1) dst[y * ROW_BYTES + x / 8] |= (uint8_t)(0x80 >> (x % 8));
}
inline int hexVal(char c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }
// вытаскивает байты вида 0x3C из текста; возвращает их количество (могут быть лишние - их считаем, но не храним)
inline size_t parseHex(const char *code, uint8_t *out, size_t cap) {
  size_t count = 0;
  const char *p = code;
  while (*p) {
    if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; continue; }        // комментарий //
    if (p[0] == '/' && p[1] == '*') { p += 2; while (*p && !(p[0] == '*' && p[1] == '/')) p++; if (*p) p += 2; continue; }  // /* */
    bool prevWord = p > code && isalnum((uint8_t)p[-1]);  // "1280x640" не считаем байтом
    if (!prevWord && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
      p += 2;
      int v = 0, d = 0;
      while (d < 2 && isxdigit((uint8_t)*p)) { v = v * 16 + hexVal(*p); p++; d++; }
      if (d) { if (count < cap) out[count] = (uint8_t)v; count++; }
    } else p++;
  }
  return count;
}
}  

struct WebHooks {
  virtual void filesChanged() = 0;    // файлы изменены из браузера
  virtual void displayChanged() = 0;  // сменилась ориентация экрана
  virtual void sleepChanged() = 0;    // сменился таймаут сна
  virtual ~WebHooks() {}
};

class WebUI {
 public:
  WebUI(Settings &s, FileBrowser &f, WebHooks &h)
      : settings(s), files(f), hooks(h), server(80), apIP(192, 168, 4, 1), running(false) {}

  void setup() {  // маршруты регистрируются один раз
    on("/", HTTP_GET, &WebUI::pageRoot);
    on("/settings", HTTP_GET, &WebUI::pageSettings);
    on("/edit", HTTP_GET, &WebUI::pageEdit);
    server.on("/upload", HTTP_POST, [this]() { doUpload(); }, [this]() { uploadChunk(); });
    on("/mkdir", HTTP_POST, &WebUI::doMkdir);
    on("/rmdir", HTTP_POST, &WebUI::doRmdir);
    server.on("/save", HTTP_POST, [this]() { doSave(); }, [this]() { uploadChunk(); });
    on("/delete", HTTP_POST, &WebUI::doDelete);
    on("/save_wifi", HTTP_POST, &WebUI::doSaveWifi);
    on("/save_ai", HTTP_POST, &WebUI::doSaveAi);
    on("/save_presets", HTTP_POST, &WebUI::doSavePresets);
    on("/save_lefty", HTTP_POST, &WebUI::doSaveLefty);
    on("/save_resume", HTTP_POST, &WebUI::doSaveResume);
    on("/save_sleep", HTTP_POST, &WebUI::doSaveSleep);
    on("/save_batcal", HTTP_POST, &WebUI::doSaveBatCal);
    on("/reset_batcal", HTTP_POST, &WebUI::doResetBatCal);
    on("/save_prompt", HTTP_POST, &WebUI::doSavePrompt);
    on("/save_theme", HTTP_POST, &WebUI::doSaveTheme);
    on("/edit_img", HTTP_GET, &WebUI::pageEditImg);
    on("/upload_img", HTTP_POST, &WebUI::doUploadImg);
    on("/save_img", HTTP_POST, &WebUI::doSaveImg);
    server.on("/upload_hv", HTTP_POST, [this]() { doUploadHv(); }, [this]() { hvChunk(); });
    on("/generate_204", HTTP_GET, &WebUI::redirectHome);  
    on("/gen_204", HTTP_GET, &WebUI::redirectHome);
    on("/hotspot-detect.html", HTTP_GET, &WebUI::redirectHome);
    server.onNotFound([this]() { redirectHome(); });
  }
  void start() {
    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
    WiFi.softAP(settings.ssid, settings.pass[0] ? settings.pass : nullptr);
    dns.start(53, "*", apIP);
    LittleFS.remove(TMP);
    server.begin();
    running = true;
  }
  void stop() {
    dns.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    running = false;
  }
  void service() { dns.processNextRequest(); server.handleClient(); }
  bool active() const { return running; }
  const IPAddress &ip() const { return apIP; }

 private:
  enum { DIR_BUF = cfg::PATH_LEN + 2 };
  struct Theme { const char *bg, *card, *txt, *acc, *brd; };
  struct Msg { const char *code; bool err; const char *text; };

  Settings &settings;
  FileBrowser &files;
  WebHooks &hooks;
  WebServer server;
  DNSServer dns;
  IPAddress apIP;
  bool running;
  uint8_t imgA[cfg::IMG_BYTES], imgB[cfg::IMG_BYTES];  // рабочие буферы для картинок

  void on(const char *uri, HTTPMethod m, void (WebUI::*h)()) {
    server.on(uri, m, [this, h]() { (this->*h)(); });
  }

  static const Theme &theme(int i) {
    static const Theme T[9] = {
      {"#0f172a", "#1e293b", "#e2e8f0", "#38bdf8", "#334155"},
      {"#121212", "#1e1e1e", "#e6e6e6", "#c9a876", "#2c2c2c"},
      {"#0d1117", "#161b22", "#c9d1d9", "#3fb950", "#30363d"},
      {"#282a36", "#353746", "#f0f0f5", "#bd93f9", "#565873"},
      {"#2e3440", "#3b4252", "#e5e9f0", "#81a1c1", "#4c566a"},
      {"#002b36", "#073642", "#93a1a1", "#2aa198", "#586e75"},
      {"#1f1216", "#2b1a20", "#f0e0e6", "#c2607a", "#4a2a35"},
      {"#f5f7fa", "#ffffff", "#1e293b", "#2563eb", "#e2e8f0"},
      {"#f6ecd9", "#fffaf0", "#3f342a", "#b5651d", "#e3d5bd"}};
    return T[i < 0 ? 0 : i > 8 ? 8 : i];
  }

  void head(HtmlOut &o, const char *title, bool settingsTab) {
    o.begin();
    o.raw("<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width, initial-scale=1'><title>");
    o.esc(title);
    o.raw("</title><style>*{box-sizing:border-box;margin:0;padding:0}:root{--bg:");
    const Theme &t = theme(settings.webTheme);
    o.raw(t.bg); o.raw(";--card:"); o.raw(t.card); o.raw(";--txt:"); o.raw(t.txt);
    o.raw(";--acc:"); o.raw(t.acc); o.raw(";--brd:"); o.raw(t.brd);
    o.raw(";}"
      "body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background:var(--bg);color:var(--txt);padding:16px;max-width:600px;margin:auto;line-height:1.5}"
      "nav{display:flex;gap:10px;margin-bottom:16px;background:var(--card);padding:6px;border-radius:10px;border:1px solid var(--brd)}"
      "nav a{flex:1;text-align:center;padding:10px;color:var(--txt);text-decoration:none;font-weight:600;border-radius:6px;transition:background .2s}"
      "nav a.active{background:var(--acc);color:var(--bg)}"
      "h2{color:var(--acc);font-size:20px;margin-bottom:12px;font-weight:700}"
      "h3{color:var(--txt);opacity:.8;margin:16px 0 8px;font-size:13px;text-transform:uppercase;letter-spacing:.05em}"
      ".card{background:var(--card);border-radius:12px;padding:16px;margin-bottom:16px;border:1px solid var(--brd)}"
      "input,textarea,select{width:100%;margin:6px 0 12px;padding:12px;border-radius:8px;border:1px solid var(--brd);background:var(--bg);color:var(--txt);font-size:15px;outline:none}"
      "input:focus,textarea:focus,select:focus{border-color:var(--acc)}"
      "textarea{min-height:140px;resize:vertical;font-family:inherit}"
      "button{width:100%;padding:12px;border:none;border-radius:8px;background:var(--acc);color:var(--bg);font-size:15px;font-weight:700;cursor:pointer}"
      "button:active{opacity:.8}"
      "button.del{background:#f43f5e;color:#fff}"
      "button.edit{background:var(--brd);color:var(--txt)}"
      ".row{display:flex;gap:10px;align-items:center}"
      ".row form{flex:1}"
      ".item{background:var(--card);border-radius:10px;padding:14px;margin:10px 0;border:1px solid var(--brd)}"
      ".item-hdr{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px}"
      ".item .title{font-weight:600;font-size:16px;word-break:break-word}"
      ".badge{background:var(--brd);color:var(--acc);padding:3px 8px;border-radius:6px;font-size:12px;font-weight:600}"
      ".bar{background:var(--brd);border-radius:8px;overflow:hidden;height:10px;margin:8px 0 16px}"
      ".fill{background:var(--acc);height:100%}"
      ".hint{opacity:.6;font-size:13px}"
      ".msg-ok{color:#4ade80;background:#14532d;padding:10px;border-radius:8px;margin-bottom:12px}"
      ".msg-err{color:#f87171;background:#7f1d1d;padding:10px;border-radius:8px;margin-bottom:12px}"
      "a{color:var(--acc);text-decoration:none}"
      ".toggle-label{display:flex;align-items:center;justify-content:space-between;cursor:pointer;font-size:15px}"
      ".toggle-label input{width:auto;margin:0}"
      "</style></head><body><nav><a href='/' class='");
    o.raw(settingsTab ? "" : "active");
    o.raw("'>Шпаргалки</a><a href='/settings' class='");
    o.raw(settingsTab ? "active" : "");
    o.raw("'>Настройки</a></nav>");
  }

  void message(HtmlOut &o, const char *code) {
    static const Msg MSGS[] = {
      {"ok", false, "Успешно!"},
      {"saved", false, "Настройки сохранены!"},
      {"nospace", true, "Ошибка: не хватает места!"},
      {"empty", true, "Ошибка: введите заголовок!"},
      {"badname", true, "Ошибка: недопустимое имя"},
      {"toolong", true, "Ошибка: слишком длинный путь"},
      {"err_rmdir", true, "Ошибка при удалении папки!"},
      {"imgname", true, "Ошибка: введите имя файла картинки!"},
      {"hvbad", true, "Ошибка: файл видео повреждён"},
      {"calbad", true, "Ошибка: нужны три разных показания (у устройства разница от 0,03 В), всё в диапазоне 2,5-4,6 В"},
      {"imgsize", true, "Ошибка: нужно ровно 1024 байта (128x64), проверьте вставленный код"},
      {"wifierr", true, "Ошибка: имя сети 1-32 символа, пароль пустой или 8-63 символа!"},
      {"aierr", true, "Ошибка: проверьте имя сети (до 32), пароль (до 63), API-ключ, модель и эндпоинт (http:// или https://)"}};
    if (!code || !*code) return;
    for (size_t i = 0; i < sizeof MSGS / sizeof MSGS[0]; i++) {
      if (strcmp(MSGS[i].code, code)) continue;
      o.raw(MSGS[i].err ? "<div class='msg-err'>" : "<div class='msg-ok'>");
      o.raw(MSGS[i].text);
      o.raw("</div>");
      return;
    }
  }

  void hidden(HtmlOut &o, const char *name, const char *value) {
    o.raw("<input type='hidden' name='"); o.raw(name); o.raw("' value='"); o.esc(value); o.raw("'>");
  }

  void argDir(char *out) {
    String d = server.hasArg("dir") ? server.arg("dir") : String("/");
    if (!str::safePath(d.c_str())) { strcpy(out, "/"); return; }
    strlcpy(out, d.c_str(), DIR_BUF);
    if (out[strlen(out) - 1] != '/') strlcat(out, "/", DIR_BUF);
  }
  void redirect(const char *dir, const char *msg) {
    char enc[cfg::PATH_LEN * 3 + 4], loc[cfg::PATH_LEN * 3 + 40];
    str::urlEncode(enc, sizeof enc, dir);
    snprintf(loc, sizeof loc, "/?dir=%s&msg=%s", enc, msg);
    server.sendHeader("Location", String(loc), true);
    server.send(302, "text/plain", "");
  }
  void redirectSettings(const char *msg) {
    char loc[48];
    snprintf(loc, sizeof loc, "/settings?msg=%s", msg);
    server.sendHeader("Location", String(loc), true);
    server.send(302, "text/plain", "");
  }
  void redirectHome() {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
  }

  static void writeText(const char *path, const char *title, const String &content) {
    File f = LittleFS.open(path, "w");
    if (!f) return;
    for (const char *p = title; *p; p++) f.print(*p == '\n' || *p == '\r' ? ' ' : *p);
    f.print('\n');
    f.print(content);
    f.close();
  }
  static void newFileName(const char *dir, char *out, size_t cap) {
    unsigned long maxId = 0;
    fsx::scanDir(dir, [&maxId](const char *p, File &f) {
      const char *name = str::baseName(p);
      if (!f.isDirectory() && !strncmp(name, "d_", 2)) { unsigned long id = strtoul(name + 2, nullptr, 10); if (id > maxId) maxId = id; }
    });
    snprintf(out, cap, "%sd_%lu.txt", dir, maxId + 1);
  }

  void itemRow(HtmlOut &o, const char *icon, const char *title, size_t size, const char *editAction,
               const char *confirmText, const char *path, const char *dir) {
    char b[24];
    if (size < 1024) snprintf(b, sizeof b, "%u Б", (unsigned)size);
    else snprintf(b, sizeof b, "%.1f КБ", size / 1024.0);
    o.raw("<div class='item'><div class='item-hdr'><div class='title'>");
    o.raw(icon); o.esc(title);
    o.raw("</div><span class='badge'>"); o.raw(b);
    o.raw("</span></div><div class='row'>");
    if (editAction) {  // у видео .hv правки нет - только удаление
      o.raw("<form method='GET' action='"); o.raw(editAction); o.raw("'>");
      hidden(o, "f", path); hidden(o, "dir", dir);
      o.raw("<button class='edit' type='submit'>Изменить</button></form>");
    }
    o.raw("<form method='POST' action='/delete' onsubmit=\"return confirm('");
    o.raw(confirmText);
    o.raw("')\">");
    hidden(o, "f", path); hidden(o, "dir", dir);
    o.raw("<button class='del' type='submit'>Удалить</button></form></div></div>");
  }

  void pageRoot() {
    char dir[DIR_BUF];
    argDir(dir);
    HtmlOut o(server);
    head(o, "ESP SuperminiReader", false);

    size_t total = LittleFS.totalBytes(), used = LittleFS.usedBytes();
    int pct = total ? (int)(used * 100 / total) : 0;
    char b[128];
    snprintf(b, sizeof b, "<div><span class='hint'>Память:</span> %u / %u Б (%d%%)</div>", (unsigned)used, (unsigned)total, pct);
    o.raw(b);
    snprintf(b, sizeof b, "<div class='bar'><div class='fill' style='width:%d%%'></div></div>", pct);
    o.raw(b);
    message(o, server.arg("msg").c_str());

    o.raw("<div class='card'><h3>Создать папку</h3><form method='POST' action='/mkdir'>");
    hidden(o, "dir", dir);
    o.raw("<input type='text' name='dirname' placeholder='Имя папки' required><button type='submit'>Создать</button></form></div>");

    o.raw("<div class='card'><h3>Добавить шпаргалку</h3><script>function sendTxt(f){var d=new FormData();['dir','f','title'].forEach(function(n){var e=f.elements[n];if(e)d.append(n,e.value)});var bl=new Blob([f.elements['content'].value],{type:'text/plain'});d.append('len',bl.size);d.append('content',bl,'c.txt');var b=f.querySelector('button[type=submit]');b.disabled=true;fetch(f.action,{method:'POST',body:d}).then(function(r){location.href=r.url}).catch(function(){b.disabled=false;alert('Ошибка загрузки')});return false}</script><form method='POST' action='/upload' enctype='multipart/form-data' onsubmit=\"return sendTxt(this)\">");
    hidden(o, "dir", dir);
    o.raw("<input type='text' name='title' placeholder='Заголовок шпаргалки' required>"
          "<textarea name='content' placeholder='Содержимое файла'></textarea>"
          "<button type='submit'>Загрузить файл</button></form></div>");
    o.raw("<div class='card'><h3>Загрузить картинку (128x64)</h3><form method='POST' action='/upload_img'>");
    hidden(o, "dir", dir);
    o.raw(R"JS(<label style='display:block;padding:14px;border:2px dashed var(--acc);border-radius:10px;text-align:center;color:var(--acc);font-weight:600;cursor:pointer;margin:6px 0 12px;position:relative;overflow:hidden'><span id='pn'>&#128444; Выбрать картинку</span><input type='file' id='pf' accept='image/*' style='position:absolute;inset:0;width:100%;height:100%;margin:0;padding:0;border:0;opacity:0;cursor:pointer;font-size:16px'></label>
<label style='display:flex;align-items:center;gap:10px;font-size:13px;margin-bottom:10px'>Порог<input type='range' id='pt' min='1' max='254' value='128' style='flex:1;width:auto;margin:0;padding:0;border:0;background:none;accent-color:var(--acc)'></label>
<label style='display:flex;align-items:center;gap:8px;font-size:13px;margin-bottom:10px'><input type='checkbox' id='pi' style='width:auto;margin:0;accent-color:var(--acc)'>Инвертировать</label>
<canvas id='pc' width='128' height='64' style='width:100%;image-rendering:pixelated;background:#000;border-radius:8px;display:none;margin-bottom:8px'></canvas>
<script>(function(){var f=document.currentScript.parentNode,fi=f.querySelector('#pf'),th=f.querySelector('#pt'),iv=f.querySelector('#pi'),c=f.querySelector('#pc'),x=c.getContext('2d',{willReadFrequently:true}),im=null;
function go(){if(!im)return;x.fillStyle='#000';x.fillRect(0,0,128,64);var s=Math.min(128/im.width,64/im.height),w=im.width*s,h=im.height*s;var ox=(128-w)/2,oy=(64-h)/2;x.imageSmoothingQuality='high';x.drawImage(im,ox,oy,w,h);var q=x.getImageData(Math.ceil(ox),Math.ceil(oy),1,1).data;x.fillStyle='rgb('+q[0]+','+q[1]+','+q[2]+')';x.fillRect(0,0,128,64);x.drawImage(im,ox,oy,w,h);
var g=x.getImageData(0,0,128,64),d=g.data,o=[],t=+th.value,v=iv.checked;
for(var y=0;y<64;y++)for(var b=0;b<16;b++){var n=0;for(var k=0;k<8;k++){var i=(y*128+b*8+k)*4,on=(d[i]*.299+d[i+1]*.587+d[i+2]*.114)>t;if(on!=v)n|=128>>k;d[i]=d[i+1]=d[i+2]=(on!=v)?255:0;d[i+3]=255}o.push('0x'+(n+256).toString(16).slice(1).toUpperCase())}
x.putImageData(g,0,0);c.style.display='block';f.imgcode.value=o.join(', ')}
fi.onchange=function(){var r=fi.files[0];if(!r)return;f.querySelector('#pn').textContent=r.name;if(!f.imgname.value)f.imgname.value=r.name.replace(/\.[^.]*$/,'').replace(/[^\w-]/g,'_').slice(0,30);
var u=URL.createObjectURL(r),i=new Image();i.onload=function(){im=i;go();URL.revokeObjectURL(u)};i.onerror=function(){im=null;f.imgcode.value='';alert('Не удалось открыть картинку');URL.revokeObjectURL(u)};i.src=u};
th.oninput=iv.onchange=go})();</script>)JS");
    o.raw("<input type='text' name='imgname' placeholder='Имя файла (без .h)' required>"
          "<textarea name='imgcode' placeholder='Выберите картинку выше или вставьте байты: 0x3C, 0x00, ... (ровно 1024 байта)' required></textarea>"
          "<button type='submit'>Загрузить картинку</button></form></div>");
    {  // загрузка видео: в 1-битные кадры его превращает браузер
      char b[72];
      snprintf(b, sizeof b, "<script>var FREE=%ld;</script>", (long)LittleFS.totalBytes() - (long)LittleFS.usedBytes());
      o.raw("<div class='card' id='vcard'><h3>Загрузить видео (.hv)</h3>");
      hidden(o, "dir", dir);
      o.raw(b);
      o.raw(R"JS(<style>#vcard label.o{display:flex;align-items:center;gap:10px;font-size:13px;margin-bottom:10px}#vcard label.o>input,#vcard label.o>select{flex:1;width:auto;margin:0}#vcard input[type=range]{padding:0;border:0;background:none;accent-color:var(--acc)}#vcard input[type=checkbox]{flex:none;accent-color:var(--acc)}</style>
<label style='display:block;padding:14px;border:2px dashed var(--acc);border-radius:10px;text-align:center;color:var(--acc);font-weight:600;cursor:pointer;margin:6px 0 12px;position:relative;overflow:hidden'><span id='vn'>&#127916; Выбрать видео</span><input type='file' id='vv' accept='video/*' style='position:absolute;inset:0;width:100%;height:100%;margin:0;padding:0;border:0;opacity:0;cursor:pointer;font-size:16px'></label>
<canvas id='vc' width='128' height='64' style='width:100%;image-rendering:pixelated;background:#000;border-radius:8px;display:none;margin-bottom:8px'></canvas>
<div id='vtw' style='display:none'><input type='range' id='vt' min='0' max='1' step='0.1' value='0' style='width:100%;margin:0 0 4px;padding:0;border:0;background:none;accent-color:var(--acc)'><div style='display:flex;justify-content:space-between;align-items:center;font-size:13px;margin-bottom:10px'><span>Кадр на <b id='vts'>0.0</b> с</span><button type='button' id='vtb' style='width:auto;margin:0;padding:6px 12px'>Начать с этой секунды</button></div></div>
<label class='o'>Кадров в секунду<select id='vf'><option>5</option><option>8</option><option selected>10</option><option>12</option><option>15</option><option>20</option></select></label>
<label class='o'>Кадр<select id='vm'><option value='0'>Вписать (чёрные поля)</option><option value='1'>Заполнить (с обрезкой)</option><option value='2'>Растянуть</option></select></label>
<label class='o'>Точки<select id='vd'><option value='0'>Bayer: стабильно, мало места</option><option value='1'>Floyd-Steinberg: детальнее, больше места</option><option value='2'>Порог: контур, минимум места</option></select></label>
<label class='o'>Яркость<input type='range' id='vb' min='-100' max='100' value='0'></label>
<label class='o'>Контраст<input type='range' id='vk' min='50' max='250' value='120'></label>
<label class='o'>Начало, с<input type='number' id='vs0' min='0' value='0' step='0.5'></label>
<label class='o'>Длина, с (0 = сколько влезет)<input type='number' id='vl' min='0' value='0' step='0.5'></label>
<label class='o'><input type='checkbox' id='vi'>Инвертировать</label>
<input type='text' id='vname' placeholder='Имя файла (без .hv)'>
<button type='button' id='vgo'>Преобразовать и загрузить</button>
<p class='hint' id='vs'></p>
<script>(function(){
var $=function(i){return document.getElementById(i)},v=document.createElement('video'),c=$('vc'),x=c.getContext('2d',{willReadFrequently:true}),U=null,busy=false,pend=false,again=false,B=[0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5];
v.muted=true;v.playsInline=true;v.preload='auto';
function seek(t){return new Promise(function(r){t=Math.max(0,Math.min(t,(v.duration||t)-.001));if(Math.abs(v.currentTime-t)<.001&&v.readyState>=2)return r();v.onseeked=function(){v.onseeked=null;r()};v.currentTime=t})}
function grab(){x.fillStyle='#000';x.fillRect(0,0,128,64);var w=v.videoWidth,h=v.videoHeight,m=+$('vm').value,s=m?Math.max(128/w,64/h):Math.min(128/w,64/h),dw=m==2?128:w*s,dh=m==2?64:h*s;x.imageSmoothingQuality='high';x.drawImage(v,(128-dw)/2,(64-dh)/2,dw,dh);return x.getImageData(0,0,128,64).data}
function pack(p){var g=new Float32Array(8192),br=+$('vb').value,ct=+$('vk').value/100,iv=$('vi').checked,md=+$('vd').value,o=new Uint8Array(1024),i,y,a,k,L,on,e;
for(i=0;i<8192;i++){L=(p[i*4]*.299+p[i*4+1]*.587+p[i*4+2]*.114-128)*ct+128+br;g[i]=L<0?0:L>255?255:L}
for(y=0;y<64;y++)for(a=0;a<128;a++){k=y*128+a;
if(md==0)on=g[k]>(B[(y&3)*4+(a&3)]+.5)*16;
else if(md==1){on=g[k]>127;e=g[k]-(on?255:0);if(a<127)g[k+1]+=e*7/16;if(y<63){if(a>0)g[k+127]+=e*3/16;g[k+128]+=e*5/16;if(a<127)g[k+129]+=e/16}}
else on=g[k]>128;
if(on!=iv)o[(y>>3)*128+a]|=1<<(y&7)}
return o}
function show(o){var g=x.createImageData(128,64),q=g.data,y,a,k,on;for(y=0;y<64;y++)for(a=0;a<128;a++){on=(o[(y>>3)*128+a]>>(y&7))&1;k=(y*128+a)*4;q[k]=q[k+1]=q[k+2]=on?255:0;q[k+3]=255}x.putImageData(g,0,0)}
function enc(cu,pr){var d=new Uint8Array(1024),o=[],i,j,k,n=1024;for(i=0;i<n;i++)d[i]=cu[i]^pr[i];i=0;
while(i<n){j=i;if(d[i]==0){while(j<n&&d[j]==0&&j-i<128)j++;o.push(128|(j-i-1))}
else{while(j<n&&j-i<128&&!(d[j]==0&&j+1<n&&d[j+1]==0))j++;o.push(j-i-1);for(k=i;k<j;k++)o.push(d[k])}
i=j}
return o}
function pv(){if(v.readyState<2||busy)return;if(pend){again=true;return}pend=true;seek(+$('vt').value||0).then(function(){show(pack(grab()));c.style.display='block';pend=false;if(again){again=false;pv()}})}
$('vv').onchange=function(){var f=this.files[0];if(!f)return;$('vn').textContent=f.name;if(!$('vname').value)$('vname').value=f.name.replace(/\.[^.]*$/,'').replace(/[^\w-]/g,'_').slice(0,30);
if(U)URL.revokeObjectURL(U);U=URL.createObjectURL(f);
v.onloadeddata=function(){$('vt').max=Math.floor(v.duration*10)/10;$('vt').value=0;$('vts').textContent='0.0';$('vs0').value=0;$('vtw').style.display='block';$('vs').textContent='Длительность '+v.duration.toFixed(1)+' с, '+v.videoWidth+'x'+v.videoHeight;pv()};
v.onerror=function(){$('vs').textContent='Браузер не смог открыть это видео (попробуйте MP4/H.264)'};v.src=U};
['vm','vd','vb','vk','vi','vs0'].forEach(function(i){$(i).onchange=pv});
['vb','vk'].forEach(function(i){$(i).oninput=pv});
$('vt').oninput=function(){$('vts').textContent=(+this.value).toFixed(1);pv()};
$('vtb').onclick=function(){$('vs0').value=$('vt').value};
$('vs0').onchange=function(){$('vt').value=this.value;$('vts').textContent=(+this.value).toFixed(1);pv()};
$('vgo').onclick=async function(){
if(!v.duration||busy)return;var btn=this,nm=$('vname').value.replace(/[^\w-]/g,'_').slice(0,30);
if(!nm){$('vs').textContent='Введите имя файла';return}
busy=true;btn.disabled=true;
var fps=+$('vf').value,st=+$('vs0').value||0,ln=+$('vl').value||0,T=Math.min(v.duration-st,ln>0?ln:1e9),N=Math.min(65535,Math.floor(T*fps)),cap=FREE-16384,pr=new Uint8Array(1024),parts=[],tot=8,n=0,i,cut=false;
for(i=0;i<N;i++){await seek(st+i/fps);var cu=pack(grab()),r=enc(cu,pr),rec=new Uint8Array(2+r.length);rec[0]=r.length&255;rec[1]=r.length>>8;rec.set(r,2);
if(tot+rec.length>cap){cut=true;break}
parts.push(rec);tot+=rec.length;pr=cu;n++;
if(i%4==0){show(cu);$('vs').textContent='Кадр '+(i+1)+' из '+N+' ('+(tot/1024).toFixed(0)+' КБ)'}}
if(n<1){$('vs').textContent='Нет места или видео слишком короткое';busy=false;btn.disabled=false;return}
var h=new Uint8Array([72,86,49,fps,n&255,n>>8,0,0]),bl=new Blob([h].concat(parts)),d=new FormData();
d.append('dir',document.querySelector('#vcard input[name=dir]').value);d.append('name',nm);d.append('len',bl.size);d.append('v',bl,'v.hv');
$('vs').textContent='Загрузка: '+(bl.size/1024).toFixed(0)+' КБ, '+n+' кадров'+(cut?' (обрезано: не хватило места)':'')+'...';
try{var rs=await fetch('/upload_hv',{method:'POST',body:d});location.href=rs.url}catch(e){$('vs').textContent='Ошибка загрузки';busy=false;btn.disabled=false}
}})();</script>
)JS");
      o.raw("</div>");
    }
    o.raw("<h3>Содержимое папки: "); o.esc(dir); o.raw("</h3>");

    if (strcmp(dir, "/") != 0) { 
      char parent[DIR_BUF];
      strlcpy(parent, dir, sizeof parent);
      parent[strlen(parent) - 1] = 0;
      char *slash = strrchr(parent, '/');
      if (slash) slash[1] = 0;
      o.raw("<div class='item'><a href='/?dir="); o.url(parent); o.raw("'>&#128193; .. (Назад)</a></div>");
    }

    fsx::scanDir(dir, [&](const char *p, File &f) {
      if (!str::safePath(p)) return;
      const char *name = str::baseName(p);
      if (f.isDirectory()) {
        o.raw("<div class='item'><div class='item-hdr'><a href='/?dir="); o.url(p); o.raw("'>&#128193; "); o.esc(name);
        o.raw("</a><form method='POST' action='/rmdir' onsubmit=\"return confirm('Удалить папку и всё её содержимое?')\" style='margin:0;'>");
        hidden(o, "dir", p);
        o.raw("<button class='del' type='submit' style='padding:4px 8px;font-size:12px;width:auto'>Удалить</button></form></div></div>");
      }
      else if (str::endsWith(p, ".h")) {
        itemRow(o, "&#128444; ", name, f.size(), "/edit_img", "Удалить картинку?", p, dir);
      }
      else if (str::endsWith(p, ".hv")) {
        itemRow(o, "&#127916; ", name, f.size(), nullptr, "Удалить видео?", p, dir);
      }
      else {
        char title[cfg::TITLE_LEN];
        fsx::readLine(f, title, sizeof title);
        str::trim(title);
        u8::trimPartial(title);
        itemRow(o, "", title[0] ? title : "Без названия", f.size(), "/edit", "Удалить шпаргалку?", p, dir);
      }
    });
    o.raw("</body></html>");
    o.end();
  }

  void pageEdit() {
    if (!server.hasArg("f")) { redirectHome(); return; }
    String fn = server.arg("f");
    char dir[DIR_BUF];
    argDir(dir);
    if (!str::safePath(fn.c_str()) || !LittleFS.exists(fn.c_str())) { redirectHome(); return; }
    File f = LittleFS.open(fn.c_str(), "r");
    if (!f) { redirectHome(); return; }
    char title[256];
    fsx::readLine(f, title, sizeof title);
    str::trim(title);

    HtmlOut o(server);
    head(o, "Редактирование", false);
    o.raw("<h2>Изменить шпаргалку</h2><script>function sendTxt(f){var d=new FormData();['dir','f','title'].forEach(function(n){var e=f.elements[n];if(e)d.append(n,e.value)});var bl=new Blob([f.elements['content'].value],{type:'text/plain'});d.append('len',bl.size);d.append('content',bl,'c.txt');var b=f.querySelector('button[type=submit]');b.disabled=true;fetch(f.action,{method:'POST',body:d}).then(function(r){location.href=r.url}).catch(function(){b.disabled=false;alert('Ошибка загрузки')});return false}</script><form method='POST' action='/save' enctype='multipart/form-data' onsubmit=\"return sendTxt(this)\">");
    hidden(o, "f", fn.c_str()); hidden(o, "dir", dir);
    o.raw("<input type='text' name='title' value='"); o.esc(title);
    o.raw("' required><textarea name='content'>");
    uint8_t chunk[128];
    int got;
    while ((got = (int)f.read(chunk, sizeof chunk)) > 0) o.escN((const char *)chunk, (size_t)got);
    f.close();
    o.raw("</textarea><button type='submit'>Сохранить</button></form>"
          "<form method='POST' action='/delete' style='margin-top:10px;' onsubmit=\"return confirm('Удалить шпаргалку?')\">");
    hidden(o, "f", fn.c_str()); hidden(o, "dir", dir);
    o.raw("<button class='del' type='submit'>Удалить</button></form><p style='margin-top:16px;'><a href='/?dir=");
    o.url(dir);
    o.raw("'>&larr; Назад</a></p></body></html>");
    o.end();
  }

  // Потоковая приём текста: содержимое пишется прямо в файл кусками, без больших String в памяти
  static constexpr const char *TMP = "/_up.tmp";
  File upFile;
  bool upErr = false;
  size_t upBytes = 0;

  void uploadChunk() {
    HTTPUpload &u = server.upload();
    if (u.status == UPLOAD_FILE_START) {
      if (upFile) upFile.close();
      upErr = false;
      upBytes = 0;
      upFile = LittleFS.open(TMP, "w");
      if (!upFile) { upErr = true; return; }
      String t = server.arg("title");
      t.trim();
      for (size_t i = 0; i < t.length(); i++) {
        char c = t[i];
        if (upFile.write((uint8_t)(c == '\n' || c == '\r' ? ' ' : c)) != 1) upErr = true;
      }
      if (upFile.write((uint8_t)'\n') != 1) upErr = true;
    } else if (u.status == UPLOAD_FILE_WRITE) {
      upBytes += u.currentSize;
      if (upFile && !upErr && upFile.write(u.buf, u.currentSize) != u.currentSize) upErr = true;
    } else if (u.status == UPLOAD_FILE_END) {
      if (upFile) upFile.close();
    } else if (u.status == UPLOAD_FILE_ABORTED) {
      upErr = true;
      if (upFile) upFile.close();
    }
  }

  // Приём не стартовал (пустое содержимое) — создаём временный файл только с заголовком
  bool ensureTmp(const String &title) {
    if (LittleFS.exists(TMP)) return true;
    File f = LittleFS.open(TMP, "w");
    if (!f) return false;
    for (size_t i = 0; i < title.length(); i++) f.write((uint8_t)(title[i] == '\n' || title[i] == '\r' ? ' ' : title[i]));
    f.write((uint8_t)'\n');
    f.close();
    return true;
  }

  void doUpload() {
    char dir[DIR_BUF];
    argDir(dir);
    String title = server.arg("title");
    title.trim();
    if (!title.length()) { LittleFS.remove(TMP); redirect(dir, "empty"); return; }
    if (upFile) upFile.close();
    if (upErr || (size_t)server.arg("len").toInt() != upBytes || !ensureTmp(title)) { LittleFS.remove(TMP); upErr = false; upBytes = 0; redirect(dir, "nospace"); return; }
    upBytes = 0;
    char path[cfg::PATH_LEN * 2];
    newFileName(dir, path, sizeof path);
    if (strlen(path) >= (size_t)cfg::PATH_LEN) { LittleFS.remove(TMP); redirect(dir, "toolong"); return; }
    bool ok = LittleFS.rename(TMP, path);
    if (!ok) LittleFS.remove(TMP);
    hooks.filesChanged();
    redirect(dir, ok ? "ok" : "nospace");
  }

  void doSave() {
    String fn = server.arg("f"), title = server.arg("title");
    char dir[DIR_BUF];
    argDir(dir);
    title.trim();
    if (upFile) upFile.close();
    if (!title.length() || !str::safePath(fn.c_str()) || !LittleFS.exists(fn.c_str())) { LittleFS.remove(TMP); redirect(dir, "empty"); return; }
    if (upErr || (size_t)server.arg("len").toInt() != upBytes || !ensureTmp(title)) { LittleFS.remove(TMP); upErr = false; upBytes = 0; redirect(dir, "nospace"); return; }
    upBytes = 0;
    LittleFS.remove(fn.c_str());
    bool ok = LittleFS.rename(TMP, fn.c_str());
    if (!ok) LittleFS.remove(TMP);
    hooks.filesChanged();
    redirect(dir, ok ? "ok" : "nospace");
  }

  void doDelete() {
    String fn = server.arg("f");
    char dir[DIR_BUF];
    argDir(dir);
    if (str::safePath(fn.c_str())) LittleFS.remove(fn.c_str());
    hooks.filesChanged();
    redirect(dir, "ok");
  }

  void doMkdir() {
    char dir[DIR_BUF];
    argDir(dir);
    String name = server.arg("dirname");
    name.trim();
    if (!name.length() || name.length() > 32 || name.indexOf('/') >= 0 || name.indexOf("..") >= 0 || !str::safeChars(name.c_str())) {
      redirect(dir, "badname");
      return;
    }
    char path[cfg::PATH_LEN * 2];
    snprintf(path, sizeof path, "%s%s", dir, name.c_str());
    if (strlen(path) >= (size_t)cfg::PATH_LEN) { redirect(dir, "toolong"); return; }
    LittleFS.mkdir(path);
    hooks.filesChanged();
    redirect(dir, "ok");
  }

  void doRmdir() {
    String d = server.arg("dir");
    if (!str::safePath(d.c_str()) || d == "/") { redirect("/", "err_rmdir"); return; }
    char parent[DIR_BUF];
    strlcpy(parent, d.c_str(), sizeof parent);
    char *slash = strrchr(parent, '/');
    if (slash) slash[1] = 0;
    bool ok = fsx::removeDirRecursive(d.c_str());
    hooks.filesChanged();
    redirect(parent, ok ? "ok" : "err_rmdir");
  }

  void pageEditImg() {
    if (!server.hasArg("f")) { redirectHome(); return; }
    String fn = server.arg("f");
    char dir[DIR_BUF];
    argDir(dir);
    if (!str::safePath(fn.c_str()) || !LittleFS.exists(fn.c_str())) { redirectHome(); return; }
    File f = LittleFS.open(fn.c_str(), "r");
    if (!f) { redirectHome(); return; }
    size_t n = f.read(imgA, cfg::IMG_BYTES);
    f.close();
    if (n < cfg::IMG_BYTES) memset(imgA + n, 0, cfg::IMG_BYTES - n);
    gfx::fromOled(imgA, imgB);  

    HtmlOut o(server);
    head(o, "Редактирование картинки", false);
    o.raw("<h2>Изменить: "); o.esc(str::baseName(fn.c_str()));
    o.raw("</h2><form method='POST' action='/save_img'>");
    hidden(o, "f", fn.c_str()); hidden(o, "dir", dir);
    o.raw("<textarea name='imgcode' style='min-height:220px'>");
    char h[8];
    for (size_t i = 0; i < cfg::IMG_BYTES; i++) {
      snprintf(h, sizeof h, "0x%02X, ", imgB[i]);
      o.raw(h);
      if ((i + 1) % 16 == 0) o.raw("\n");
    }
    o.raw("</textarea><button type='submit'>Сохранить</button></form>"
          "<form method='POST' action='/delete' style='margin-top:10px;' onsubmit=\"return confirm('Удалить картинку?')\">");
    hidden(o, "f", fn.c_str()); hidden(o, "dir", dir);
    o.raw("<button class='del' type='submit'>Удалить</button></form><p style='margin-top:16px;'><a href='/?dir=");
    o.url(dir);
    o.raw("'>&larr; Назад</a></p></body></html>");
    o.end();
  }

  bool parseImage(const String &code) {
    size_t n = gfx::parseHex(code.c_str(), imgB, cfg::IMG_BYTES);
    if (n != cfg::IMG_BYTES) return false;
    gfx::toOled(imgB, imgA);
    return true;
  }
  // Пишет через временный файл: при ошибке записи старая картинка остаётся целой
  static bool writeBin(const char *path, const uint8_t *data, size_t len) {
    const char *tmp = "/_up.tmp";
    File f = LittleFS.open(tmp, "w");
    if (!f) return false;
    bool ok = f.write(data, len) == len;
    f.close();
    if (ok) { LittleFS.remove(path); ok = LittleFS.rename(tmp, path); }
    if (!ok) LittleFS.remove(tmp);
    return ok;
  }

  void doUploadImg() {
    char dir[DIR_BUF];
    argDir(dir);
    String raw = server.arg("imgname"), code = server.arg("imgcode");
    char name[40];
    size_t k = 0;
    for (size_t i = 0; i < raw.length() && k + 1 < sizeof name; i++) { 
      char c = raw[i];
      if (c != '/' && c != '\\' && c != '.') name[k++] = c;
    }
    name[k] = 0;
    str::trim(name);
    if (!name[0] || strlen(name) > 30 || !str::safeChars(name)) { redirect(dir, "imgname"); return; }
    if (!parseImage(code)) { redirect(dir, "imgsize"); return; }
    if (!fsx::hasSpace((long)cfg::IMG_BYTES + 8)) { redirect(dir, "nospace"); return; }
    char path[cfg::PATH_LEN * 2];
    snprintf(path, sizeof path, "%s%s.h", dir, name);
    for (int n = 2; LittleFS.exists(path) && n < 1000; n++) snprintf(path, sizeof path, "%s%s_%d.h", dir, name, n);  // не затираем чужую картинку
    if (LittleFS.exists(path)) { redirect(dir, "imgname"); return; }
    if (strlen(path) >= (size_t)cfg::PATH_LEN) { redirect(dir, "toolong"); return; }
    bool ok = writeBin(path, imgA, cfg::IMG_BYTES);
    hooks.filesChanged();
    redirect(dir, ok ? "ok" : "nospace");
  }

  // видео .hv: двоичный файл пишется потоком прямо во временный файл (поля dir, name, len идут в форме раньше файла)
  void hvChunk() {
    HTTPUpload &u = server.upload();
    if (u.status == UPLOAD_FILE_START) {
      if (upFile) upFile.close();
      upErr = false;
      upBytes = 0;
      const long len = server.arg("len").toInt();
      if (len < 16 || !fsx::hasSpace(len + 4096)) { upErr = true; return; }
      upFile = LittleFS.open(TMP, "w");
      if (!upFile) upErr = true;
    } else if (u.status == UPLOAD_FILE_WRITE) {
      upBytes += u.currentSize;
      if (upFile && !upErr && upFile.write(u.buf, u.currentSize) != u.currentSize) upErr = true;
    } else if (u.status == UPLOAD_FILE_END) {
      if (upFile) upFile.close();
    } else if (u.status == UPLOAD_FILE_ABORTED) {
      upErr = true;
      if (upFile) upFile.close();
    }
  }

  void doUploadHv() {
    char dir[DIR_BUF];
    argDir(dir);
    if (upFile) upFile.close();
    const size_t got = upBytes;
    const bool ok = !upErr && (size_t)server.arg("len").toInt() == got && got >= 16;
    upErr = false; upBytes = 0;
    if (!ok) { LittleFS.remove(TMP); redirect(dir, "nospace"); return; }
    uint8_t h[3] = {0, 0, 0};
    File t = LittleFS.open(TMP, "r");
    if (t) { t.read(h, 3); t.close(); }
    if (h[0] != 'H' || h[1] != 'V' || h[2] != '1') { LittleFS.remove(TMP); redirect(dir, "hvbad"); return; }
    String raw = server.arg("name");
    char name[40];
    size_t k = 0;
    for (size_t i = 0; i < raw.length() && k + 1 < sizeof name; i++) {
      char c = raw[i];
      if (c != '/' && c != '\\' && c != '.') name[k++] = c;
    }
    name[k] = 0;
    str::trim(name);
    if (!name[0] || strlen(name) > 30 || !str::safeChars(name)) { LittleFS.remove(TMP); redirect(dir, "imgname"); return; }
    char path[cfg::PATH_LEN * 2];
    snprintf(path, sizeof path, "%s%s.hv", dir, name);
    for (int n = 2; LittleFS.exists(path) && n < 1000; n++) snprintf(path, sizeof path, "%s%s_%d.hv", dir, name, n);
    if (strlen(path) >= (size_t)cfg::PATH_LEN) { LittleFS.remove(TMP); redirect(dir, "toolong"); return; }
    const bool done = LittleFS.rename(TMP, path);
    if (!done) LittleFS.remove(TMP);
    hooks.filesChanged();
    redirect(dir, done ? "ok" : "nospace");
  }

  void doSaveImg() {
    String fn = server.arg("f"), code = server.arg("imgcode");
    char dir[DIR_BUF];
    argDir(dir);
    if (!str::safePath(fn.c_str()) || !LittleFS.exists(fn.c_str())) { redirect(dir, "empty"); return; }
    if (!parseImage(code)) { redirect(dir, "imgsize"); return; }
    bool ok = writeBin(fn.c_str(), imgA, cfg::IMG_BYTES);
    hooks.filesChanged();
    redirect(dir, ok ? "ok" : "nospace");
  }

  // ---------- настройки
  void pageSettings() {
    static const char *const NAMES[9] = {"Синяя", "Черно/Бежевая", "Зеленая", "Фиолетовая", "Голубая",
                                         "Бирюзовая", "Бордовая", "Светлая", "Сепия/Бумага"};
    HtmlOut o(server);
    head(o, "Настройки", true);
    o.raw("<h2>Настройки устройства</h2>");
    message(o, server.arg("msg").c_str());
    char b[112];

    o.raw("<div class='card'><h3>Внешний вид</h3><form method='POST' action='/save_theme'><select name='theme'>");
    for (int i = 0; i < 9; i++) {
      snprintf(b, sizeof b, "<option value='%d'%s>%d. %s</option>", i, i == settings.webTheme ? " selected" : "", i + 1, NAMES[i]);
      o.raw(b);
    }
    o.raw("</select><button type='submit'>Применить тему</button></form></div>");

    o.raw("<div class='card'><h3>Параметры Wi-Fi</h3><form method='POST' action='/save_wifi'>"
          "<label class='hint'>Имя сети (SSID):</label><input type='text' name='ssid' value='");
    o.esc(settings.ssid);
    o.raw("' required><label class='hint'>Пароль (минимум 8 символов или пустой):</label><input type='text' name='pass' value='");
    o.esc(settings.pass);
    o.raw("'><button type='submit'>Сохранить Wi-Fi</button></form></div>");

    o.raw("<div class='card'><h3>Нейросеть (ProxyAPI)</h3><form method='POST' action='/save_ai'>"
          "<label class='hint'>Wi-Fi сеть с интернетом для запросов - имя:</label><input type='text' name='sta_ssid' maxlength='32' value='");
    o.esc(settings.staSsid);
    o.raw("'><label class='hint'>Пароль этой сети:</label><input type='text' name='sta_pass' maxlength='63' value='");
    o.esc(settings.staPass);
    o.raw("'><label class='hint'>API-ключ ProxyAPI:</label><div style='position:relative'>"
          "<input type='password' id='ak' name='api_key' autocomplete='off' style='padding-right:46px' value='");
    o.esc(settings.apiKey);
    o.raw("'><button type='button' style='position:absolute;right:6px;top:8px;width:36px;height:36px;padding:0;background:none;color:var(--txt);font-size:18px;opacity:.5' "
          "onclick='var i=document.getElementById(\"ak\"),h=i.type==\"password\";i.type=h?\"text\":\"password\";this.style.opacity=h?1:.5'>&#128065;</button></div>"
          "<label class='hint'>Модель:</label><input type='text' name='model' maxlength='39' value='");
    o.esc(settings.model);
    o.raw("'><label class='hint'>Свой эндпоинт (полный URL, пусто - ProxyAPI):</label><input type='text' name='endpoint' maxlength='127' placeholder='https://api.openai.com/v1/chat/completions' value='");
    o.esc(settings.endpoint);
    o.raw("'><label class='hint'>Голос: эндпоинт распознавания (пусто - от эндпоинта ИИ или ProxyAPI):</label><input type='text' name='stt_endpoint' maxlength='127' placeholder='https://api.proxyapi.ru/v1/audio/transcriptions' value='");
    o.esc(settings.sttEndpoint);
    o.raw("'><label class='hint'>Голос: модель (пусто - openai/gpt-4o-mini-transcribe):</label><input type='text' name='stt_model' maxlength='39' value='");
    o.esc(settings.sttModel);
    o.raw("'><label class='hint'>Список моделей (по одной в строке, до 12):</label><textarea name='models' rows='5' maxlength='480' style='width:100%;box-sizing:border-box;font:inherit'>");
    for (int i = 0; i < settings.nModels; i++) { o.esc(settings.models[i]); o.raw("\n"); }
    o.raw("</textarea><button type='submit'>Сохранить</button><p class='hint'>");
    o.raw(settings.aiReady() ? "Готово: в калькуляторе введите 3333." : "Не готово: нужны имя сети и API-ключ.");
    o.raw("</p></form></div>");

    o.raw("<div class='card'><h3>Заготовки запросов для ИИ</h3><form method='POST' action='/save_presets'>"
          "<p class='hint'>Быстрые фразы для чата ИИ: на клавиатуре клавиша со звездой. По одной в строке, до 12.</p>"
          "<textarea name='presets' rows='7' maxlength='800' style='width:100%;box-sizing:border-box;font:inherit'>");
    for (int i = 0; i < settings.nPresets; i++) { o.esc(settings.presets[i]); o.raw("\n"); }
    o.raw("</textarea><button type='submit'>Сохранить</button></form></div>");

    o.raw("<div class='card'><h3>Режим левши</h3><form method='POST' action='/save_lefty'>"
          "<label class='toggle-label'><span>Поворот экрана на 180&deg;</span><input type='checkbox' name='lefty' value='1'");
    if (settings.leftHanded) o.raw(" checked");
    o.raw("></label><br><button type='submit'>Применить</button></form></div>");

    o.raw("<div class='card'><h3>Продолжить чтение</h3><form method='POST' action='/save_resume'>"
          "<label class='toggle-label'><span>После включения открыть тот же файл на той же странице</span><input type='checkbox' name='resume' value='1'");
    if (settings.resume) o.raw(" checked");
    o.raw("></label><br><button type='submit'>Применить</button></form></div>");

    o.raw("<div class='card'><h3>Калибровка заряда</h3><form method='POST' action='/save_batcal'>"
          "<p class='hint'>1) Нажмите «Сбросить»: устройство покажет исходное напряжение. 2) Для трёх разных уровней заряда запишите напряжение по мультиметру и то, что показывает раздел «Напряжение» на устройстве. 3) Введите шесть значений ниже.</p>"
          "<div class='row'><div><label class='hint'>Мультиметр, В</label>");
    {
      char b[112], v[12];
      for (int i = 0; i < 3; i++) {
        v[0] = 0;
        if (settings.calOn) snprintf(v, sizeof v, "%.2f", settings.calTrue[i]);
        snprintf(b, sizeof b, "<input type='number' step='0.01' min='2.5' max='4.6' name='t%d' value='%s' required>", i, v);
        o.raw(b);
      }
      o.raw("</div><div><label class='hint'>Устройство, В</label>");
      for (int i = 0; i < 3; i++) {
        v[0] = 0;
        if (settings.calOn) snprintf(v, sizeof v, "%.2f", settings.calDev[i]);
        snprintf(b, sizeof b, "<input type='number' step='0.01' min='2.5' max='4.6' name='d%d' value='%s' required>", i, v);
        o.raw(b);
      }
    }
    o.raw("</div></div><button type='submit'>Сохранить калибровку</button></form>"
          "<form method='POST' action='/reset_batcal' style='margin-top:10px'><button class='del' type='submit'>Сбросить</button></form></div>");

    o.raw("<div class='card'><h3>Спящий режим</h3><form method='POST' action='/save_sleep'>"
          "<label class='toggle-label'><span>Включить автозасыпание</span><input type='checkbox' name='sleep_en' value='1'");
    if (settings.sleepEnabled) o.raw(" checked");
    o.raw("></label><br><div class='row'><div><label class='hint'>Минуты</label>"
          "<input type='number' name='min' min='0' max='60' value='");
    o.num(settings.sleepMin);
    o.raw("'></div><div><label class='hint'>Секунды</label>"
          "<input type='number' name='sec' min='0' max='59' value='");
    o.num(settings.sleepSec);
    o.raw("'></div></div><button type='submit'>Сохранить</button></form></div>");

    o.raw("<div class='card'><h3>Суфлёр</h3><form method='POST' action='/save_prompt'>"
          "<label class='hint'>Секунд на строку (от 0.05 до 60, шаг 0.01)</label>"
          "<input type='number' name='speed' min='0.05' max='60' step='0.01' value='");
    snprintf(b, sizeof b, "%d.%02d", settings.promptCs / 100, settings.promptCs % 100);
    o.raw(b);
    o.raw("'><button type='submit'>Сохранить</button></form></div></body></html>");
    o.end();
  }

  void doSaveWifi() {
    String s = server.arg("ssid"), p = server.arg("pass");
    s.trim();
    if (s.length() < 1 || s.length() > 32 || (p.length() > 0 && (p.length() < 8 || p.length() > 63))) {
      redirectSettings("wifierr");
      return;
    }
    strlcpy(settings.ssid, s.c_str(), sizeof settings.ssid);  
    strlcpy(settings.pass, p.c_str(), sizeof settings.pass);
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSaveAi() {
    String s = server.arg("sta_ssid"), p = server.arg("sta_pass"), k = server.arg("api_key"), m = server.arg("model");
    s.trim(); k.trim(); m.trim();
    bool ok = s.length() <= 32 && p.length() <= 63 && k.length() <= 127 && m.length() <= 39;
    for (size_t i = 0; ok && i < k.length(); i++) ok = (uint8_t)k[i] > 0x20 && (uint8_t)k[i] < 0x7F;
    for (size_t i = 0; ok && i < m.length(); i++) ok = isalnum((uint8_t)m[i]) || strchr("._:/-", m[i]);
    for (size_t i = 0; ok && i < s.length(); i++) ok = (uint8_t)s[i] >= 0x20;
    String ep = server.arg("endpoint");
    ep.trim();
    if (ep.length()) ok = ok && ep.length() <= 127 && (ep.startsWith("http://") || ep.startsWith("https://"));
    for (size_t i = 0; ok && i < ep.length(); i++) ok = (uint8_t)ep[i] > 0x20 && (uint8_t)ep[i] < 0x7F;
    String se = server.arg("stt_endpoint"), sm = server.arg("stt_model");
    se.trim(); sm.trim();
    if (se.length()) ok = ok && se.length() <= 127 && (se.startsWith("http://") || se.startsWith("https://"));
    ok = ok && sm.length() <= 39;
    for (size_t i = 0; ok && i < se.length(); i++) ok = (uint8_t)se[i] > 0x20 && (uint8_t)se[i] < 0x7F;
    for (size_t i = 0; ok && i < sm.length(); i++) ok = (uint8_t)sm[i] > 0x20 && (uint8_t)sm[i] < 0x7F;
    if (!ok) { redirectSettings("aierr"); return; }
    strlcpy(settings.staSsid, s.c_str(), sizeof settings.staSsid);
    strlcpy(settings.staPass, p.c_str(), sizeof settings.staPass);
    strlcpy(settings.endpoint, ep.c_str(), sizeof settings.endpoint);
    strlcpy(settings.sttEndpoint, se.c_str(), sizeof settings.sttEndpoint);
    strlcpy(settings.sttModel, sm.c_str(), sizeof settings.sttModel);
    if (k.length()) strlcpy(settings.apiKey, k.c_str(), sizeof settings.apiKey);  // пусто - оставить прежний
    strlcpy(settings.model, m.length() ? m.c_str() : "openai/gpt-4o-mini", sizeof settings.model);
    String ml = server.arg("models");
    if (ml.length()) {  // список заменяется целиком; активная модель всегда остаётся в нём
      settings.nModels = 0;
      for (int st = 0; st <= (int)ml.length() && settings.nModels < cfg::MODEL_MAX;) {
        int e = ml.indexOf('\n', st);
        if (e < 0) e = ml.length();
        String line = ml.substring(st, e);
        line.trim();
        if (line.length()) settings.addModel(line.c_str());
        st = e + 1;
      }
    }
    if (!cat::find(settings.model)) settings.addModel(settings.model);
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSaveLefty() {
    settings.leftHanded = server.hasArg("lefty");
    settings.touch(millis());
    hooks.displayChanged();
    redirectSettings("saved");
  }
  void doSaveResume() {
    settings.resume = server.hasArg("resume");
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSaveBatCal() {
    float d[3], t[3];
    for (int i = 0; i < 3; i++) {
      String a = server.arg(String("d") + i), b = server.arg(String("t") + i);
      a.replace(',', '.'); b.replace(',', '.');
      d[i] = a.toFloat(); t[i] = b.toFloat();
    }
    if (!settings.setCal(d, t)) { redirectSettings("calbad"); return; }
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doResetBatCal() {
    settings.clearCal();
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSavePresets() {  // заготовки заменяются целиком (пустое поле - список очищается)
    String pl = server.arg("presets");
    settings.nPresets = 0;
    for (int st = 0; st <= (int)pl.length() && settings.nPresets < cfg::PRESET_MAX;) {
      int e = pl.indexOf('\n', st);
      if (e < 0) e = pl.length();
      String line = pl.substring(st, e);
      line.trim();
      if (line.length()) settings.addPreset(line.c_str());
      st = e + 1;
    }
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSaveSleep() {
    settings.sleepEnabled = server.hasArg("sleep_en");
    settings.sleepMin = constrain((int)server.arg("min").toInt(), 0, 60);
    settings.sleepSec = constrain((int)server.arg("sec").toInt(), 0, 59);
    settings.touch(millis());
    hooks.sleepChanged();
    redirectSettings("saved");
  }
  void doSavePrompt() {
    String v = server.arg("speed");
    v.replace(',', '.');
    float sec = v.toFloat();
    if (!(sec >= 0.05f)) sec = 0.05f;  // заодно ловит NaN и пустое значение
    if (sec > 60.0f) sec = 60.0f;
    settings.promptCs = constrain((int)lroundf(sec * 100.0f), 5, 6000);
    settings.touch(millis());
    redirectSettings("saved");
  }
  void doSaveTheme() {
    if (server.hasArg("theme")) {
      settings.webTheme = constrain((int)server.arg("theme").toInt(), 0, 8);
      settings.touch(millis());
    }
    redirectSettings("saved");
  }
};

class FlappyBird {
 public:
  int best = 0;
  void reset() {
    st = READY; y = 24; vy = 0; score = 0; fr = 0; gnd = 0; last = 0;
    for (int i = 0; i < 3; i++) { p[i].x = 150 + i * PITCH; p[i].gap = random(GMIN, GMAX + 1); p[i].passed = false; }
  }
  void flap() {
    if (st == READY) { st = PLAY; vy = FLAP; }
    else if (st == PLAY) vy = FLAP;
    else if (st == PAUSE) st = PLAY;
    else if (st == DEAD && millis() - deadAt > 600) reset();
  }
  void pause() { if (st == PLAY) st = PAUSE; else if (st == PAUSE) st = PLAY; }

  bool tick(uint32_t now) {
    if (st == PAUSE || st == DEAD || now - last < STEP_MS) return false;
    last = now;
    fr++;
    if (st == READY) { y = 24 + 2.5f * sinf(fr * 0.2f); gnd += SPD; return true; }
    vy += G; if (vy > VMAX) vy = VMAX;
    y += vy;
    if (y < 0) { y = 0; if (vy < 0) vy = 0; }
    if (st == PLAY) {
      gnd += SPD;
      int bx0 = BX + 1, bx1 = BX + BW - 2, by0 = (int)y + 1, by1 = (int)y + BH - 2;
      for (int i = 0; i < 3; i++) {
        Pipe &q = p[i];
        q.x -= SPD;
        if (q.x + PW < 0) { q.x += 3 * PITCH; q.gap = random(GMIN, GMAX + 1); q.passed = false; }
        int px0 = (int)q.x, px1 = px0 + PW - 1;
        if (bx1 >= px0 && bx0 <= px1 && (by0 < q.gap || by1 >= q.gap + GAP)) st = DYING;
        if (!q.passed && q.x + PW < BX) { q.passed = true; score++; }
      }
    }
    if ((int)y + BH >= GY) { y = GY - BH; st = DEAD; deadAt = now; if (score > best) best = score; }
    return true;
  }

  void draw(Oled &o) {
    for (int i = 0; i < 3; i++) {
      int x = (int)p[i].x, gt = p[i].gap, gb = p[i].gap + GAP;
      box(o, x + 2, 0, x + PW - 3, gt - CAPH - 1, OLED_FILL);
      box(o, x + 5, 0, x + 5, gt - CAPH - 1, OLED_CLEAR);
      box(o, x, gt - CAPH, x + PW - 1, gt - 1, OLED_FILL);
      box(o, x + 3, gt - CAPH + 1, x + 3, gt - 2, OLED_CLEAR);
      box(o, x, gb, x + PW - 1, gb + CAPH - 1, OLED_FILL);
      box(o, x + 3, gb + 1, x + 3, gb + CAPH - 2, OLED_CLEAR);
      box(o, x + 2, gb + CAPH, x + PW - 3, GY - 1, OLED_FILL);
      box(o, x + 5, gb + CAPH, x + 5, GY - 1, OLED_CLEAR);
    }
    box(o, 0, GY, 127, GY, OLED_FILL);
    int off = (int)gnd;
    for (int yy = GY + 2; yy < 64; yy++)
      for (int x = 0; x < 128; x++)
        if ((((x + off) >> 2) + ((yy - GY) >> 1)) & 1) o.drawPixel(x, yy, 1);
    // птичка
    static const char *const BIRD[BH] = {
      "...#####....", "..#.....##..", ".#......#.#.", ".#......##..",
      ".#.....#####", ".#.....#...#", "..#.....####", "...#####...."};
    int by = (int)y;
    for (int r = 0; r < BH; r++)
      for (int c = 0; c < BW; c++) o.drawPixel(BX + c, by + r, BIRD[r][c] == '#');
    static const uint8_t WY[4] = {1, 3, 5, 3};
    int wy = (st == PLAY || st == READY) ? WY[(fr >> 1) & 3] : 5;
    box(o, BX + 3, by + wy, BX + 6, by + wy + 1, OLED_FILL);
    // счёт
    if (st != DEAD) {
      char b[8]; snprintf(b, sizeof b, "%d", score);
      int w = strlen(b) * 12;
      box(o, 0, 0, w + 3, 17, OLED_CLEAR);
      o.setTextSize(2); o.setCursor(2, 2); o.print(b); o.setTextSize(1);
    }
    char b[24];
    if (st == READY) {
      box(o, 33, 36, 94, 47, OLED_CLEAR);
      o.setCursor(37, 38); o.print("GET READY!");
    } else if (st == PAUSE) {
      box(o, 41, 28, 86, 40, OLED_CLEAR); box(o, 41, 28, 86, 40, OLED_STROKE);
      o.setCursor(49, 31); o.print("PAUSE");
    } else if (st == DEAD) {
      box(o, 20, 8 ,105, 53, OLED_CLEAR); box(o, 20, 8, 105, 53, OLED_STROKE);
      auto ctr = [&](int yy, const char *t){
        o.setCursor((128-(int)strlen(t) * 6) / 2, yy);
        o.print(t);
      };
      ctr(12, "GAME OVER");
      box(o, 28, 22, 99, 22, OLED_FILL);
      snprintf(b, sizeof b, "Score: %d", score); ctr(30, b);
      snprintf(b, sizeof b, "Best: %d", best); ctr(40, b);
    }
  }

 private:
  enum St { READY, PLAY, PAUSE, DYING, DEAD };
  enum { GY = 56, BX = 28, BW = 12, BH = 8, PW = 18, CAPH = 6, GAP = 26, PITCH = 64, GMIN = 12, GMAX = 22 };
  static constexpr float G = 0.28f, FLAP = -3.2f, VMAX = 4.5f, SPD = 1.5f;
  static constexpr uint32_t STEP_MS = 33;
  struct Pipe { float x; int gap; bool passed; };
  Pipe p[3];
  St st = READY;
  float y = 24, vy = 0, gnd = 0;
  int score = 0, fr = 0;
  uint32_t last = 0, deadAt = 0;
  static void box(Oled &o, int x0, int y0, int x1, int y1, uint8_t f) {
    if (x1 < 0 || x0 > 127 || y1 < 0 || y0 > 63 || x1 < x0 || y1 < y0) return;
    ro_rect(o, x0 < 0 ? 0 : x0, y0 < 0 ? 0 : y0, x1 > 127 ? 127 : x1, y1 > 63 ? 63 : y1, f);
  }
};

class Tetris {
 public:
  int best = 0;
  void reset() {
    // каждая игра - новая последовательность: аппаратный генератор + время + счётчик запусков
    static uint32_t runs = 0;
    rng = esp_random() ^ (micros() * 2654435761u) ^ (millis() << 7) ^ (++runs * 0x9E3779B9u);
    if (!rng) rng = 0x1234567;
    for (int i = 0; i < 8; i++) nextRand();
    memset(rows, 0, sizeof rows);
    score = 0; lines = 0; level = 1; over = false;
    bagPos = 7;
    nextType = takeFromBag();
    spawn();
    last = millis();
  }
  bool tick(uint32_t now) {
    if (over || now - last < (uint32_t)interval()) return false;
    last = now;
    if (!collides(px, py + 1, rot)) py++;
    else lockPiece();
    return true;
  }
  void move(int dir, uint32_t now) {
    lastMoved = false;
    lastDir = dir;
    lastMoveAt = now;
    if (over) return;
    if (!collides(px + dir, py, rot)) { px += dir; lastMoved = true; }
  }
  // ОК: поворот (в конце игры - новая игра)
  void rotate() {
    if (over) { if (millis() - overAt > 500) reset(); return; }
    int nr = (rot + 1) & 3;
    static const int KICK[5] = {0, -1, 1, -2, 2};
    for (int k : KICK) if (!collides(px + k, py, nr)) { px += k; rot = nr; return; }
  }

  // обе кнопки вместе: если одна из них только что сдвинула фигуру - отменяем сдвиг (ускорение включает флаг fast)
  void chordStart(uint32_t now) {
    if (over) return;
    if (lastMoved && now - lastMoveAt < 160) { px -= lastDir; lastMoved = false; }
  }
  bool fast = false;  // пока обе кнопки зажаты, фигура падает в 3 раза быстрее

  // Экран повёрнут влево на 90°: фигуры падают слева направо (к кнопкам), игровое "вправо" - вверх по экрану
  void draw(Oled &oled) const {
    ro_rect(oled, X0 - 2, Y0 - 2, X0 + H * CELL, Y0 + W * CELL, OLED_STROKE);
    for (int v = 0; v < H; v++)
      for (int u = 0; u < W; u++)
        if (rows[v] & (1u << u)) cell(oled, u, v);
    if (!over) {
      uint16_t m = SHAPES[type][rot];
      for (int i = 0; i < 16; i++) {
        if (!(m & (0x8000 >> i))) continue;
        int cu = px + (i & 3), cv = py + (i >> 2);
        if (cv >= 0) cell(oled, cu, cv);
      }
    } else {
      drawScore(oled);
    }
  }

 private:
  enum { W = 10, H = 20, CELL = 6, X0 = 5, Y0 = 2 };
  static const uint16_t SHAPES[7][4];
  uint16_t rows[H] = {};
  int px = 3, py = 0, rot = 0, type = 0, nextType = 0;
  int score = 0, lines = 0, level = 1, lastDir = 0, bagPos = 7;
  bool over = false, lastMoved = false;
  uint32_t overAt = 0, last = 0, lastMoveAt = 0, rng = 1;
  uint8_t bag[7] = {};

  int interval() const { int v = 700 - (level - 1) * 60; if (v < 90) v = 90; return fast ? (v / 4 < 25 ? 25 : v / 4) : v; }

  uint32_t nextRand() {  // xorshift32, засеивается в reset()
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
  }
  int takeFromBag() {  // "мешок" из 7 фигур: без длинных серий одинаковых
    if (bagPos >= 7) {
      for (int i = 0; i < 7; i++) bag[i] = (uint8_t)i;
      for (int i = 6; i > 0; i--) { int j = (int)(nextRand() % (uint32_t)(i + 1)); uint8_t t = bag[i]; bag[i] = bag[j]; bag[j] = t; }
      bagPos = 0;
    }
    return bag[bagPos++];
  }
  void spawn() {
    type = nextType;
    nextType = takeFromBag();
    rot = 0; px = 3; py = 0;
    if (collides(px, py, rot)) { over = true; overAt = millis(); }
  }
  bool collides(int x, int y, int r) const {
    uint16_t m = SHAPES[type][r];
    for (int i = 0; i < 16; i++) {
      if (!(m & (0x8000 >> i))) continue;
      int cx = x + (i & 3), cy = y + (i >> 2);
      if (cx < 0 || cx >= W || cy >= H) return true;
      if (cy >= 0 && (rows[cy] & (1u << cx))) return true;
    }
    return false;
  }
  void lockPiece() {
    uint16_t m = SHAPES[type][rot];
    for (int i = 0; i < 16; i++) {
      if (!(m & (0x8000 >> i))) continue;
      int cx = px + (i & 3), cy = py + (i >> 2);
      if (cy >= 0) rows[cy] |= (uint16_t)(1u << cx);
    }
    const uint16_t FULL = (1u << W) - 1;
    int cleared = 0;
    for (int y = H - 1; y >= 0;) {
      if (rows[y] == FULL) {
        for (int k = y; k > 0; k--) rows[k] = rows[k - 1];
        rows[0] = 0;
        cleared++;
      } else y--;
    }
    if (cleared) {
      static const int PTS[5] = {0, 100, 300, 500, 800};
      score += PTS[cleared] * level;
      lines += cleared;
      level = lines / 10 + 1;
    }
    if (score > best) best = score;
    spawn();
  }
  // кубик 5x5 с зазором в 1 px и квадратным вырезом по центру; u - столбец поля, v - ряд (сверху вниз)
  static void cell(Oled &o, int u, int v) {
    int sx = X0 + v * CELL, sy = Y0 + (W - 1 - u) * CELL;
    ro_rect(o, sx, sy, sx + 4, sy + 4, OLED_FILL);
    ro_rect(o, sx + 1, sy + 1, sx + 3, sy + 3, OLED_CLEAR);  // квадратный вырез 3x3
  }

  // Конец игры: рамка со счётом, цифры повёрнуты так же, как поле (3x5 пикселей, масштаб 2)
  void drawScore(Oled &oled) const {
    static const uint8_t DIG[10][5] = {{7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
                                       {7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7}};
    char b[12];
    snprintf(b, sizeof b, "%d", score);
    int n = (int)strlen(b), S = 2;
    int len = (4 * n - 1) * S;                 // длина строки цифр (вдоль экрана снизу вверх)
    int x0 = 64 - 5 * S / 2, yBottom = 32 + len / 2;
    ro_rect(oled, x0 - 4, 32 - len / 2 - 4, x0 + 5 * S + 3, yBottom + 3, OLED_CLEAR);
    ro_rect(oled, x0 - 4, 32 - len / 2 - 4, x0 + 5 * S + 3, yBottom + 3, OLED_STROKE);
    for (int d = 0; d < n; d++)
      for (int gv = 0; gv < 5; gv++)
        for (int gu = 0; gu < 3; gu++)
          if (DIG[b[d] - '0'][gv] & (4 >> gu)) {
            int sx = x0 + gv * S, sy = yBottom - (d * 4 + gu + 1) * S;
            ro_rect(oled, sx, sy, sx + S - 1, sy + S - 1, OLED_FILL);
          }
  }
};

// I, O, T, S, Z, J, L: по 4 поворота, матрица 4x4 в 16 битах (старший бит - левый верхний угол)
const uint16_t Tetris::SHAPES[7][4] = {
  {0x0F00, 0x2222, 0x00F0, 0x4444},
  {0x6600, 0x6600, 0x6600, 0x6600},
  {0x4E00, 0x4640, 0x0E40, 0x4C40},
  {0x6C00, 0x4620, 0x06C0, 0x8C40},
  {0xC600, 0x2640, 0x0C60, 0x4C80},
  {0x8E00, 0x6440, 0x0E20, 0x44C0},
  {0x2E00, 0x4460, 0x0E80, 0xC440},
};

namespace mspr {
const uint8_t TL[9][5] = {{0,0,0,0,0},{0x1F,0x15,0x0A,0x15,0x0A},{0x1E,0x1E,0x00,0x0F,0x0F},{0x1F,0x11,0x15,0x11,0x1F},
  {0x1F,0x11,0x11,0x11,0x1F},{0x1F,0x1F,0x1B,0x1F,0x1F},{0x1D,0x1D,0x1D,0x1D,0x1D},{0x1F,0x1F,0x15,0x1F,0x1F},{0x1F,0x11,0x15,0x11,0x1F}};
const uint8_t MS[5] = {0x0E,0x0F,0x0E,0x1F,0x1B};
const uint8_t MB[10] = {0x0E,0x0F,0x0E,0x0E,0x1F,0x1F,0x0E,0x0E,0x1B,0x1B};
const uint8_t GO[5] = {0x0E,0x1F,0x15,0x0E,0x1B};
const uint8_t SQ[2] = {0x0E,0x1F};
const uint8_t KO[6] = {0x0C,0x0E,0x0C,0x1F,0x1F,0x0A};
const uint8_t SH[3] = {0x0E,0x1F,0x1F};
const uint8_t MU[5] = {0x0E,0x1F,0x15,0x0E,0x0E};
const uint8_t DG[10][5] = {{7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},{7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7}};
}

// Super Mario Bros, уровень 1-1. Тайл 5 px (16 px оригинала), физика в тайлах/кадр при 60 Гц.
// ▲ = влево, ▼ = вправо, ОК = прыжок (держать - выше), ОК 1 с = выход
class Mario {
 public:
  int best = 0;
  bool inL = false, inR = false, inA = false;
  void start() { score = 0; coins = 0; lives = 3; load(); }
  void jump() {
    if (st == OVER || st == WIN) { if (millis() - endAt > 700) start(); }
    else jumpReq = 6;
  }
  bool tick(uint32_t now) {
    if (now - last < 33) return false;
    acc += now - last; last = now;
    for (int n = 0; acc >= 16 && n < 4; n++, acc -= 16) step();
    if (acc > 16) acc = 0;
    if (score > best) best = score;
    return true;
  }
  void draw(Oled &o) const {
    using namespace mspr;
    int cam = (int)(camX * T);
    for (int c = cam / T; c <= cam / T + 26 && c < COLS; c++)
      for (int r = 0; r < ROWS; r++) if (map[c][r]) spr(o, c * T - cam, OY + r * T, TL[map[c][r]], 5, false);
    int px = FLAGX * T - cam;
    if (px > -8 && px < 128) {
      ro_rect(o, px, OY + T, px, OY + (G - 1) * T - 1, OLED_FILL);
      int fy = OY + (int)(flagY * T);
      for (int k = 0; k < 5; k++) ro_rect(o, px - 5 + k, fy + k, px - 1, fy + k, OLED_FILL);
    }
    int cx = 202 * T - cam;
    if (cx > -30 && cx < 128) {
      ro_rect(o, cx, OY + 6 * T, cx + 5 * T - 1, OY + G * T - 1, OLED_STROKE);
      ro_rect(o, cx + 2 * T, OY + 8 * T, cx + 3 * T - 1, OY + G * T - 1, OLED_STROKE);
      ro_rect(o, cx, OY + 5 * T + 2, cx + 1, OY + 6 * T, OLED_FILL);
      ro_rect(o, cx + 5 * T - 2, OY + 5 * T + 2, cx + 5 * T - 1, OY + 6 * T, OLED_FILL);
    }
    for (const auto &e : en) if (e.al && e.on) {
      int sx = (int)((e.x - 0.5f) * T) - cam, sy = OY + (int)(e.y * T + 0.5f);
      if (e.type == 0) { if (e.t) spr(o, sx, sy - 2, SQ, 2, false); else spr(o, sx, sy - 5, GO, 5, (frame >> 3) & 1); }
      else if (e.type == 1) spr(o, sx, sy - 6, KO, 6, e.vx > 0);
      else if (e.type == 2) spr(o, sx, sy - 3, SH, 3, false);
      else spr(o, sx, sy - 5, MU, 5, false);
    }
    for (const auto &f : fx) if (f.t) { int a = (int)(f.x * T) - cam, b = OY + (int)(f.y * T); ro_rect(o, a - 1, b - 1, a + 1, b + 1, OLED_STROKE); }
    if (st != WIN && !(inv && (frame & 2))) {
      uint8_t m[10]; int n = big ? 10 : 5;
      memcpy(m, big ? MB : MS, n);
      m[n - 1] = !ground ? 0x11 : (fabsf(vx) > 0.01f && ((int)(x * 6) & 1)) ? 0x0A : 0x1B;
      spr(o, (int)((x - 0.5f) * T) - cam, OY + (int)(y * T + 0.5f) - n, m, n, !face);
    }
    num(o, 0, score, 6);
    ro_rect(o, 30, 1, 32, 3, OLED_STROKE); num(o, 36, coins, 2);
    o.drawPixel(60, 1, 1); o.drawPixel(62, 1, 1); o.drawPixel(61, 2, 1); o.drawPixel(60, 3, 1); o.drawPixel(62, 3, 1); num(o, 65, lives, 1);
    num(o, 108, timeLeft, 3);
    if (st == OVER || st == WIN) {
      ro_rect(o, 22, 20, 105, 43, OLED_CLEAR); ro_rect(o, 22, 20, 105, 43, OLED_STROKE);
      ro_cur(o, st == OVER ? 40 : 28, 3); o.print(st == OVER ? "GAME OVER" : "COURSE CLEAR");
      ro_cur(o, 46, 4); o.print(score);
    }
  }

 private:
  enum { COLS = 212, ROWS = 12, T = 5, OY = 4, G = 10, FLAGX = 198, MAXE = 24 };
  enum St { PLAY, DIE, FLAG, WALK, OVER, WIN };
  static constexpr float HW = 0.375f, VMAX = 0.0977f;
  struct En { float x, y, vx, vy; uint8_t type, t, k; bool al, on; };  // type: 0 гумба, 1 купа, 2 панцирь, 3 гриб
  struct Fx { float x, y; uint8_t t; };
  uint8_t map[COLS][ROWS];
  En en[MAXE];
  Fx fx[4];
  St st = PLAY;
  float x = 3.5f, y = G, vx = 0, vy = 0, camX = 0, flagY = 1.5f;
  int score = 0, coins = 0, lives = 3, timeLeft = 400, jumpReq = 0, dieT = 0;
  uint8_t inv = 0;
  uint32_t frame = 0, last = 0, acc = 0, endAt = 0;
  bool big = false, ground = true, face = true;

  bool sol(int c, int r) const {
    if (c < 0 || c >= COLS) return true;
    if (r < 0 || r >= ROWS) return false;
    return map[c][r] != 0;
  }
  bool hit(float nx, float ny, float h) const {
    int c0 = floorf(nx - HW), c1 = floorf(nx + HW), r0 = floorf(ny - h + 0.02f), r1 = floorf(ny - 0.02f);
    for (int c = c0; c <= c1; c++) for (int r = r0; r <= r1; r++) if (sol(c, r)) return true;
    return false;
  }
  static void spr(Oled &o, int sx, int sy, const uint8_t *rw, int n, bool flip) {
    for (int j = 0; j < n; j++) for (int i = 0; i < 5; i++)
      if (rw[j] & (1 << (flip ? i : 4 - i))) {
        int a = sx + i, b = sy + j;
        if (a >= 0 && a < 128 && b >= 0 && b < 64) o.drawPixel(a, b, 1);
      }
  }
  static void num(Oled &o, int x0, int v, int n) {
    if (v < 0) v = 0;
    for (int i = n - 1; i >= 0; i--, v /= 10)
      for (int gv = 0; gv < 5; gv++) for (int gu = 0; gu < 3; gu++)
        if (mspr::DG[v % 10][gv] & (4 >> gu)) o.drawPixel(x0 + i * 4 + gu, gv, 1);
  }

  void load() {
    memset(map, 0, sizeof map); memset(en, 0, sizeof en); memset(fx, 0, sizeof fx);
    static const uint8_t PIT[] = {69, 70, 86, 87, 88, 153, 154};
    for (int c = 0; c < COLS; c++) {
      bool p = false;
      for (uint8_t q : PIT) p |= (q == c);
      if (!p) map[c][G] = map[c][G + 1] = 1;
    }
    auto B = [&](int c, int r, uint8_t t) { map[c][r] = t; };
    auto stair = [&](int c0, int n, int dir) { for (int i = 0; i < n; i++) for (int k = 1; k <= (dir > 0 ? i + 1 : n - i); k++) map[c0 + i][G - k] = 5; };
    auto pipe = [&](int c, int h) { for (int k = 1; k <= h; k++) map[c][G - k] = map[c + 1][G - k] = (k == h ? 7 : 6); };
    B(16, 6, 3); B(20, 6, 2); B(21, 6, 8); B(22, 6, 2); B(23, 6, 3); B(24, 6, 2); B(22, 2, 3);
    pipe(28, 2); pipe(38, 3); pipe(46, 4); pipe(57, 4);
    B(77, 6, 2); B(78, 6, 8); B(79, 6, 2);
    for (int c = 80; c < 88; c++) B(c, 2, 2);
    for (int c = 91; c < 94; c++) B(c, 2, 2);
    B(94, 2, 3); B(94, 6, 2); B(100, 6, 2); B(101, 6, 2);
    B(106, 6, 3); B(109, 6, 3); B(112, 6, 3); B(109, 2, 8);
    B(118, 6, 2); for (int c = 121; c < 124; c++) B(c, 2, 2);
    B(129, 2, 3); B(130, 2, 3); B(129, 6, 2); B(130, 6, 2);
    stair(134, 4, 1); stair(140, 4, -1); stair(148, 4, 1); stair(155, 4, -1);
    pipe(163, 2); B(168, 6, 2); B(169, 6, 2); B(170, 6, 3); B(171, 6, 2); pipe(179, 2);
    stair(181, 8, 1);
    for (int k = 1; k <= 8; k++) map[189][G - k] = 5;
    map[FLAGX][G - 1] = 5;
    static const uint8_t GM[] = {22, 40, 51, 53, 80, 82, 97, 99, 114, 116, 124, 126, 128, 130, 174, 176};
    int n = 0;
    for (uint8_t c : GM) en[n++] = {c + 0.5f, (float)G, -0.031f, 0, 0, 0, 0, true, false};
    en[n++] = {107.5f, (float)G, -0.031f, 0, 1, 0, 0, true, false};
    x = 3.5f; y = G; vx = vy = 0; camX = 0; big = false; inv = 0; ground = true; face = true;
    st = PLAY; timeLeft = 400; frame = 0; jumpReq = 0; flagY = 1.5f; last = millis(); acc = 0;
  }

  void hurt(bool kill) {
    if (!kill && inv) return;
    if (!kill && big) { big = false; inv = 120; return; }
    st = DIE; dieT = 0; vx = 0; vy = y > ROWS ? 0 : -0.25f;
  }

  void bump(int c, int r) {
    if (c < 0 || c >= COLS || r < 0 || r >= ROWS) return;
    uint8_t t = map[c][r];
    for (auto &e : en) if (e.al && e.on && e.type < 3 && !e.t && (int)floorf(e.x) == c && fabsf(e.y - r) < 0.3f) { e.al = false; score += 100; }
    if (t == 2 && big) { map[c][r] = 0; score += 50; }
    else if (t == 3) {
      map[c][r] = 4; score += 200;
      if (++coins >= 100) { coins -= 100; lives++; }
      for (auto &f : fx) if (!f.t) { f = {c + 0.5f, r - 0.5f, 18}; break; }
    } else if (t == 8) {
      map[c][r] = 4;
      for (auto &e : en) if (!e.al) { e = {c + 0.5f, (float)r, 0.0625f, 0, 3, 0, 0, true, true}; break; }
    }
  }

  void step() {
    frame++;
    for (auto &f : fx) if (f.t) { f.t--; f.y -= 0.1f; }
    if (st == OVER || st == WIN) return;
    if (st == DIE) {
      if (++dieT > 20) { vy += 0.0254f; if (vy > 0.25f) vy = 0.25f; y += vy; }
      if (y > ROWS + 4) { if (lives > 1) { lives--; load(); } else { st = OVER; endAt = millis(); } }
      return;
    }
    if (inv) inv--;
    if (st == PLAY && frame % 24 == 0 && --timeLeft <= 0) { hurt(true); return; }
    moveMario();
    if (st == PLAY) touch();
    enemies();
    float tg = x - 11.0f;
    if (tg > camX) camX = tg;
    if (camX > COLS - 25.6f) camX = COLS - 25.6f;
  }

  void moveMario() {
    float h = big ? 1.9f : 0.9f;
    if (st == FLAG) {
      y += 0.125f; if (flagY < 8.0f) flagY += 0.125f;
      if (y >= G) { y = G; st = WALK; x = FLAGX + 1 + HW; vx = 0; vy = 0; ground = true; }
      return;
    }
    bool R = (inR && st == PLAY) || st == WALK, L = inL && st == PLAY;
    float d = (R && !L) ? 1 : (L && !R) ? -1 : 0;
    vx = d * VMAX;  // без разгона: всегда постоянная скорость
    if (d) face = d > 0;
    if (jumpReq) jumpReq--;
    if (jumpReq && ground && st == PLAY) { vy = -0.25f - fabsf(vx) * 0.2f; jumpReq = 0; ground = false; }
    vy += (vy < 0 && inA) ? 0.00727f : 0.0254f;
    if (vy > 0.25f) vy = 0.25f;
    float nx = x + vx;
    if (hit(nx, y, h)) { nx = vx > 0 ? floorf(nx + HW) - HW - 0.001f : floorf(nx - HW) + 1 + HW + 0.001f; vx = 0; }
    x = nx;
    if (x - HW < camX) { x = camX + HW; if (vx < 0) vx = 0; }
    ground = false;
    float ny = y + vy;
    int cl = floorf(x - HW), cr = floorf(x + HW);
    if (vy >= 0) {
      int ty = floorf(ny);
      if (ty >= 0 && ty < ROWS && (sol(cl, ty) || sol(cr, ty)) && y <= ty + 0.001f) { y = ty; vy = 0; ground = true; }
      else y = ny;
    } else {
      int ty = floorf(ny - h);
      if (sol(cl, ty) || sol(cr, ty)) {
        int tc = sol((int)floorf(x), ty) ? (int)floorf(x) : (sol(cl, ty) ? cl : cr);
        y = ty + 1 + h + 0.001f; vy = 0; bump(tc, ty);
      } else y = ny;
    }
    if (y > ROWS + 0.5f) { hurt(true); return; }
    if (st == PLAY && x + HW >= FLAGX - 0.01f) {  // флагшток
      st = FLAG; vx = 0; vy = 0; x = FLAGX - HW - 0.01f; flagY = 1.5f;
      score += 100 + (int)(G - y) * 500;
    }
    if (st == WALK && x >= 203.5f) { st = WIN; score += timeLeft * 50; timeLeft = 0; endAt = millis(); }
  }

  void touch() {
    float h = big ? 1.9f : 0.9f;
    for (auto &e : en) {
      if (!e.al || !e.on || e.t) continue;
      float eh = e.type == 1 ? 1.2f : e.type == 2 ? 0.6f : 0.9f;
      if (fabsf(e.x - x) > 0.75f || y < e.y - eh + 0.05f || y - h > e.y - 0.05f) continue;
      if (e.type == 3) { e.al = false; score += 1000; big = true; continue; }
      if (vy > 0 && y - (e.y - eh) < 0.6f) {  // прыжок сверху
        if (e.type == 0) { e.t = 25; e.vx = 0; }
        else if (e.type == 1) { e.type = 2; e.vx = 0; }
        else e.vx = e.vx != 0 ? 0 : (x < e.x ? 0.19f : -0.19f);
        e.k = 15; score += 100; vy = inA ? -0.2f : -0.13f;
        if (e.type == 2 && e.vx != 0) inv = 12;
      } else if (e.type == 2 && e.vx == 0) {
        if (!e.k) { e.vx = x < e.x ? 0.19f : -0.19f; inv = 12; score += 400; }
      } else hurt(false);
    }
  }

  void enemies() {
    for (auto &e : en) {
      if (!e.al) continue;
      if (!e.on) { if (e.x - camX < 26.5f) e.on = true; else continue; }
      if (e.t) { if (--e.t == 0) e.al = false; continue; }
      if (e.k) e.k--;
      e.vy += 0.0156f; if (e.vy > 0.25f) e.vy = 0.25f;
      if (e.vx != 0) {
        float nx = e.x + e.vx, dx = e.vx > 0 ? 0.4f : -0.4f;
        if (sol((int)floorf(nx + dx), (int)floorf(e.y - 0.3f))) e.vx = -e.vx; else e.x = nx;
      }
      float ny = e.y + e.vy; int ty = floorf(ny);
      if (e.vy > 0 && ty < ROWS && (sol((int)floorf(e.x - 0.35f), ty) || sol((int)floorf(e.x + 0.35f), ty)) && e.y <= ty + 0.001f) { e.y = ty; e.vy = 0; }
      else e.y = ny;
      if (e.y > ROWS + 1 || e.x < camX - 3) { e.al = false; continue; }
      if (e.type == 2 && e.vx != 0)  // летящий панцирь сбивает врагов
        for (auto &o : en) if (&o != &e && o.al && o.on && !o.t && o.type < 2 && fabsf(o.x - e.x) < 0.8f && fabsf(o.y - e.y) < 0.8f) { o.al = false; score += 200; }
    }
  }
};

// ---- ИИ: разбор JSON-ответа (без внешних библиотек)
namespace aijson {
template <class S> void putUtf8(S &o, uint32_t cp) {
  if (cp < 0x80) o += (char)cp;
  else if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 63)); }
  else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
  else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 63)); o += (char)(0x80 | ((cp >> 6) & 63)); o += (char)(0x80 | (cp & 63)); }
}
inline int hex4(const char *p) {
  int v = 0;
  for (int i = 0; i < 4; i++) {
    if (!isxdigit((uint8_t)p[i])) return -1;
    v = v * 16 + (p[i] <= '9' ? p[i] - '0' : (p[i] | 0x20) - 'a' + 10);
  }
  return v;
}
// строковое поле "key":"..." (поиск с позиции from); false, если поля нет или оно не строка
template <class S> bool str(const char *js, const char *key, S &out, const char *from = nullptr) {
  char pat[24];
  snprintf(pat, sizeof pat, "\"%s\"", key);
  const char *p = strstr(from ? from : js, pat);
  if (!p) return false;
  p += strlen(pat);
  while (*p == ' ' || *p == ':') p++;
  if (*p != '"') return false;
  for (p++; *p && *p != '"'; p++) {
    if (*p != '\\') { out += *p; continue; }
    p++;
    switch (*p) {
      case 0: return true;
      case 'n': out += '\n'; break;
      case 't': out += ' '; break;
      case 'r': case 'b': case 'f': break;
      case 'u': {
        int cp = hex4(p + 1);
        if (cp < 0) break;
        p += 4;
        if (cp >= 0xD800 && cp < 0xDC00 && p[1] == '\\' && p[2] == 'u') {  // суррогатная пара
          int lo = hex4(p + 3);
          if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6; }
        }
        putUtf8(out, (uint32_t)cp);
        break;
      }
      default: out += *p;  // \" \\ \/
    }
  }
  return true;
}
}  // namespace aijson

// ---- ИИ: экранная клавиатура (РУС / ENG / 123)
// ▲▼ выбирают строку, ОК заходит в строку; в строке ▲ влево, ▼ вправо, ОК вводит символ и возвращает к выбору строки
namespace akb {
const char *const KR[3][3][12] = {
  {{"й","ц","у","к","е","н","г","ш","щ","з","х",nullptr}, {"ф","ы","в","а","п","р","о","л","д","ж","э",nullptr}, {"я","ч","с","м","и","т","ь","б","ю","ъ","ё",nullptr}},
  {{"q","w","e","r","t","y","u","i","o","p","-",nullptr}, {"a","s","d","f","g","h","j","k","l","'",":",nullptr}, {"z","x","c","v","b","n","m","!","(",")",nullptr}},
  {{"1","2","3","4","5","6","7","8","9","0","%",nullptr}, {".",",","?","!",":",";","-","(",")","\"","'",nullptr}, {"+","=","/","*","@","#","$","&","_","<",">",nullptr}}};
const char *const ML[3] = {"РУС", "ENG", "123"};
// Математическая клавиатура (ввод уравнений): без русской раскладки, вместо лишних знаков - √ π ^ | и функции.
// Для каждой клавиши: подпись, что вставляется в текст, ширина в пикселях. Строка заканчивается пустым элементом.
struct MKey { const char *l, *i; uint8_t w; };
const char *const MM[2] = {"123", "ФУН"};
const MKey KM[2][3][12] = {
  {{{"1", "1", 10}, {"2", "2", 10}, {"3", "3", 10}, {"4", "4", 10}, {"5", "5", 10}, {"6", "6", 10}, {"7", "7", 10}, {"8", "8", 10}, {"9", "9", 10}, {"0", "0", 10}, {".", ".", 10}},
   {{"+", "+", 10}, {"-", "-", 10}, {"*", "*", 10}, {"/", "/", 10}, {"^", "^", 10}, {"(", "(", 10}, {")", ")", 10}, {"=", "=", 10}, {"x", "x", 10}, {"π", "π", 10}, {"√", "√(", 10}},
   {{"|", "|", 10}, {"e", "e", 10}, {"²", "²", 10}, {"³", "³", 10}, {"<", "<", 10}, {">", ">", 10}, {"≤", "≤", 10}, {"≥", "≥", 10}, {"y", "y", 10}, {";", ";", 10}, {",", ",", 10}}},
  {{{"sin", "sin(", 30}, {"cos", "cos(", 30}, {"tg", "tg(", 30}, {"ctg", "ctg(", 30}},
   {{"ln", "ln(", 30}, {"lg", "lg(", 30}, {"log", "log_", 30}, {"e^", "e^", 30}},
   {{"asin", "arcsin(", 30}, {"acos", "arccos(", 30}, {"atg", "arctg(", 30}, {"actg", "arcctg(", 30}}}};
const uint8_t I_SHIFT[5] = {0x08, 0x1C, 0x2A, 0x08, 0x08};
const uint8_t I_BKSP[5] = {0x10, 0x30, 0x7F, 0x30, 0x10};
const uint8_t I_ENTER[5] = {0x02, 0x02, 0x22, 0x7E, 0x20};
}  // namespace akb

class AiKeyboard {
 public:
  enum Res { NONE, REDRAW, SEND, PRESET, VOICE };
  // чат ИИ: русская раскладка, авто-заглавные, пустой текст не отправляется
  void open() { math = false; limit = cfg::AI_Q_BYTES; allowEmpty = false; autoCap = true; presets = true; hint = ""; mode = 0; row = 0; inKey = false; memset(mem, 0, sizeof mem); build(); }
  // ввод для настроек (имя сети, пароль, модель): латиница, без авто-заглавных, готовый текст можно править
  void edit(const char *init, int lim, const char *h) {
    math = false; limit = lim; allowEmpty = true; autoCap = false; presets = false; hint = h;
    mode = 1; row = 0; inKey = false; memset(mem, 0, sizeof mem);
    strlcpy(text, init, sizeof text);
    shift = false; cap = false;
    build();
  }
  // ввод уравнений: математическая клавиатура (цифры и знаки, √ π ^ |, функции sin cos tg ln log ...), без русской раскладки
  void editMath(const char *init, int lim, const char *h) {
    math = true; limit = lim; allowEmpty = true; autoCap = false; presets = false; hint = h;
    mode = 0; row = 0; inKey = false; memset(mem, 0, sizeof mem);
    strlcpy(text, init, sizeof text);
    shift = false; cap = false;
    build();
  }
  void clear() { text[0] = 0; shift = true; cap = false; }
  // заготовка запроса: ставится в начало ("Переведи на английский: ..."), уже набранный текст остаётся после неё
  void insertPrefix(const char *p) {
    char t[cfg::AI_Q_BYTES + 1];
    snprintf(t, sizeof t, "%s: %s", p, text);
    if (strlen(t) > (size_t)limit) return;
    strlcpy(text, t, sizeof text);
    shift = false; cap = false;
  }
  void appendText(const char *t) {  // голосовой ввод: текст добавляется в конец, прежний остаётся
    while (*t == ' ') t++;
    if (text[0] && text[strlen(text) - 1] != ' ') append(" ");
    size_t l = strlen(text), k = strlen(t), room = limit > (int)l ? limit - l : 0;
    if (k > room) { k = room; while (k && u8::isCont((uint8_t)t[k])) k--; }
    memcpy(text + l, t, k); text[l + k] = 0;
    shift = false; cap = false;
  }
  const char *query() const { return text; }
  bool tick(uint32_t now) {  // мигание курсора
    bool b = (now / 500) & 1;
    if (b == blink) return false;
    blink = b;
    return true;
  }
  Res handle(bool u, bool d, bool click) {
    if (!inKey) {
      if (u) { row = (row + 3) % 4; return REDRAW; }
      if (d) { row = (row + 1) % 4; return REDRAW; }
      if (click) { inKey = true; col = mem[row] < n[row] ? mem[row] : 0; return REDRAW; }
      return NONE;
    }
    if (u) { col = (col + n[row] - 1) % n[row]; return REDRAW; }
    if (d) { col = (col + 1) % n[row]; return REDRAW; }
    if (!click) return NONE;
    mem[row] = col;
    inKey = false;
    return act(keys[row][col]);
  }
  bool back() {  // отмена выбора клавиши: вернуться к выбору строки (true, если это было нужно)
    if (!inKey) return false;
    mem[row] = col;
    inKey = false;
    return true;
  }
  // Весь текст выводится строго по страницам (кратно 8 px): так буквы не режутся на границах страниц буфера
  void draw(Oled &o) const {
    int len = u8::length(text), tr = len / 21 + 1, r0 = tr > 3 ? tr - 3 : 0;
    char b[96];
    for (int i = 0; i < 3 && r0 + i < tr; i++) {
      u8::copy(b, sizeof b, text, (r0 + i) * 21, 21);
      ro_cur(o, 0, i);
      o.print(b);
    }
    if (!len && hint[0]) { ro_cur(o, 0, 0); o.print(hint); }  // подсказка, пока текст пуст
    if (blink) { int cx = (len % 21) * 6, cy = (len / 21 - r0) * 8 + 7; ro_rect(o, cx, cy, cx + 4, cy, OLED_FILL); }
    ro_rect(o, 0, 28, 127, 28, OLED_FILL);
    for (int r = 0; r < 4; r++) {
      int ry = 32 + r * 8;  // страницы 4..7, нижний ряд ровно у края экрана
      for (int i = 0; i < n[r]; i++) drawKey(o, keys[r][i], ry, inKey && r == row && i == col);
      if (!inKey && r == row) {  // выбранная строка: маркеры по краям
        ro_rect(o, 0, ry, 1, ry + 7, OLED_FILL);
        ro_rect(o, 126, ry, 127, ry + 7, OLED_FILL);
      }
    }
  }

 private:
  enum { K_CH, K_MODE, K_SHIFT, K_SPACE, K_BKSP, K_ENTER, K_PRESET, K_CLEAR, K_MIC };
  struct K { uint8_t act; const char *s; uint8_t x, w; const char *ins = nullptr; };  // ins - что вставлять (если отличается от подписи)
  K keys[4][12];
  uint8_t n[4] = {0, 0, 0, 0}, mem[4] = {0, 0, 0, 0};
  char text[cfg::AI_Q_BYTES + 1] = {0};
  int mode = 0, row = 0, col = 0;
  bool inKey = false, shift = true, cap = false, blink = false, allowEmpty = false, autoCap = true, presets = true, math = false;
  int limit = cfg::AI_Q_BYTES;
  const char *hint = "";

  static bool isLetter(const char *s) {
    uint8_t a = (uint8_t)s[0];
    return ((a | 0x20) >= 'a' && (a | 0x20) <= 'z') || a == 0xD0 || a == 0xD1;
  }
  static void upper(char *d, const char *s) {  // строчная буква (латиница/кириллица) -> заглавная
    uint8_t a = (uint8_t)s[0], b = (uint8_t)s[1];
    if (a >= 'a' && a <= 'z') { d[0] = (char)(a - 32); d[1] = 0; }
    else if (a == 0xD0 && b >= 0xB0 && b <= 0xBF) { d[0] = (char)0xD0; d[1] = (char)(b - 0x20); d[2] = 0; }
    else if (a == 0xD1 && b >= 0x80 && b <= 0x8F) { d[0] = (char)0xD0; d[1] = (char)(b + 0x20); d[2] = 0; }
    else if (a == 0xD1 && b == 0x91) { d[0] = (char)0xD0; d[1] = (char)0x81; d[2] = 0; }
    else strlcpy(d, s, 4);
  }
  void build() {
    if (math) {  // математическая клавиатура: две страницы, ширина клавиш разная
      for (int r = 0; r < 3; r++) {
        n[r] = 0;
        int x = 3;
        for (int i = 0; akb::KM[mode][r][i].l; i++) { const akb::MKey &m = akb::KM[mode][r][i]; keys[r][i] = {K_CH, m.l, (uint8_t)x, m.w, m.i}; x += m.w + 1; n[r]++; }
      }
      struct MC { uint8_t act; const char *s; uint8_t w; };
      static const MC MB[] = {{K_MODE, "", 23}, {K_CLEAR, "C", 15}, {K_BKSP, "", 24}, {K_ENTER, "", 36}};
      n[3] = 4;
      int x = 4;
      for (int i = 0; i < 4; i++) { keys[3][i] = {MB[i].act, MB[i].s, (uint8_t)x, MB[i].w}; x += MB[i].w + 1; }
      return;
    }
    for (int r = 0; r < 3; r++) {
      n[r] = 0;
      for (int i = 0; akb::KR[mode][r][i]; i++) { keys[r][i] = {K_CH, akb::KR[mode][r][i], (uint8_t)(3 + i * 11), 10}; n[r]++; }
    }
    struct C { uint8_t act; const char *s; uint8_t w; };
    static const C L[] = {{K_MODE, "", 21}, {K_SHIFT, "", 11}, {K_SPACE, "", 31}, {K_CH, ",", 9}, {K_CH, "?", 9}, {K_BKSP, "", 15}, {K_ENTER, "", 17}};
    static const C LP[] = {{K_MODE, "", 21}, {K_SHIFT, "", 11}, {K_SPACE, "", 18}, {K_CH, ",", 9}, {K_CH, "?", 9}, {K_PRESET, "", 9}, {K_MIC, "", 9}, {K_BKSP, "", 13}, {K_ENTER, "", 13}};  // в чате есть клавиши заготовок и микрофона
    static const C S[] = {{K_MODE, "", 21}, {K_SPACE, "", 68}, {K_BKSP, "", 30}};  // в символах кнопки "ввод" нет
    const C *c = mode == 2 ? S : presets ? LP : L;
    n[3] = mode == 2 ? 3 : presets ? 9 : 7;
    int x = 4;
    for (int i = 0; i < n[3]; i++) { keys[3][i] = {c[i].act, c[i].s, (uint8_t)x, c[i].w}; x += c[i].w + 1; }
  }
  void append(const char *s) {
    size_t l = strlen(text), k = strlen(s);
    if (l + k <= (size_t)limit) { memcpy(text + l, s, k + 1); }
  }
  Res act(const K &k) {
    switch (k.act) {
      case K_CH: {
        if (k.ins) { append(k.ins); break; }  // математическая клавиатура: вставляем как есть
        bool letter = isLetter(k.s);
        char t[4];
        if (shift && letter) upper(t, k.s); else strlcpy(t, k.s, 4);
        append(t);
        if (letter) { shift = false; cap = false; }
        if (autoCap && (k.s[0] == '.' || k.s[0] == '!' || k.s[0] == '?')) cap = true;  // после конца предложения - заглавная
        break;
      }
      case K_SPACE: append(" "); if (cap) { shift = true; cap = false; } break;
      case K_SHIFT: shift = !shift; break;
      case K_MODE: mode = (mode + 1) % (math ? 2 : 3); row = 0; memset(mem, 0, sizeof mem); build(); break;
      case K_CLEAR: text[0] = 0; break;
      case K_BKSP: {
        size_t l = strlen(text);
        if (l) { do l--; while (l && u8::isCont((uint8_t)text[l])); text[l] = 0; }
        if (!text[0]) { shift = autoCap; cap = false; }
        break;
      }
      case K_PRESET: return PRESET;
      case K_MIC: return VOICE;
      case K_ENTER:
        if (allowEmpty) return SEND;
        for (const char *p = text; *p; p++) if (*p != ' ') return SEND;
        return NONE;
    }
    return REDRAW;
  }
  void drawKey(Oled &o, const K &k, int ry, bool sel) const {
    int x = k.x, w = k.w, ix = x + (w - 7) / 2, col2 = sel ? OLED_CLEAR : OLED_FILL;
    if (sel) {  // плашка со срезанными углами
      ro_rect(o, x + 1, ry, x + w - 2, ry + 7, OLED_FILL);
      ro_rect(o, x, ry + 1, x + w - 1, ry + 6, OLED_FILL);
    } else if (k.act == K_SHIFT && shift) ro_rect(o, x + 1, ry + 7, x + w - 2, ry + 7, OLED_FILL);  // регистр включён - подчёркивание
    static const uint8_t STAR[5] = {0x08, 0x1C, 0x7F, 0x3E, 0x22};
    const uint8_t *ic = nullptr;
    char t[4];
    const char *s = nullptr;
    switch (k.act) {
      case K_CH: if (k.ins) s = k.s; else { upper(t, k.s); s = t; } break;
      case K_CLEAR: s = k.s; break;
      case K_MODE: s = math ? akb::MM[mode] : akb::ML[mode]; break;
      case K_SHIFT: ic = akb::I_SHIFT; break;
      case K_BKSP: ic = akb::I_BKSP; break;
      case K_ENTER: ic = akb::I_ENTER; break;
      case K_PRESET: ic = STAR; break;
      case K_MIC: { static const uint8_t MIC[5] = {0x1C, 0x1C, 0x5D, 0x3E, 0x08}; ic = MIC; break; }
      case K_SPACE:
        ro_rect(o, x + 4, ry + 5, x + w - 5, ry + 5, col2);
        o.drawPixel(x + 4, ry + 4, col2); o.drawPixel(x + w - 5, ry + 4, col2);
        break;
    }
    if (ic) for (int r = 0; r < 5; r++) for (int c = 0; c < 7; c++) if (ic[r] & (0x40 >> c)) o.drawPixel(ix + c, ry + 1 + r, col2);
    if (s) {
      if (sel) o.setTextColor(BLACK, WHITE);
      ro_cur(o, x + (w - 6 * u8::length(s)) / 2, ry / 8);
      o.print(s);
      if (sel) o.setTextColor(WHITE);
    }
  }
};

// ---- Единое меню (калькулятор: 0000): вкладки ИГРЫ / НЕЙРО / ФУНКЦИИ, иконки, переключатели, подсказка
// ---- Видео .hv: заголовок 8 байт ("HV1", кадров/с, число кадров), далее кадры: длина (2 байта) + XOR-разность
// с предыдущим кадром, сжатая RLE (0x80|(n-1) - n нулевых байт, иначе n-1 и следом n байт). Сам кадр - как у картинки .h
class VideoPlayer {
 public:
  bool showBar = false;
  bool open(const char *path, uint32_t now) {
    close();
    f = LittleFS.open(path, "r");
    if (!f) return false;
    uint8_t h[8];
    if (f.read(h, 8) != 8 || h[0] != 'H' || h[1] != 'V' || h[2] != '1' || !h[3]) { f.close(); return false; }
    fps = constrain((int)h[3], 1, 30);
    total = h[4] | (h[5] << 8);
    paused = false;
    rewind();
    if (!total || !decode()) { f.close(); return false; }
    nextAt = now + 1000UL / fps;
    return true;
  }
  void close() { if (f) f.close(); }
  void restart(uint32_t now) { rewind(); decode(); nextAt = now + 1000UL / fps; }
  void togglePause(uint32_t now) { paused = !paused; nextAt = now + 1000UL / fps; }
  bool tick(uint32_t now) {
    if (paused || !f || (int32_t)(now - nextAt) < 0) return false;
    const uint32_t iv = 1000UL / fps;
    nextAt = (int32_t)(now - nextAt) > (int32_t)(iv * 3) ? now + iv : nextAt + iv;  // не успеваем - отставание не копим
    if (!decode()) { rewind(); if (!decode()) return false; }  // конец - по кругу
    return true;
  }
  void draw(Oled &o) const {
    memcpy(o.buffer(), cur, cfg::IMG_BYTES);  // кадр уже в формате страниц SSD1306
    if (showBar || paused) {  // полоса прогресса по нижней строке
      ro_rect(o, 0, 62, 127, 63, OLED_CLEAR);
      ro_rect(o, 0, 63, (int)((127UL * idx) / total), 63, OLED_FILL);
    }
    if (paused) { ro_rect(o, 2, 2, 13, 13, OLED_CLEAR); ro_rect(o, 5, 4, 6, 11, OLED_FILL); ro_rect(o, 9, 4, 10, 11, OLED_FILL); }  // значок паузы
  }

 private:
  File f;
  uint8_t cur[cfg::IMG_BYTES], pk[1100];
  int fps = 10;
  uint32_t total = 0, idx = 0, nextAt = 0;
  bool paused = false;
  void rewind() { f.seek(8); memset(cur, 0, sizeof cur); idx = 0; }
  bool decode() {
    uint8_t lb[2];
    if (idx >= total || f.read(lb, 2) != 2) return false;
    const size_t len = lb[0] | (lb[1] << 8);
    if (len > sizeof pk || f.read(pk, len) != len) return false;
    size_t pos = 0, o = 0;
    while (pos < len && o < cfg::IMG_BYTES) {
      const uint8_t c = pk[pos++];
      if (c & 0x80) o += (c & 0x7F) + 1;  // нули - кадр не меняется
      else for (int n = c + 1; n-- && pos < len && o < cfg::IMG_BYTES;) cur[o++] ^= pk[pos++];
    }
    idx++;
    return true;
  }
};

// ---- Математика: решение уравнений (ОГЭ №20, ЕГЭ). Дробно-рациональные, квадратные, биквадратные, кубические и т.п. - точно (ОДЗ, дроби, корни);
// всё остальное (корни, модули, логарифмы, показательные, тригонометрия) - численно с узнаванием точного вида. Ответ - формулы для читалки.
namespace eq {
typedef long long ll;
static bool bad;  // переполнение или слишком сложно
struct Fr { int32_t n, d; };  // дробь n/d, d > 0
static ll gcdl(ll a, ll b) { unsigned long long x = a < 0 ? 0ULL - (unsigned long long)a : (unsigned long long)a, y = b < 0 ? 0ULL - (unsigned long long)b : (unsigned long long)b; while (y) { const unsigned long long t = x % y; x = y; y = t; } return (ll)x; }
static Fr mk(ll n, ll d) {
  if (d < 0) { n = -n; d = -d; }
  const ll g = gcdl(n, d);
  if (g > 1) { n /= g; d /= g; }
  if (!d || n > 2147483647LL || n < -2147483647LL || d > 2147483647LL) { bad = true; return {0, 1}; }
  return {(int32_t)n, (int32_t)d};
}
static Fr fadd(Fr a, Fr b) { return mk((ll)a.n * b.d + (ll)b.n * a.d, (ll)a.d * b.d); }
static Fr fmul(Fr a, Fr b) { return mk((ll)a.n * b.n, (ll)a.d * b.d); }
static Fr fdiv(Fr a, Fr b) { return mk((ll)a.n * b.d, (ll)a.d * b.n); }
static Fr fneg(Fr a) { return {-a.n, a.d}; }
static double fv(Fr a) { return (double)a.n / a.d; }
static void pf(String &o, const char *f, ...) { char b[112]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); o += b; }
static void fr(String &o, Fr f) {  // дробь как есть (неправильная тоже): \frac{3}{2}
  if (f.d == 1) pf(o, "%d", (int)f.n); else pf(o, "%s\\frac{%d}{%d}", f.n < 0 ? "-" : "", (int)(f.n < 0 ? -f.n : f.n), (int)f.d);
}
static void dec(String &o, double v) {  // \approx 1.5
  char b[28]; snprintf(b, sizeof b, "%.4f", v);
  char *e = b + strlen(b);
  while (e[-1] == '0') *--e = 0;
  if (e[-1] == '.') *--e = 0;
  o += "\\approx "; o += strcmp(b, "-0") ? b : "0";
}

// ===== многочлены с рациональными коэффициентами =====
static const int MD = 6;
struct P { Fr c[MD + 1]; int n; };  // n - степень, -1: ноль
static P pz() { P p; for (auto &x : p.c) x = {0, 1}; p.n = -1; return p; }
static P pk(Fr k) { P p = pz(); if (k.n) { p.c[0] = k; p.n = 0; } return p; }
static P px() { P p = pz(); p.c[1] = {1, 1}; p.n = 1; return p; }
static void ptrim(P &p) { while (p.n >= 0 && !p.c[p.n].n) p.n--; }
static P padd(const P &a, const P &b) {
  P r = pz(); const int m = a.n > b.n ? a.n : b.n;
  for (int i = 0; i <= m; i++) r.c[i] = fadd(i <= a.n ? a.c[i] : Fr{0, 1}, i <= b.n ? b.c[i] : Fr{0, 1});
  r.n = m; ptrim(r); return r;
}
static P pneg(P a) { for (int i = 0; i <= a.n; i++) a.c[i] = fneg(a.c[i]); return a; }
static P pmul(const P &a, const P &b) {
  P r = pz();
  if (a.n < 0 || b.n < 0) return r;
  if (a.n + b.n > MD) { bad = true; return r; }
  for (int i = 0; i <= a.n; i++) for (int j = 0; j <= b.n; j++) r.c[i + j] = fadd(r.c[i + j], fmul(a.c[i], b.c[j]));
  r.n = a.n + b.n; ptrim(r); return r;
}
static void pdivmod(P a, const P &b, P &q, P &r) {  // a = q*b + r
  q = pz();
  if (b.n < 0) { bad = true; r = a; return; }
  while (a.n >= b.n && a.n >= 0 && !bad) {
    const Fr k = fdiv(a.c[a.n], b.c[b.n]); const int s = a.n - b.n;
    q.c[s] = k; if (s > q.n) q.n = s;
    for (int i = 0; i <= b.n; i++) a.c[i + s] = fadd(a.c[i + s], fneg(fmul(k, b.c[i])));
    a.c[a.n] = {0, 1}; ptrim(a);
  }
  r = a;
}
static P pmonic(P a) { if (a.n < 0) return a; const Fr l = a.c[a.n]; for (int i = 0; i <= a.n; i++) a.c[i] = fdiv(a.c[i], l); return a; }
static P pgcd(P a, P b) { while (b.n >= 0 && !bad) { P q, r; pdivmod(a, b, q, r); a = b; b = r; } return pmonic(a); }
static double pev(const P &p, double x, double *sc = nullptr) {
  double s = 0, m = 0;
  for (int i = p.n; i >= 0; i--) { s = s * x + fv(p.c[i]); m = m * fabs(x) + fabs(fv(p.c[i])); }
  if (sc) *sc = m;
  return s;
}

// ===== рациональные функции n/d =====
struct RF { P n, d; };
static RF rk(Fr k) { return {pk(k), pk({1, 1})}; }
static void rred(RF &r) {
  if (r.n.n < 0) { r.d = pk({1, 1}); return; }
  if (r.d.n < 0) { bad = true; return; }
  const P g = pgcd(r.n, r.d);
  P q, rem;
  if (g.n > 0) { pdivmod(r.n, g, q, rem); r.n = q; pdivmod(r.d, g, q, rem); r.d = q; }
  const Fr l = r.d.c[r.d.n];
  if (l.n != 1 || l.d != 1) { for (int i = 0; i <= r.n.n; i++) r.n.c[i] = fdiv(r.n.c[i], l); for (int i = 0; i <= r.d.n; i++) r.d.c[i] = fdiv(r.d.c[i], l); }
}
static RF radd(const RF &a, const RF &b) { RF r = {padd(pmul(a.n, b.d), pmul(b.n, a.d)), pmul(a.d, b.d)}; rred(r); return r; }
static RF rmul(const RF &a, const RF &b) { RF r = {pmul(a.n, b.n), pmul(a.d, b.d)}; rred(r); return r; }
static RF rdiv(const RF &a, const RF &b) { RF r = {pmul(a.n, b.d), pmul(a.d, b.n)}; rred(r); return r; }

// ===== разбор выражения =====
enum { T_NUM, T_X, T_Y, T_PI, T_E, T_ADD, T_MUL, T_DIV, T_POW, T_NEG, T_F };
enum { F_SQRT, F_ABS, F_SIN, F_COS, F_TG, F_CTG, F_LN, F_LOG, F_ASIN, F_ACOS, F_ATG, F_ACTG };
struct Nd { uint8_t t, f; int16_t a, b; Fr v; };
static const int NMAX = 120;
static Nd pool[NMAX];
static int np;
static const char *ps, *perr;
static int absD;
struct Cond { int l, r; uint8_t op; };  // условие l (op) r; op: 0 =, 1 <, 2 >, 3 <=, 4 >=, 5 !=
static Cond cd[3];
static int ncd;
static int nn(uint8_t t, int a = -1, int b = -1) {
  if (np >= NMAX) { perr = "Слишком длинное выражение"; return 0; }
  pool[np] = {t, 0, (int16_t)a, (int16_t)b, {0, 1}};
  return np++;
}
static int nnum(Fr v) { const int i = nn(T_NUM); pool[i].v = v; return i; }
static int nf(uint8_t f, int a, int b = -1) { const int i = nn(T_F, a, b); pool[i].f = f; return i; }
static bool u2(const char *p, uint8_t a, uint8_t b) { return (uint8_t)p[0] == a && (uint8_t)p[1] == b; }
static bool u3(const char *p, uint8_t a, uint8_t b, uint8_t c) { return u2(p, a, b) && (uint8_t)p[2] == c; }
static bool isY(const char *p) { return *p == 'y' || *p == 'Y'; }
static bool isX(const char *p) { return *p == 'x' || *p == 'X' || u2(p, 0xD1, 0x85) || u2(p, 0xD0, 0xA5); }
static bool isPi(const char *p) { return u2(p, 0xCF, 0x80); }
static bool isSqrt(const char *p) { return u3(p, 0xE2, 0x88, 0x9A); }
static bool isMinus(const char *p) { return *p == '-' || u3(p, 0xE2, 0x88, 0x92); }
static void skp() { while (*ps == ' ') ps++; }
static int pExpr();
static bool dig(char c) { return c >= '0' && c <= '9'; }

static int pNumber() {  // 12, 3.5, 3,5
  ll n = 0, d = 1; int dg = 0; bool dot = false;
  for (;; ps++) {
    if (dig(*ps)) { if (++dg > 9) { perr = "Слишком длинное число"; return 0; } n = n * 10 + (*ps - '0'); if (dot) d *= 10; }
    else if ((*ps == '.' || *ps == ',') && !dot) dot = true;
    else break;
  }
  if (!dg) { perr = "Не понял число"; return 0; }
  return nnum(mk(n, d));
}
static int pParen() {
  ps++;
  const int r = pExpr();
  skp();
  if (*ps == ')') ps++; else perr = "Нужна закрывающая )";
  return r;
}
static int pArg() {  // аргумент функции: (...) или 2x, x, π (без скобок)
  skp();
  if (*ps == '(') return pParen();
  int r = -1;
  for (;;) {
    int f;
    if (dig(*ps) || *ps == '.') f = pNumber();
    else if (isX(ps)) { ps += (uint8_t)*ps >= 0x80 ? 2 : 1; f = nn(T_X); }
    else if (isY(ps)) { ps++; f = nn(T_Y); }
    else if (isPi(ps)) { ps += 2; f = nn(T_PI); }
    else if (*ps == 'e' && !isalpha((uint8_t)ps[1])) { ps++; f = nn(T_E); }
    else break;
    r = r < 0 ? f : nn(T_MUL, r, f);
  }
  if (r < 0) { perr = "Нужен аргумент функции"; return 0; }
  return r;
}
static int pPrim() {
  skp();
  const char *p = ps;
  if (dig(*p) || *p == '.' || *p == ',') return pNumber();
  if (*p == '(') return pParen();
  if (*p == '|') {
    ps++; absD++;
    const int r = pExpr();
    skp();
    if (*ps == '|') ps++; else perr = "Нужна закрывающая |";
    absD--;
    return nf(F_ABS, r);
  }
  if (isX(p)) {
    ps += (uint8_t)*p >= 0x80 ? 2 : 1;
    const int r = nn(T_X);
    if (dig(*ps)) { const int e = pNumber(); return nn(T_POW, r, e); }  // x2 = x^2
    return r;
  }
  if (isY(p)) { ps++; const int r = nn(T_Y); if (dig(*ps)) { const int e = pNumber(); return nn(T_POW, r, e); } return r; }
  if (isPi(p)) { ps += 2; return nn(T_PI); }
  if (isSqrt(p)) { ps += 3; return nf(F_SQRT, pArg()); }
  static const struct { const char *n; uint8_t f; } FN[] = {{"arcsin", F_ASIN}, {"arccos", F_ACOS}, {"arcctg", F_ACTG}, {"arctg", F_ATG}, {"arctan", F_ATG},
    {"sqrt", F_SQRT}, {"abs", F_ABS}, {"sin", F_SIN}, {"cos", F_COS}, {"tan", F_TG}, {"tg", F_TG}, {"ctg", F_CTG}, {"cot", F_CTG},
    {"ln", F_LN}, {"lg", F_LOG}, {"log", F_LOG}, {"exp", 99}};
  for (const auto &f : FN) {
    const size_t l = strlen(f.n);
    if (strncmp(p, f.n, l)) continue;
    ps += l;
    int base = -1;
    if (!strcmp(f.n, "lg")) base = nnum({10, 1});
    else if (!strcmp(f.n, "log")) {
      if (*ps == '_') ps++;
      if (dig(*ps)) base = pNumber();
      else if (*ps == '(') { const char *q = ps; base = pParen(); (void)q; }
      else { perr = "Основание логарифма: log_2(x)"; return 0; }
    }
    const int a = pArg();
    if (f.f == 99) return nn(T_POW, nn(T_E), a);
    return nf(f.f, a, base);
  }
  if (*p == 'e') { ps++; return nn(T_E); }
  perr = isalpha((uint8_t)*p) ? "Только переменные x и y" : "Не понял выражение";
  return 0;
}
static int pPow() {
  int a = pPrim();
  for (;;) {
    if (u2(ps, 0xC2, 0xB2)) { ps += 2; a = nn(T_POW, a, nnum({2, 1})); }
    else if (u2(ps, 0xC2, 0xB3)) { ps += 2; a = nn(T_POW, a, nnum({3, 1})); }
    else break;
  }
  skp();
  if (*ps == '^') {
    ps++; skp();
    bool ng = false;
    if (isMinus(ps)) { ng = true; ps += *ps == '-' ? 1 : 3; } else if (*ps == '+') ps++;
    int e = pPow();
    if (ng) e = nn(T_NEG, e);
    a = nn(T_POW, a, e);
  }
  return a;
}
static int pUnary() {
  skp();
  if (isMinus(ps)) { ps += *ps == '-' ? 1 : 3; return nn(T_NEG, pUnary()); }
  if (*ps == '+') { ps++; return pUnary(); }
  return pPow();
}
static bool startsPrim() {
  skp();
  const char c = *ps;
  if (!c) return false;
  if (c == '(' || dig(c) || isX(ps) || isPi(ps) || isSqrt(ps) || isalpha((uint8_t)c)) return true;
  return c == '|' && absD == 0;
}
static int pTerm() {
  int a = pUnary();
  while (!perr) {
    skp();
    if (*ps == '*' || u2(ps, 0xC2, 0xB7) || u2(ps, 0xC3, 0x97)) { ps += *ps == '*' ? 1 : 2; a = nn(T_MUL, a, pUnary()); }
    else if (*ps == '/' || u2(ps, 0xC3, 0xB7)) { ps += *ps == '/' ? 1 : 2; a = nn(T_DIV, a, pUnary()); }
    else if (startsPrim()) a = nn(T_MUL, a, pPow());
    else break;
  }
  return a;
}
static int pExpr() {
  int a = pTerm();
  while (!perr) {
    skp();
    if (*ps == '+') { ps++; a = nn(T_ADD, a, pTerm()); }
    else if (isMinus(ps)) { ps += *ps == '-' ? 1 : 3; a = nn(T_ADD, a, nn(T_NEG, pTerm())); }
    else break;
  }
  return a;
}

// ===== вычисление =====
static int gMode;      // 0: обычно; 1: x зафиксирован (gFix), переменная поиска идёт как x параметр -> это y; 2: y зафиксирован
static double gFix;
static double ev(int i, double x, double y = 0) {
  const Nd &d = pool[i];
  switch (d.t) {
    case T_NUM: return fv(d.v);
    case T_X: return gMode == 1 ? gFix : x;
    case T_Y: return gMode == 1 ? x : gMode == 2 ? gFix : y;
    case T_PI: return M_PI;
    case T_E: return M_E;
    case T_ADD: return ev(d.a, x, y) + ev(d.b, x, y);
    case T_MUL: return ev(d.a, x, y) * ev(d.b, x, y);
    case T_DIV: { const double q = ev(d.b, x, y); return q == 0 ? NAN : ev(d.a, x, y) / q; }
    case T_NEG: return -ev(d.a, x, y);
    case T_POW: { const double b = ev(d.a, x, y), e = ev(d.b, x, y); return (b == 0 && e <= 0) ? NAN : pow(b, e); }
  }
  const double u = ev(d.a, x, y);
  switch (d.f) {
    case F_SQRT: return sqrt(u);
    case F_ABS: return fabs(u);
    case F_SIN: return sin(u);
    case F_COS: return cos(u);
    case F_TG: return tan(u);
    case F_CTG: return 1.0 / tan(u);
    case F_LN: return log(u);
    case F_LOG: { const double b = ev(d.b, x, y); return (b <= 0 || b == 1) ? NAN : log(u) / log(b); }
    case F_ASIN: return asin(u);
    case F_ACOS: return acos(u);
    case F_ATG: return atan(u);
    default: return M_PI / 2 - atan(u);
  }
}
static bool hasV(int i, uint8_t t) { const Nd &d = pool[i]; if (d.t == t) return true; return (d.a >= 0 && hasV(d.a, t)) || (d.b >= 0 && hasV(d.b, t)); }
static bool hasX(int i) { return hasV(i, T_X); }

// ===== запись выражения в LaTeX =====
static bool startsDigit(int i) { const Nd &d = pool[i]; return d.t == T_NUM || ((d.t == T_POW || d.t == T_MUL) && startsDigit(d.a)); }
static void tex(String &o, int i, int pr) {  // pr: 0 - верх, 1 - слагаемое, 2 - множитель, 3 - правый множитель, 4 - основание степени
  const Nd &d = pool[i];
  switch (d.t) {
    case T_NUM: if (pr >= 4 && (d.v.d != 1 || d.v.n < 0)) { o += "("; fr(o, d.v); o += ")"; } else fr(o, d.v); return;
    case T_X: o += "x"; return;
    case T_Y: o += "y"; return;
    case T_PI: o += "\\pi "; return;
    case T_E: o += "e"; return;
    case T_NEG: { const bool p = pr >= 2; if (p) o += "("; o += "-"; tex(o, d.a, 2); if (p) o += ")"; return; }
    case T_ADD: {
      const bool p = pr > 1; if (p) o += "(";
      tex(o, d.a, 1);
      const Nd &b = pool[d.b];
      if (b.t == T_NEG) { o += "-"; tex(o, b.a, 2); } else { o += "+"; tex(o, d.b, 1); }
      if (p) o += ")";
      return;
    }
    case T_MUL: {
      const bool p = pr > 2; if (p) o += "(";
      tex(o, d.a, 2);
      if (startsDigit(d.b) || pool[d.b].t == T_DIV) o += "\\cdot ";
      tex(o, d.b, 3);
      if (p) o += ")";
      return;
    }
    case T_DIV: { const bool p = pr >= 4; if (p) o += "("; o += "\\frac{"; tex(o, d.a, 0); o += "}{"; tex(o, d.b, 0); o += "}"; if (p) o += ")"; return; }
    case T_POW: tex(o, d.a, 4); o += "^{"; tex(o, d.b, 0); o += "}"; return;
  }
  const bool p = pr >= 4; if (p) o += "(";
  static const char *const NM[] = {"", "", "\\sin", "\\cos", "\\tg", "\\ctg", "\\ln", "", "\\arcsin", "\\arccos", "\\arctg", "\\text{arcctg}"};
  const Nd &a = pool[d.a];
  switch (d.f) {
    case F_SQRT: o += "\\sqrt{"; tex(o, d.a, 0); o += "}"; break;
    case F_ABS: o += "\\left|"; tex(o, d.a, 0); o += "\\right|"; break;
    default: {
      if (d.f == F_LOG) {
        const Nd &b = pool[d.b];
        if (b.t == T_NUM && b.v.n == 10 && b.v.d == 1) o += "\\lg"; else { o += "\\log_{"; tex(o, d.b, 0); o += "}"; }
      } else o += NM[d.f];
      if (a.t == T_X || a.t == T_PI || (a.t == T_NUM && a.v.d == 1 && a.v.n >= 0)) { o += " "; tex(o, d.a, 4); }
      else { o += "("; tex(o, d.a, 0); o += ")"; }
    }
  }
  if (p) o += ")";
}

// ===== дробно-рациональное уравнение: точное решение =====
static P forb[6];
static int nfb;
static bool useSub;   // подстановка: x и y заменяются рациональными функциями одной переменной
static RF subX, subY;
static bool rat(int i, RF &o) {
  const Nd &d = pool[i];
  RF a, b;
  switch (d.t) {
    case T_NUM: o = rk(d.v); return true;
    case T_X: if (useSub) o = subX; else o = {px(), pk({1, 1})}; return true;
    case T_Y: if (!useSub) return false; o = subY; return true;
    case T_NEG: if (!rat(d.a, a)) return false; a.n = pneg(a.n); o = a; return true;
    case T_ADD: if (!rat(d.a, a) || !rat(d.b, b)) return false; o = radd(a, b); return !bad;
    case T_MUL: if (!rat(d.a, a) || !rat(d.b, b)) return false; o = rmul(a, b); return !bad;
    case T_DIV:
      if (!rat(d.a, a) || !rat(d.b, b) || b.n.n < 0) return false;
      if (b.n.n > 0 && nfb < 6) forb[nfb++] = pmonic(b.n);   // нули знаменателя не входят в ОДЗ
      o = rdiv(a, b); return !bad;
    case T_POW: {
      const Nd &e = pool[d.b];
      if (e.t != T_NUM || e.v.d != 1 || e.v.n > MD || e.v.n < -MD || !rat(d.a, a)) return false;
      int k = e.v.n;
      if (k < 0) { if (a.n.n < 0) return false; if (a.n.n > 0 && nfb < 6) forb[nfb++] = pmonic(a.n); const P t = a.n; a.n = a.d; a.d = t; k = -k; }
      o = rk({1, 1});
      for (; k > 0; k--) o = rmul(o, a);
      return !bad;
    }
  }
  return false;
}

struct Root { double v; bool q; Fr r; char t[80]; bool pole; };  // pole: точка, где функция не определена
static int addRoot(Root *o, int n, int mx, double v, bool q, Fr r, const char *t) {
  if (n >= mx) return n;
  o[n].v = v; o[n].q = q; o[n].r = r; o[n].pole = false; strlcpy(o[n].t, t, sizeof o[n].t);
  return n + 1;
}
static int toInt(const P &p, ll *a) {  // целые коэффициенты без общего множителя, старший > 0
  ll L = 1;
  for (int i = 0; i <= p.n; i++) { L = L / gcdl(L, p.c[i].d) * p.c[i].d; if (L > 1000000000000LL) { bad = true; return -1; } }
  ll g = 0;
  for (int i = 0; i <= p.n; i++) { a[i] = (ll)p.c[i].n * (L / p.c[i].d); g = gcdl(g, a[i]); }
  if (g > 1) for (int i = 0; i <= p.n; i++) a[i] /= g;
  if (a[p.n] < 0) for (int i = 0; i <= p.n; i++) a[i] = -a[i];
  return p.n;
}
static int divs(ll n, ll *o, int cap) {
  int c = 0;
  for (ll i = 1; i * i <= n; i++) if (n % i == 0) { if (c < cap) o[c++] = i; if (i != n / i && c < cap) o[c++] = n / i; }
  return c;
}
static bool ratRoot(ll *a, int &m, Fr &root) {  // теорема о рациональных корнях
  static ll d0[300], dm[300];
  const ll A0 = a[0] < 0 ? -a[0] : a[0], AM = a[m] < 0 ? -a[m] : a[m];
  const int n0 = divs(A0, d0, 300), nm = divs(AM, dm, 300);
  if ((long)n0 * nm > 60000) return false;
  for (int i = 0; i < n0; i++) for (int j = 0; j < nm; j++) {
    const ll p = d0[i], q = dm[j];
    if (gcdl(p, q) != 1) continue;
    for (int s = 1; s >= -1; s -= 2) {
      const double r = s * (double)p / (double)q;
      double f = 0, sc = 0;
      for (int k = m; k >= 0; k--) { f = f * r + (double)a[k]; sc = sc * fabs(r) + fabs((double)a[k]); }
      if (fabs(f) > 1e-9 * sc) continue;
      const bool b0 = bad; bad = false;
      const Fr rr = mk(s * p, q);
      Fr acc = mk(a[m], 1), qc[MD + 1];
      for (int k = m - 1; k >= 0; k--) { qc[k] = acc; acc = fadd(fmul(acc, rr), mk(a[k], 1)); }
      const bool okc = !bad && acc.n == 0;
      bad = b0;
      if (!okc) continue;
      P qp = pz(); for (int k = 0; k < m; k++) qp.c[k] = qc[k]; qp.n = m - 1; ptrim(qp);
      root = rr;
      m = toInt(qp, a);
      return true;
    }
  }
  return false;
}
static void radStr(char *b, size_t cap, ll B, ll K, ll M, int sg, ll DEN) {  // (B + sg*K*sqrt(M)) / DEN, сокращённая
  const ll g = gcdl(gcdl(B, K), DEN);
  B /= g; K /= g; DEN /= g;
  char n[60]; int l = 0;
  if (B) l += snprintf(n + l, sizeof n - l, "%lld", B);
  if (sg < 0) n[l++] = '-'; else if (B) n[l++] = '+';
  if (K != 1) l += snprintf(n + l, sizeof n - l, "%lld", K);
  snprintf(n + l, sizeof n - l, "\\sqrt{%lld}", M);
  if (DEN == 1) snprintf(b, cap, "%s", n); else snprintf(b, cap, "\\frac{%s}{%lld}", n, DEN);
}
static void rad(ll d, ll &k, ll &m) { k = 1; m = d; for (ll i = 2; i * i <= m; i++) while (m % (i * i) == 0) { m /= i * i; k *= i; } }  // sqrt(d) = k*sqrt(m)
static int dk(const ll *a, int m, double *rv) {  // все вещественные корни приближённо (метод Дюрана - Кернера)
  double c[MD + 1], zr[MD], zi[MD];
  for (int i = 0; i <= m; i++) c[i] = (double)a[i] / (double)a[m];
  double R = 1;
  for (int i = 0; i < m; i++) R = fmax(R, 1 + fabs(c[i]));
  for (int k = 0; k < m; k++) { const double an = 2 * M_PI * k / m + 0.4; zr[k] = 0.6 * R * cos(an); zi[k] = 0.6 * R * sin(an); }
  for (int it = 0; it < 500; it++) {
    double md = 0;
    for (int k = 0; k < m; k++) {
      double pr = 1, pi = 0;
      for (int i = m - 1; i >= 0; i--) { const double tr = pr * zr[k] - pi * zi[k] + c[i]; pi = pr * zi[k] + pi * zr[k]; pr = tr; }
      double dr = 1, di = 0;
      for (int j = 0; j < m; j++) if (j != k) { const double er = zr[k] - zr[j], ei = zi[k] - zi[j]; const double t = dr * er - di * ei; di = dr * ei + di * er; dr = t; }
      const double den = dr * dr + di * di;
      if (den == 0) continue;
      const double qr = (pr * dr + pi * di) / den, qi = (pi * dr - pr * di) / den;
      zr[k] -= qr; zi[k] -= qi; md = fmax(md, fabs(qr) + fabs(qi));
    }
    if (md < 1e-14) break;
  }
  int n = 0;
  for (int k = 0; k < m; k++) if (fabs(zi[k]) < 1e-6 * (1 + fabs(zr[k]))) {
    double x = zr[k];
    for (int it = 0; it < 4; it++) { double f = 0, df = 0; for (int i = m; i >= 0; i--) { df = df * x + f; f = f * x + (double)a[i]; } if (df != 0) x -= f / df; }
    rv[n++] = x;
  }
  return n;
}
// Все различные вещественные корни многочлена: рациональные, квадратные (радикалы), биквадратные, остальные приближённо
static int psolve(const P &p0, Root *out, int mx) {
  int cnt = 0;
  if (p0.n < 1) return 0;
  ll a[MD + 1];
  int m = toInt(p0, a);
  if (m < 1) return 0;
  while (m >= 1 && a[0] == 0) { for (int i = 0; i < m; i++) a[i] = a[i + 1]; m--; if (!cnt) cnt = addRoot(out, cnt, mx, 0, true, {0, 1}, ""); }
  Fr r;
  while (m >= 1 && ratRoot(a, m, r)) cnt = addRoot(out, cnt, mx, fv(r), true, r, "");
  char t[80];
  if (m == 2) {
    const ll D = a[1] * a[1] - 4 * a[2] * a[0];
    if (D > 0) {
      ll K, M; rad(D, K, M);
      for (int sg = -1; sg <= 1; sg += 2) {
        radStr(t, sizeof t, -a[1], K, M, sg, 2 * a[2]);
        cnt = addRoot(out, cnt, mx, (-a[1] + sg * sqrt((double)D)) / (2.0 * a[2]), false, {0, 1}, t);
      }
    }
  } else if (m == 4 && !a[1] && !a[3]) {  // биквадратное: y = x^2
    const ll D = a[2] * a[2] - 4 * a[4] * a[0];
    if (D >= 0) {
      ll K, M; rad(D, K, M);
      for (int sg = -1; sg <= 1; sg += 2) {
        const double y = (-a[2] + sg * sqrt((double)D)) / (2.0 * a[4]);
        if (y <= 0) continue;
        char yt[64];
        if (M == 1) {  // y - рациональное
          const Fr yq = mk(-a[2] + sg * K, 2 * a[4]);
          if (yq.d == 1) snprintf(yt, sizeof yt, "%d", (int)yq.n); else snprintf(yt, sizeof yt, "\\frac{%d}{%d}", (int)yq.n, (int)yq.d);
        } else radStr(yt, sizeof yt, -a[2], K, M, sg, 2 * a[4]);
        snprintf(t, sizeof t, "\\sqrt{%s}", yt); cnt = addRoot(out, cnt, mx, -sqrt(y), false, {0, 1}, "");
        snprintf(out[cnt - 1].t, sizeof out[cnt - 1].t, "-\\sqrt{%s}", yt);
        cnt = addRoot(out, cnt, mx, sqrt(y), false, {0, 1}, t);
      }
    }
  } else if (m >= 3) {
    double rv[MD];
    const int k = dk(a, m, rv);
    for (int i = 0; i < k; i++) cnt = addRoot(out, cnt, mx, rv[i], false, {0, 1}, "");
  }
  for (int i = 1; i < cnt; i++) { Root x = out[i]; int j = i - 1; while (j >= 0 && out[j].v > x.v) { out[j + 1] = out[j]; j--; } out[j + 1] = x; }
  int w = 0;
  for (int i = 0; i < cnt; i++) if (!w || fabs(out[i].v - out[w - 1].v) > 1e-9 * (1 + fabs(out[i].v))) out[w++] = out[i];
  return w;
}
static char vch = 'x';  // имя переменной в записи ответа (x или y)
static void ptex(String &o, const ll *a, int m) {  // многочлен с целыми коэффициентами
  bool first = true;
  for (int i = m; i >= 0; i--) {
    if (!a[i]) continue;
    const ll c = a[i] < 0 ? -a[i] : a[i];
    if (a[i] < 0) o += "-"; else if (!first) o += "+";
    if (c != 1 || i == 0) pf(o, "%lld", c);
    if (i >= 2) pf(o, "%c^%d", vch, i); else if (i == 1) o += vch;
    first = false;
  }
  if (first) o += "0";
}
static void rootTex(String &o, const Root &r) {
  if (r.q) { fr(o, r.r); if (r.r.d != 1) { o += "\\;"; dec(o, r.v); } }
  else if (r.t[0]) { o += r.t; o += "\\;"; dec(o, r.v); }
  else dec(o, r.v);
}
static void prRoot(String &o, int i, int n, const Root &r) {
  if (n > 1) pf(o, "$%c_%d", vch, i + 1); else pf(o, "$%c", vch);
  if (!r.q && !r.t[0]) { dec(o, r.v); o += "$\n"; return; }
  o += "="; rootTex(o, r); o += "$\n";
}
static bool vanishes(const P &p, double v) { double sc; const double f = pev(p, v, &sc); return fabs(f) <= 1e-9 * (sc + 1e-300) + 1e-12; }

static Root kp[10];   // подходящие корни после ratSolve
static int nkeep;
// Решает n/d = 0 и печатает решение. Возвращает 1 - тождество (любое значение), иначе 0; подходящие корни - в kp[0..nkeep)
static int ratSolve(String &o, RF &rf) {
  nkeep = 0;
  if (rf.n.n < 0) { o += nfb ? "Тождество: подходит любое значение из ОДЗ\n" : "Тождество: подходит любое значение\n"; return 1; }
  static Root rs[10], ex[10];
  if (nfb) {  // ОДЗ: нули знаменателей
    int ne = 0;
    for (int i = 0; i < nfb; i++) { Root t[6]; const int k = psolve(forb[i], t, 6); for (int j = 0; j < k && ne < 10; j++) ex[ne++] = t[j]; }
    for (int i = 1; i < ne; i++) { Root x = ex[i]; int j = i - 1; while (j >= 0 && ex[j].v > x.v) { ex[j + 1] = ex[j]; j--; } ex[j + 1] = x; }
    int w = 0; for (int i = 0; i < ne; i++) if (!w || fabs(ex[i].v - ex[w - 1].v) > 1e-9) ex[w++] = ex[i];
    if (w) { o += "ОДЗ: "; for (int i = 0; i < w; i++) { pf(o, i ? ", $%c\\ne" : "$%c\\ne", vch); if (ex[i].q) fr(o, ex[i].r); else if (ex[i].t[0]) o += ex[i].t; else dec(o, ex[i].v); o += "$"; } o += "\n"; }
  }
  if (rf.n.n == 0) { o += "Решений нет\n"; return 0; }
  ll a[MD + 1];
  const int m = toInt(rf.n, a);
  if (m < 0) { o += "Слишком сложные числа\n"; return 0; }
  o += "Приводим к виду:\n$"; ptex(o, a, m); o += "=0$\n";
  if (m == 2) {
    const ll D = a[1] * a[1] - 4 * a[2] * a[0];
    char pb[24], pc[24];
    snprintf(pb, sizeof pb, a[1] < 0 ? "(%lld)" : "%lld", a[1]); snprintf(pc, sizeof pc, a[0] < 0 ? "(%lld)" : "%lld", a[0]);
    pf(o, "Дискриминант:\n$D=%s^2-4\\cdot%lld\\cdot%s=%lld$\n", pb, a[2], pc, D);
    if (D < 0) { o += "D<0, корней нет\n"; return 0; }
  }
  const int n = psolve(rf.n, rs, 10);
  String xs;
  for (int i = 0; i < n; i++) {
    bool out = false;
    for (int j = 0; j < nfb; j++) if (vanishes(forb[j], rs[i].v)) out = true;
    if (out) { pf(xs, "$%c=", vch); rootTex(xs, rs[i]); xs += "$ не входит в ОДЗ\n"; } else kp[nkeep++] = rs[i];
  }
  if (!nkeep) o += "Корней нет\n"; else { o += "Корни:\n"; for (int i = 0; i < nkeep; i++) prRoot(o, i, nkeep, kp[i]); }
  o += xs;
  return 0;
}

// ===== всё остальное: численно, с узнаванием точного вида =====
static bool fin(double v) { return v == v && fabs(v) < 1e150; }
static double resid(int l, int r, double x, double *sc, double y = 0) {
  const double a = ev(l, x, y), b = ev(r, x, y);
  *sc = fabs(a) + fabs(b) + 1;
  return a - b;
}
// Точная запись числа v (дробь, кратное pi, радикал, логарифм). false - только десятичная запись
static bool recog(String &o, double v, bool piFirst) {
  if (fabs(v) < 1e-7) { o += "0"; return true; }
  const double tol = 1e-7 * (1 + fabs(v));
  for (int pass = 0; pass < 2; pass++) {
    if ((pass == 0) == piFirst) {  // кратное pi
      const double w = v / M_PI;
      for (int q = 1; q <= 36; q++) {
        const double p = round(w * q);
        if (fabs(w - p / q) < 1e-7 && p != 0) {
          const ll pn = (ll)p, g = gcdl(pn, q);
          const ll P2 = pn / g, Q2 = q / g;
          const ll ap = P2 < 0 ? -P2 : P2;
          char ab[24]; if (ap == 1) ab[0] = 0; else snprintf(ab, sizeof ab, "%lld", ap);
          const char *sg = P2 < 0 ? "-" : "";
          if (Q2 == 1) pf(o, "%s%s\\pi ", sg, ab);
          else pf(o, "%s\\frac{%s\\pi }{%lld}", sg, ab, Q2);
          return true;
        }
      }
    } else {  // рациональное
      for (int q = 1; q <= 100; q++) {
        const double p = round(v * q);
        if (fabs(v - p / q) < tol) { const Fr f = mk((ll)p, q); fr(o, f); return true; }
      }
    }
  }
  static const int MS[] = {2, 3, 5, 6, 7, 10, 11, 13, 14, 15, 17, 19, 21, 22, 23, 26, 29, 30};
  static const int CS[] = {1, 2, 3, 4, 6};
  for (int c : CS) for (int b = 1; b <= 9; b++) for (int m : MS) for (int sg = 1; sg >= -1; sg -= 2) {
    const double a = v * c - sg * b * sqrt((double)m);
    const double ra = round(a);
    if (fabs(a - ra) < 1e-6 && fabs(ra) <= 40 && gcdl(gcdl((ll)ra, b), c) == 1) {
      char t[64]; radStr(t, sizeof t, (ll)ra, b, m, sg, c); o += t; return true;
    }
  }
  for (int bs = 0; bs < 5; bs++) {
    static const int BS[] = {2, 3, 5, 10, 0};
    const double lb = BS[bs] ? log((double)BS[bs]) : 1.0;
    for (int n = 2; n <= 99; n++) {
      const double lv = log((double)n) / lb;
      if (fabs(fabs(v) - lv) < 1e-7 * (1 + lv)) {
        if (v < 0) o += "-";
        if (!BS[bs]) pf(o, "\\ln %d", n); else if (BS[bs] == 10) pf(o, "\\lg %d", n); else pf(o, "\\log_{%d}%d", BS[bs], n);
        return true;
      }
    }
  }
  if (fabs(v - M_E) < tol) { o += "e"; return true; }
  if (fabs(v - M_E * M_E) < tol) { o += "e^{2}"; return true; }
  if (fabs(v - 1 / M_E) < tol) { o += "\\frac{1}{e}"; return true; }
  char b[28]; snprintf(b, sizeof b, "%.4f", v);
  char *e = b + strlen(b);
  while (e[-1] == '0') *--e = 0;
  if (e[-1] == '.') *--e = 0;
  o += strcmp(b, "-0") ? b : "0";
  return false;
}
static bool periodic(int l, int r, double T) {
  int ok = 0;
  for (int j = 0; j < 40; j++) {
    const double x = -4.1 + j * 0.2137;
    double s1, s2;
    const double f1 = resid(l, r, x, &s1), f2 = resid(l, r, x + T, &s2);
    if (!fin(f1) && !fin(f2)) continue;
    if (!fin(f1) || !fin(f2)) return false;
    if (fabs(f1 - f2) > 1e-9 * s1) return false;
    ok++;
  }
  return ok >= 12;
}
static const double PTC[] = {M_PI / 6, M_PI / 4, M_PI / 3, M_PI / 2, M_PI, 2 * M_PI, 4 * M_PI, 6 * M_PI};  // возможные периоды
static const char *const PTT[] = {"\\frac{\\pi k}{6}", "\\frac{\\pi k}{4}", "\\frac{\\pi k}{3}", "\\frac{\\pi k}{2}", "\\pi k", "2\\pi k", "4\\pi k", "6\\pi k"};
static const int8_t PHALF[] = {-1, -1, 0, 1, 3, 4, 5, -1};  // период вдвое короче

// Особые точки функции (нули, разрывы, границы области определения) - для чисел и неравенств
static Root cr[42];
static int ncr;
static double snapR(double v) {  // близко к дроби с небольшим знаменателем - берём саму дробь
  for (int q = 1; q <= 100; q++) { const double p = round(v * q); if (fabs(v - p / q) < 1e-9 * (1 + fabs(v))) return p / q; }
  return v;
}
static void addCrit(double v, bool pole) {
  if (ncr >= 40) return;
  cr[ncr].v = pole ? v : snapR(v); cr[ncr].q = false; cr[ncr].r = {0, 1}; cr[ncr].t[0] = 0; cr[ncr].pole = pole;
  ncr++;
}
static void critFinish(double per) {  // отсортировать, склеить повторы (период per > 0 - точки по кругу)
  if (per > 0) for (int i = 0; i < ncr; i++) cr[i].v -= per * floor(cr[i].v / per + 0.5 - 1e-6);
  std::sort(cr, cr + ncr, [](const Root &a, const Root &b) { return a.v < b.v; });
  int w = 0;
  for (int i = 0; i < ncr; i++) {
    if (w && fabs(cr[i].v - cr[w - 1].v) <= 1e-7 * (1 + fabs(cr[i].v))) {
      const bool p = cr[w - 1].pole || cr[i].pole;
      if (!cr[w - 1].q && !cr[w - 1].t[0] && (cr[i].q || cr[i].t[0])) cr[w - 1] = cr[i];
      cr[w - 1].pole = p;
    } else cr[w++] = cr[i];
  }
  if (per > 0 && w > 1 && fabs(cr[w - 1].v - cr[0].v - per) < 1e-6) { cr[0].pole = cr[0].pole || cr[w - 1].pole; w--; }
  ncr = w;
}
static double dres(int l, int r, double x, double h) { double s; return resid(l, r, x + h, &s) - resid(l, r, x - h, &s); }
// Сканирует [lo; hi]: добавляет в cr нули, разрывы, границы области определения, корни чётной кратности
static void critNum(int l, int r, double lo, double hi, int N, int *finc, int *zer) {
  const double h = (hi - lo) / N;
  double xm2 = 0, xm1 = lo, fm2 = NAN, sc;
  double fm1 = resid(l, r, lo, &sc), scm1 = sc;
  for (int i = 1; i <= N && ncr < 40; i++) {
    if (!(i & 1023)) yield();  // не мешаем остальным задачам
    const double x = lo + i * h;
    double s2; const double f = resid(l, r, x, &s2);
    const bool fa = fin(fm1), fb = fin(f);
    if (fb) { if (finc) (*finc)++; if (zer && fabs(f) < 1e-12 * s2) (*zer)++; }
    if (fa && fb && ((fm1 < 0 && f > 0) || (fm1 > 0 && f < 0) || f == 0)) {
      double a = xm1, b = x, fa2 = fm1;
      for (int it = 0; it < 90; it++) {
        const double mid = 0.5 * (a + b), fmid = resid(l, r, mid, &sc);
        if (!fin(fmid)) break;
        if ((fa2 < 0) == (fmid < 0) && fmid != 0) { a = mid; fa2 = fmid; } else b = mid;
      }
      const double xr = 0.5 * (a + b), fr2 = resid(l, r, xr, &sc);
      addCrit(xr, !(fin(fr2) && fabs(fr2) <= 1e-7 * sc));          // не ноль - разрыв
    } else if (fa != fb) {                                          // граница области определения
      double a = fa ? xm1 : x, b = fa ? x : xm1;                    // a - там, где определена
      for (int it = 0; it < 90; it++) { const double mid = 0.5 * (a + b); if (fin(resid(l, r, mid, &sc))) a = mid; else b = mid; }
      addCrit(0.5 * (a + b), false);
    } else if (fa && fb && fin(fm2) && fabs(fm1) <= fabs(fm2) && fabs(fm1) < fabs(f) && fabs(fm1) < 1e-2 * scm1) {  // корень чётной кратности
      double a = xm2, b = x;
      for (int it = 0; it < 100; it++) {
        const double c1 = a + (b - a) * 0.382, c2 = a + (b - a) * 0.618;
        double s;
        if (fabs(resid(l, r, c1, &s)) < fabs(resid(l, r, c2, &s))) b = c2; else a = c1;
      }
      double xr = 0.5 * (a + b);
      const double hd = 1e-5; double da = xr - 1e-4, db = xr + 1e-4;  // уточняем по нулю производной
      double ga = dres(l, r, da, hd), gb = dres(l, r, db, hd);
      if (fin(ga) && fin(gb) && ((ga < 0) != (gb < 0))) {
        for (int it = 0; it < 80; it++) { const double mid = 0.5 * (da + db), gm = dres(l, r, mid, hd); if ((gm < 0) == (ga < 0)) { da = mid; ga = gm; } else db = mid; }
        xr = 0.5 * (da + db);
      }
      const double fr2 = resid(l, r, xr, &sc);
      if (fin(fr2) && fabs(fr2) <= 1e-9 * sc) addCrit(xr, false);
    }
    xm2 = xm1; xm1 = x; fm2 = fm1; fm1 = f; scm1 = s2;
  }
}
static double nrts[80];  // корни последнего численного решения (для графика)
static int nnr;
static double nT;        // период серии (0 - корни по одному)
static void numSolve(String &o, int l, int r) {
  nnr = 0; nT = 0;
  double T = 0; int ti = -1;
  for (int i = 0; i < 8 && ti < 0; i++) if (periodic(l, r, PTC[i])) { T = PTC[i]; ti = i; }
  double lo = -50, hi = 50; int N = 20000;
  if (T > 0) { lo = -1.1 * T; hi = 1.1 * T; N = 12000; }
  double *rts = nrts; int nr = 0;
  ncr = 0;
  int finc = 0, zer = 0;
  critNum(l, r, lo, hi, N, &finc, &zer);
  if (finc && zer * 100 > finc * 95) { o += "Тождество: подходит любое x из области определения\n"; return; }
  for (int i = 0; i < ncr && nr < 78; i++) {  // из особых точек берём нули
    if (cr[i].pole) continue;
    double sc; const double f = resid(l, r, cr[i].v, &sc);
    if (fin(f) && fabs(f) <= 1e-7 * sc) rts[nr++] = cr[i].v;
  }
  auto uniq = [&](double per) {  // отсортировать, убрать повторы (с учётом периода)
    if (per > 0) for (int i = 0; i < nr; i++) rts[i] -= per * floor(rts[i] / per + 0.5 - 1e-6);  // в (-per/2; per/2]
    std::sort(rts, rts + nr);
    int w = 0;
    for (int i = 0; i < nr; i++) {
      if (w && fabs(rts[i] - rts[w - 1]) <= 1e-6) {  // повтор: оставляем более точный
        double s1, s3;
        if (fabs(resid(l, r, rts[i], &s1)) / s1 < fabs(resid(l, r, rts[w - 1], &s3)) / s3) rts[w - 1] = rts[i];
      } else rts[w++] = rts[i];
    }
    if (per > 0 && w > 1 && fabs(rts[w - 1] - rts[0] - per) < 1e-6) w--;
    nr = w;
  };
  uniq(T);
  if (!nr) { o += T > 0 ? "Решений нет\n" : "Корней не найдено (искали на отрезке от -50 до 50)\n"; return; }
  while (T > 0 && nr >= 2 && (nr & 1) == 0 && PHALF[ti] >= 0) {  // серии, повторяющиеся через полпериода, склеиваем
    bool closed = true;
    for (int i = 0; i < nr && closed; i++) {
      double q = rts[i] + T / 2; q -= T * floor(q / T + 0.5 - 1e-6);
      bool f = false; for (int j = 0; j < nr; j++) if (fabs(rts[j] - q) < 1e-6 || fabs(fabs(rts[j] - q) - T) < 1e-6) f = true;
      if (!f) closed = false;
    }
    if (!closed) break;
    T /= 2; ti = PHALF[ti];
    uniq(T);
  }
  nnr = nr; nT = T;
  if (T > 0) {
    o += "Решения:\n";
    static bool used[80], pr[80];
    for (int i = 0; i < nr; i++) used[i] = pr[i] = false;
    for (int i = 0; i < nr; i++)   // пары +-r
      if (rts[i] > 1e-6 && rts[i] < T / 2 - 1e-6) for (int j = 0; j < nr; j++) if (!used[j] && fabs(rts[j] + rts[i]) < 1e-6) { used[j] = used[i] = true; pr[i] = true; break; }
    for (int i = 0; i < nr; i++) {
      if (used[i] && !pr[i]) continue;
      String t; const bool ex = recog(t, rts[i], true);
      if (fabs(rts[i]) < 1e-7) { o += "$x="; o += PTT[ti]; o += "$\n"; continue; }
      o += "$x"; o += ex ? "=" : "\\approx "; o += pr[i] ? "\\pm " : ""; o += t; o += "+"; o += PTT[ti]; o += "$\n";
    }
    o += "k - любое целое число\n";
  } else {
    bool all = true;
    for (int i = 0; i < nr && i < 12; i++) { String t; if (!recog(t, rts[i], false)) all = false; }
    o += all ? "Корни:\n" : "Корни (численно):\n";
    for (int i = 0; i < nr && i < 12; i++) {
      String t; const bool ex = recog(t, rts[i], false);
      if (nr > 1) pf(o, "$x_%d", i + 1); else o += "$x";
      o += ex ? "=" : "\\approx "; o += t;
      if (ex && fabs(rts[i] - round(rts[i])) > 1e-9) { o += "\\;"; dec(o, rts[i]); }
      o += "$\n";
    }
    if (nr > 12) o += "и другие\n";
  }
}

// ===== неравенства и системы условий с одной переменной: метод интервалов =====
static bool sat(int op, double f, double tol) {
  switch (op) {
    case 0: return fabs(f) <= tol;
    case 1: return f < -tol;
    case 2: return f > tol;
    case 3: return f <= tol;
    case 4: return f >= -tol;
  }
  return fabs(f) > tol;
}
static bool allSat(double x) {  // выполняются все условия в точке x
  for (int i = 0; i < ncd; i++) {
    double sc; const double f = resid(cd[i].l, cd[i].r, x, &sc);
    if (!fin(f) || !sat(cd[i].op, f, 1e-9 * sc)) return false;
  }
  return true;
}
static void ptTex(String &o, const Root &r) {  // точка в LaTeX: дробь, радикал или распознанное число
  if (r.q) fr(o, r.r); else if (r.t[0]) o += r.t; else { String t; recog(t, r.v, false); o += t; }
}
static void critRat(const RF &rf) {  // особые точки дробно-рационального выражения: нули числителя и нули знаменателей
  Root t[8];
  int k = psolve(rf.n, t, 8);
  for (int j = 0; j < k && ncr < 40; j++) cr[ncr++] = t[j];
  for (int i = 0; i < nfb; i++) { k = psolve(forb[i], t, 8); for (int j = 0; j < k && ncr < 40; j++) { cr[ncr] = t[j]; cr[ncr].pole = true; ncr++; } }
}
static void perEnd(String &o, double v, int ti) {  // конец промежутка: v + период * k
  if (fabs(v) < 1e-7) { o += PTT[ti]; return; }
  String t; recog(t, v, true); o += t; o += "+"; o += PTT[ti];
}
static void ineqAnswer(String &o, const bool *inI, const bool *inP) {  // собрать ответ из промежутков и отдельных точек
  const int n = ncr, E = 2 * n;
  auto incl = [&](int k) { return (k & 1) ? inP[(k - 1) / 2] : inI[k / 2]; };  // 0: интервал, 1: точка, 2: интервал ...
  String segs, iso; int ns = 0, ni = 0;
  for (int e = 0; e <= E; e++) {
    if (!incl(e)) continue;
    const int s = e;
    while (e + 1 <= E && incl(e + 1)) e++;
    if (s == e && (s & 1)) { iso += ni++ ? ", $x=" : "$x="; ptTex(iso, cr[(s - 1) / 2]); iso += "$"; continue; }
    if (ns++) segs += "\\cup ";
    if (s & 1) { segs += "["; ptTex(segs, cr[(s - 1) / 2]); } else if (s == 0) segs += "(-\\infty"; else { segs += "("; ptTex(segs, cr[s / 2 - 1]); }
    segs += ";\\,";
    if (e & 1) { ptTex(segs, cr[(e - 1) / 2]); segs += "]"; } else if (e / 2 == n) segs += "+\\infty)"; else { ptTex(segs, cr[e / 2]); segs += ")"; }
  }
  if (!ns && !ni) { o += "Ответ: решений нет\n"; return; }
  o += "Ответ: ";
  if (ns) { o += "$x\\in "; o += segs; o += "$"; }
  if (ni) { if (ns) o += " и "; o += iso; }
  o += "\n";
}
static void ineqPer(String &o, double T, int ti) {  // периодические условия: промежутки на одном периоде + период * k
  const int k = ncr;
  if (!k) { o += allSat(0.137) ? "Ответ: $x\\in(-\\infty;+\\infty)$\n" : "Ответ: решений нет\n"; return; }
  static bool inc[84];
  for (int i = 0; i < k; i++) {
    inc[2 * i] = !cr[i].pole && allSat(cr[i].v);
    const double b = i + 1 < k ? cr[i + 1].v : cr[0].v + T;
    inc[2 * i + 1] = allSat(0.5 * (cr[i].v + b));
  }
  const int L = 2 * k;
  int s0 = -1;
  for (int j = 0; j < L; j++) if (!inc[j]) { s0 = j; break; }
  if (s0 < 0) { o += "Ответ: $x\\in(-\\infty;+\\infty)$\n"; return; }
  String segs, iso; int ns = 0, ni = 0;
  for (int m = 1; m < L; m++) {
    if (!inc[(s0 + m) % L]) continue;
    const int ms = m;
    while (m + 1 < L && inc[(s0 + m + 1) % L]) m++;
    const int is = (s0 + ms) % L, ie = (s0 + m) % L;
    const double ss = s0 + ms >= L ? T : 0, se = s0 + m >= L ? T : 0;
    double lv = cr[is / 2].v + ss, uv = lv;
    if (!(ms == m && !(is & 1))) {
      if (ie & 1) { const int i = (ie - 1) / 2; uv = (i + 1 < k ? cr[i + 1].v : cr[0].v + T) + se; } else uv = cr[ie / 2].v + se;
    }
    const double sh = T * floor(0.5 * (lv + uv) / T + 0.5 - 1e-6);   // сдвигаем на целое число периодов: промежуток ближе к нулю
    lv -= sh; uv -= sh;
    if (ms == m && !(is & 1)) { iso += ni++ ? ", $x=" : "$x="; perEnd(iso, lv, ti); iso += "$"; continue; }
    if (ns++) segs += "\\cup ";
    segs += (is & 1) ? "(" : "[";
    perEnd(segs, lv, ti);
    segs += ";\\,";
    perEnd(segs, uv, ti);
    segs += (ie & 1) ? ")" : "]";
  }
  if (!ns && !ni) { o += "Ответ: решений нет\n"; return; }
  o += "Ответ: ";
  if (ns) { o += "$x\\in "; o += segs; o += "$"; }
  if (ni) { if (ns) o += " и "; o += iso; }
  o += "\nk - любое целое число\n";
}
static const char *const OPT[] = {"=", "<", ">", "\\leq ", "\\geq ", "\\neq "};
static void ineqSolve(String &o) {
  o += ncd > 1 ? "Система:\n" : cd[0].op ? "Неравенство:\n" : "Уравнение:\n";
  for (int i = 0; i < ncd; i++) { o += "$"; tex(o, cd[i].l, 0); o += OPT[cd[i].op]; tex(o, cd[i].r, 0); o += "$\n"; }
  ncr = 0;
  bool allRat = true;
  for (int i = 0; i < ncd; i++) {
    RF rf; nfb = 0; bad = false;
    const int E = pool[cd[i].r].t == T_NUM && !pool[cd[i].r].v.n ? cd[i].l : nn(T_ADD, cd[i].l, nn(T_NEG, cd[i].r));
    if (np >= NMAX - 1 || !rat(E, rf) || bad) { allRat = false; break; }
    critRat(rf);
  }
  double T = 0; int ti = -1;
  if (allRat) critFinish(0);
  else {
    ncr = 0; bad = false;
    for (int i = 0; i < 8 && ti < 0; i++) { bool all = true; for (int c = 0; c < ncd && all; c++) all = periodic(cd[c].l, cd[c].r, PTC[i]); if (all) { T = PTC[i]; ti = i; } }
    for (int c = 0; c < ncd; c++) { if (T > 0) critNum(cd[c].l, cd[c].r, -1.1 * T, 1.1 * T, 12000, nullptr, nullptr); else critNum(cd[c].l, cd[c].r, -50, 50, 20000, nullptr, nullptr); }
    critFinish(T);
  }
  if (allRat) {  // ОДЗ и особые точки
    bool any = false;
    for (int i = 0; i < ncr; i++) if (cr[i].pole) { o += any ? ", $x\\ne" : "ОДЗ: $x\\ne"; ptTex(o, cr[i]); o += "$"; any = true; }
    if (any) o += "\n";
    if (ncr && ncr <= 8) { o += "Особые точки:"; for (int i = 0; i < ncr; i++) { o += i ? ", $" : " $"; ptTex(o, cr[i]); o += "$"; } o += "\n"; }
  }
  if (T > 0) { ineqPer(o, T, ti); return; }
  bool inI[43], inP[42];
  const int n = ncr;
  for (int i = 0; i <= n; i++) {
    if (!n) { inI[0] = false; static const double TP[] = {0.137, 1.7, -2.3, 10.5}; for (double t : TP) { double sc; if (fin(resid(cd[0].l, cd[0].r, t, &sc))) { inI[0] = allSat(t); break; } } }
    else inI[i] = allSat(i == 0 ? cr[0].v - 1 : i == n ? cr[n - 1].v + 1 : 0.5 * (cr[i - 1].v + cr[i].v));
  }
  for (int i = 0; i < n; i++) inP[i] = !cr[i].pole && allSat(cr[i].v);
  ineqAnswer(o, inI, inP);
}

// ===== система двух уравнений с x и y =====
struct Aff { Fr a, b, c; bool ok; };  // a*x + b*y + c = 0
static Fr toFr(double v, bool &ok) {
  for (ll q = 1; q <= 1000; q++) { const double p = round(v * q); if (fabs(v - p / q) < 1e-9 * (1 + fabs(v))) return mk((ll)p, q); }
  ok = false; return {0, 1};
}
static Aff affine(const Cond &cn) {  // уравнение линейное по x и y?
  Aff A; A.a = A.b = A.c = {0, 1}; A.ok = true;
  auto fxy = [&](double x, double y) { double s; return resid(cn.l, cn.r, x, &s, y); };
  const double c0 = fxy(0, 0), a = fxy(1, 0) - c0, b = fxy(0, 1) - c0;
  if (!fin(c0) || !fin(a) || !fin(b)) { A.ok = false; return A; }
  static const double PT[][2] = {{2.3, -1.7}, {-3.1, 4.4}, {0.7, 0.9}, {5.5, -2.2}, {-1.3, -0.4}, {7.1, 6.3}};
  for (const auto &p : PT) {
    const double v = fxy(p[0], p[1]), q = a * p[0] + b * p[1] + c0;
    if (!fin(v) || fabs(v - q) > 1e-9 * (1 + fabs(v) + fabs(q))) { A.ok = false; return A; }
  }
  A.a = toFr(a, A.ok); A.b = toFr(b, A.ok); A.c = toFr(c0, A.ok);
  return A;
}
static void aInt(const Aff &A, ll &a, ll &b, ll &c) {  // целые коэффициенты: a*x + b*y = c
  ll L = 1;
  L = L / gcdl(L, A.a.d) * A.a.d; L = L / gcdl(L, A.b.d) * A.b.d; L = L / gcdl(L, A.c.d) * A.c.d;
  a = (ll)A.a.n * (L / A.a.d); b = (ll)A.b.n * (L / A.b.d); c = -(ll)A.c.n * (L / A.c.d);
  const ll g = gcdl(gcdl(a, b), c);
  if (g > 1) { a /= g; b /= g; c /= g; }
  if (a < 0 || (!a && b < 0)) { a = -a; b = -b; c = -c; }
}
static void lterm(String &o, ll k, const char *v, bool &first) {
  if (!k) return;
  const ll a = k < 0 ? -k : k;
  if (k < 0) o += "-"; else if (!first) o += "+";
  if (a != 1) pf(o, "%lld", a);
  o += v; first = false;
}
static void linEq(String &o, ll a, ll b, ll c) { bool f = true; o += "$"; lterm(o, a, "x", f); lterm(o, b, "y", f); pf(o, "=%lld$\n", c); }
struct Coord { double v; bool hasFr; Fr f; const char *tx; };
static void coordOut(String &o, const Coord &c, bool &allEx) {
  if (c.hasFr) { fr(o, c.f); return; }
  if (c.tx && *c.tx) { o += c.tx; return; }
  String t; const bool e = recog(t, c.v, false);
  if (!e) { o += "\\approx "; allEx = false; }
  o += t;
}
static void pairOut(String &o, const Coord &x, const Coord &y, bool &allEx) {
  o += "$("; coordOut(o, x, allEx); o += ";\\,"; coordOut(o, y, allEx); o += ")$\n";
}
static Coord cFr(Fr f) { return {fv(f), true, f, nullptr}; }
static Coord cNum(double v) { return {v, false, {0, 1}, nullptr}; }
static Coord cRoot(const Root &r) { return r.q ? cFr(r.r) : Coord{r.v, false, {0, 1}, r.t}; }
static void sysCramer(String &o, const Aff &A0, const Aff &A1) {
  ll a1, b1, c1, a2, b2, c2;
  aInt(A0, a1, b1, c1); aInt(A1, a2, b2, c2);
  o += "Приводим к виду:\n"; linEq(o, a1, b1, c1); linEq(o, a2, b2, c2);
  const ll D = a1 * b2 - a2 * b1, Dx = c1 * b2 - c2 * b1, Dy = a1 * c2 - a2 * c1;
  pf(o, "Определители:\n$\\Delta=%lld$, $\\Delta_x=%lld$, $\\Delta_y=%lld$\n", D, Dx, Dy);
  if (!D) {
    if (!Dx && !Dy && (a1 || b1 || a2 || b2)) o += "Уравнения равносильны: бесконечно много решений\n"; else o += "Решений нет\n";
    return;
  }
  const Fr x = mk(Dx, D), y = mk(Dy, D);
  o += "$x=\\frac{\\Delta_x}{\\Delta}="; fr(o, x); o += "$\n$y=\\frac{\\Delta_y}{\\Delta}="; fr(o, y); o += "$\n";
  o += "Ответ: $("; fr(o, x); o += ";\\,"; fr(o, y); o += ")$\n";
}
static void polyFr(String &o, const P &p, char v) {  // многочлен с дробными коэффициентами
  bool first = true;
  for (int i = p.n; i >= 0; i--) {
    const Fr c = p.c[i];
    if (!c.n) continue;
    const Fr a = {c.n < 0 ? -c.n : c.n, c.d};
    if (c.n < 0) o += "-"; else if (!first) o += "+";
    if (i == 0 || a.n != 1 || a.d != 1) fr(o, a);
    if (i >= 2) pf(o, "%c^%d", v, i); else if (i == 1) o += v;
    first = false;
  }
  if (first) o += "0";
}
static void ratTex(String &o, const RF &r, char v) {
  if (r.d.n == 0) polyFr(o, r.n, v);
  else { o += "\\frac{"; polyFr(o, r.n, v); o += "}{"; polyFr(o, r.d, v); o += "}"; }
}
static double evalRF(const RF &r, double x) { const double d = pev(r.d, x); return d == 0 ? NAN : pev(r.n, x) / d; }
static bool evalRFx(const RF &r, Fr x, Fr &out) {  // точное значение
  const bool b0 = bad; bad = false;
  Fr nv = {0, 1}, dv = {0, 1};
  for (int i = r.n.n; i >= 0; i--) nv = fadd(fmul(nv, x), r.n.c[i]);
  for (int i = r.d.n; i >= 0; i--) dv = fadd(fmul(dv, x), r.d.c[i]);
  const bool ok = !bad && dv.n != 0;
  if (ok) out = fdiv(nv, dv);
  const bool ok2 = ok && !bad;
  bad = b0;
  return ok2;
}
// Выразить y (forY) или x из условия E=0, если оно линейно по этой переменной: E = g + b*var, ответ -g/b - дробно-рациональная функция другой переменной
static bool isolate(int E, bool forY, RF &out) {
  const RF zero = rk({0, 1}), one = rk({1, 1}), var = {px(), pk({1, 1})};
  RF g, h;
  useSub = true; nfb = 0; bad = false;
  subX = forY ? var : zero; subY = forY ? zero : var;
  bool ok = rat(E, g);
  subX = forY ? var : one; subY = forY ? one : var;
  ok = ok && rat(E, h);
  useSub = false;
  if (!ok || bad) return false;
  const RF ng = {pneg(g.n), g.d};
  const RF b = radd(h, ng);
  if (b.n.n < 0 || bad) return false;
  static const double PT[][2] = {{2.3, -1.7}, {-3.1, 4.4}, {0.7, 0.9}, {5.5, -2.2}, {-1.3, -0.4}, {7.1, 6.3}};
  for (const auto &p : PT) {   // проверка: условие действительно линейно по этой переменной
    const double w = forY ? p[0] : p[1], u = forY ? p[1] : p[0];
    const double v = ev(E, p[0], p[1]), q = evalRF(g, w) + evalRF(b, w) * u;
    if (!fin(v) || !fin(q) || fabs(v - q) > 1e-8 * (1 + fabs(v) + fabs(q))) return false;
  }
  out = rdiv(ng, b);
  return !bad;
}
static bool sysTry(String &o, int Edef, int Eoth, bool forY) {
  RF iso, rf;
  if (!isolate(Edef, forY, iso)) return false;
  const RF var = {px(), pk({1, 1})};
  useSub = true; subX = forY ? var : iso; subY = forY ? iso : var; nfb = 0; bad = false;
  const bool ok = np < NMAX - 1 && rat(Eoth, rf) && !bad;
  useSub = false;
  if (!ok) return false;
  o += forY ? "Выражаем $y=" : "Выражаем $x="; ratTex(o, iso, forY ? 'x' : 'y'); o += "$ и подставляем в другое уравнение.\n";
  vch = forY ? 'x' : 'y';
  const int ident = ratSolve(o, rf);
  vch = 'x';
  if (ident) { o += "Бесконечно много решений: $"; o += forY ? "y=" : "x="; ratTex(o, iso, forY ? 'x' : 'y'); o += "$\n"; return true; }
  if (!nkeep) { o += "Решений нет\n"; return true; }
  o += "Решения:\n";
  bool allEx = true;
  for (int i = 0; i < nkeep; i++) {
    const Root &t = kp[i];
    Fr ev2; Coord other;
    if (t.q && evalRFx(iso, t.r, ev2)) other = cFr(ev2); else other = cNum(evalRF(iso, t.v));
    if (forY) pairOut(o, cRoot(t), other, allEx); else pairOut(o, other, cRoot(t), allEx);
  }
  return true;
}
static void sysNewton(String &o) {  // остальные системы: метод Ньютона из сетки начальных точек
  static double sx[16], sy[16];
  int ns = 0;
  auto fxy = [&](double x, double y, double &f1, double &f2, double &sc) { double s1, s2; f1 = resid(cd[0].l, cd[0].r, x, &s1, y); f2 = resid(cd[1].l, cd[1].r, x, &s2, y); sc = s1 + s2; return fin(f1) && fin(f2); };
  for (double x0 = -20; x0 <= 20 && ns < 14; x0 += 2.5) for (double y0 = -20; y0 <= 20 && ns < 14; y0 += 2.5) {
    yield();
    double x = x0 + 0.0137, y = y0 - 0.0091, f1, f2, sc;
    bool ok = false;
    for (int it = 0; it < 80; it++) {
      if (!fxy(x, y, f1, f2, sc)) break;
      if (fabs(f1) + fabs(f2) < 1e-13 * sc) { ok = true; break; }
      const double h = 1e-7 * (1 + fabs(x)), k = 1e-7 * (1 + fabs(y));
      double g1, g2, g3, g4, s;
      if (!fxy(x + h, y, g1, g2, s) || !fxy(x, y + k, g3, g4, s)) break;
      const double a11 = (g1 - f1) / h, a21 = (g2 - f2) / h, a12 = (g3 - f1) / k, a22 = (g4 - f2) / k;
      const double det = a11 * a22 - a12 * a21;
      if (fabs(det) < 1e-16) break;
      const double dx = (f1 * a22 - f2 * a12) / det, dy = (a11 * f2 - a21 * f1) / det;
      x -= dx; y -= dy;
      if (fabs(x) > 1e4 || fabs(y) > 1e4) break;
    }
    if (!ok) continue;
    bool dup = false;
    for (int i = 0; i < ns; i++) if (fabs(sx[i] - x) < 1e-5 && fabs(sy[i] - y) < 1e-5) dup = true;
    if (!dup) { sx[ns] = x; sy[ns] = y; ns++; }
  }
  if (!ns) { o += "Решений не найдено (искали при |x|, |y| до 20)\n"; return; }
  for (int i = 1; i < ns; i++) { const double ax = sx[i], ay = sy[i]; int j = i - 1; while (j >= 0 && (sx[j] > ax + 1e-9 || (fabs(sx[j] - ax) <= 1e-9 && sy[j] > ay))) { sx[j + 1] = sx[j]; sy[j + 1] = sy[j]; j--; } sx[j + 1] = ax; sy[j + 1] = ay; }
  String body; bool allEx = true;
  for (int i = 0; i < ns; i++) pairOut(body, cNum(sx[i]), cNum(sy[i]), allEx);
  o += allEx ? "Решения:\n" : "Решения (приближённо):\n"; o += body;
}
static void sysSolve(String &o) {
  o += "Система:\n";
  for (int i = 0; i < 2; i++) { o += "$"; tex(o, cd[i].l, 0); o += "="; tex(o, cd[i].r, 0); o += "$\n"; }
  const Aff A0 = affine(cd[0]), A1 = affine(cd[1]);
  if (A0.ok && A1.ok) { sysCramer(o, A0, A1); return; }
  int E[2];
  for (int i = 0; i < 2; i++) E[i] = pool[cd[i].r].t == T_NUM && !pool[cd[i].r].v.n ? cd[i].l : nn(T_ADD, cd[i].l, nn(T_NEG, cd[i].r));
  const bool aff[2] = {A0.ok, A1.ok};
  for (int pass = 0; pass < 2; pass++)  // сначала выражаем из линейного уравнения, потом из любого
    for (int d = 0; d < 2; d++) for (int fy = 1; fy >= 0; fy--) {
      if (pass == 0 && !aff[d]) continue;
      if (np >= NMAX - 8) break;
      if (sysTry(o, E[d], E[1 - d], fy)) return;
    }
  sysNewton(o);
}

static int solveCnt;
// ===== график: y = f(x) или любое уравнение с x и y; точки на нём =====
static int gN = -1, gZ = -1;   // явная функция y=f(x): узел f и узел нуля
static int gL = -1, gR = -1;   // неявная кривая l = r
static bool gImp;
static char gSrc[100];
static int gStamp;
static double gmx[16], gmy[16];
static int gnm;
static bool gSet(const char *src, const char *&err) {
  bad = false; np = 0; nfb = 0; useSub = false; perr = nullptr; absD = 0; ps = src; gMode = 0;
  int l = pExpr(), r = -1;
  skp();
  bool eqs = false;
  if (!perr && *ps == '=') { ps++; r = pExpr(); skp(); eqs = true; }
  if (!perr && *ps) perr = "Лишние символы";
  if (!perr && np >= NMAX - 2) perr = "Слишком длинная формула";
  if (perr) { err = perr; gN = gL = -1; gSrc[0] = 0; return false; }
  const bool yl = hasV(l, T_Y), yr = eqs && hasV(r, T_Y);
  bool imp = false; int f = l;
  if (eqs) { if (pool[l].t == T_Y && !yr) f = r; else if (pool[r].t == T_Y && !yl) f = l; else imp = true; }
  else if (yl) { imp = true; r = nnum({0, 1}); }
  gImp = imp;
  if (imp) { gL = l; gR = r; gN = -1; } else { gN = f; gL = gR = -1; }
  gZ = nnum({0, 1});
  strlcpy(gSrc, src, sizeof gSrc);
  gStamp = solveCnt;
  return true;
}
static void gEnsure() { if (gSrc[0] && gStamp != solveCnt) { const char *e; gSet(gSrc, e); } }
static bool gImplicit() { return gImp; }
static double gEval(double x) { return gN < 0 ? NAN : ev(gN, x); }
static double gF(double x, double y) { return gL < 0 ? NAN : ev(gL, x, y) - ev(gR, x, y); }  // левая часть минус правая (неявная кривая)
static double gPeriod() { if (gN < 0) return 0; for (int i = 0; i < 8; i++) if (periodic(gN, gZ, PTC[i])) return PTC[i]; return 0; }
static void coordApprox(String &o, const Coord &c, bool &allEx) {  // дробь + приближённо
  coordOut(o, c, allEx);
  if (c.hasFr && c.f.d != 1) { o += "\\;"; dec(o, c.v); }
}
// Значение по x ("x=2", "2") или x по значению y ("y=4"). Заполняет gmx/gmy - точки для отметки на графике
static String gQuery(const char *src) {
  String o; gnm = 0;
  gStamp = -1; gEnsure();  // заново разобрать формулу: так узлов всегда хватает
  if (gN < 0 && gL < 0) { o = "Сначала введите формулу"; return o; }
  while (*src == ' ') src++;
  bool yMode = false; const char *rhs = src;
  if (isalpha((uint8_t)*src)) { const char *q = src + 1; while (*q == ' ') q++; if (*q == '=') { yMode = *src == 'y' || *src == 'Y'; rhs = q + 1; } }
  perr = nullptr; absD = 0; ps = rhs; useSub = false; bad = false; nfb = 0; gMode = 0;
  const int e = pExpr(); skp();
  if (!perr && *ps) perr = "Лишние символы";
  if (!perr && (hasX(e) || hasV(e, T_Y))) perr = "Здесь нужно число";
  if (perr) { o = perr; o += "\nПример: x=2 или y=4"; return o; }
  const double v = ev(e, 0);
  if (!fin(v)) { o = "Не понял число\nПример: x=2 или y=4"; return o; }
  RF cv; Fr vF = {0, 1}; bool vEx = false;
  nfb = 0; bad = false;
  if (rat(e, cv) && !bad && cv.n.n <= 0 && cv.d.n <= 0) { vF = cv.n.n < 0 ? Fr{0, 1} : cv.n.c[0]; vEx = true; }
  bad = false; nfb = 0;
  const Coord cv2 = vEx ? cFr(vF) : cNum(v);
  bool allEx = true;
  if (gImp) {  // неявная кривая: подставляем одну переменную, ищем другую
    const int Ed = nn(T_ADD, gL, nn(T_NEG, gR));
    o += yMode ? "Значение $y=" : "Значение $x="; coordApprox(o, cv2, allEx); o += "$\n";
    if (vEx) {
      useSub = true; nfb = 0; bad = false;
      const RF cst = rk(vF), var = {px(), pk({1, 1})};
      subX = yMode ? var : cst; subY = yMode ? cst : var;
      RF rf;
      const bool ok = np < NMAX - 1 && rat(Ed, rf) && !bad;
      useSub = false;
      if (ok) {
        vch = yMode ? 'x' : 'y';
        const int ident = ratSolve(o, rf);
        vch = 'x';
        if (ident) { o += "Подходит любое значение: прямая лежит на кривой\n"; return o; }
        if (nkeep) o += "Точки кривой:\n";
        for (int i = 0; i < nkeep; i++) {
          if (yMode) pairOut(o, cRoot(kp[i]), cv2, allEx); else pairOut(o, cv2, cRoot(kp[i]), allEx);
          if (gnm < 16) { gmx[gnm] = yMode ? kp[i].v : v; gmy[gnm] = yMode ? v : kp[i].v; gnm++; }
        }
        return o;
      }
      bad = false; nfb = 0;
    }
    gMode = yMode ? 2 : 1; gFix = v;   // численно: ищем нули по другой переменной
    ncr = 0;
    critNum(gL, gR, -50, 50, 20000, nullptr, nullptr);
    critFinish(0);
    double rs[16]; int n = 0;
    for (int i = 0; i < ncr && n < 16; i++) { if (cr[i].pole) continue; double sc; const double f = resid(gL, gR, cr[i].v, &sc); if (fin(f) && fabs(f) <= 1e-7 * sc) rs[n++] = cr[i].v; }
    gMode = 0;
    if (!n) { o += "Точек нет\n"; return o; }
    o += "Точки кривой (численно):\n";
    for (int i = 0; i < n; i++) {
      if (i < 6) { if (yMode) pairOut(o, cNum(rs[i]), cv2, allEx); else pairOut(o, cv2, cNum(rs[i]), allEx); }
      if (gnm < 16) { gmx[gnm] = yMode ? rs[i] : v; gmy[gnm] = yMode ? v : rs[i]; gnm++; }
    }
    return o;
  }
  if (!yMode) {
    const double yv = gEval(v);
    if (!fin(yv)) { o += "При этом x функция не определена\n"; return o; }
    Fr yF = {0, 1}; bool yEx = false;
    if (vEx) { RF rf; if (rat(gN, rf) && !bad) yEx = evalRFx(rf, vF, yF); bad = false; nfb = 0; }
    const Coord cy = yEx ? cFr(yF) : cNum(yv);
    o += "Точка графика:\n$x="; coordApprox(o, cv2, allEx);
    o += "$\n$y="; coordApprox(o, cy, allEx);
    o += "$\n"; o += "Координаты: "; pairOut(o, cv2, cy, allEx);
    gmx[0] = v; gmy[0] = yv; gnm = 1;
    return o;
  }
  o += "Значение: $y="; coordApprox(o, cv2, allEx); o += "$\n";
  const int E = nn(T_ADD, gN, nn(T_NEG, e));
  RF rf; nfb = 0; bad = false;
  if (np < NMAX - 1 && rat(E, rf) && !bad) {
    const int ident = ratSolve(o, rf);
    if (ident) { o += "Любое x: график совпадает с этой прямой\n"; return o; }
    if (nkeep) o += "Точки графика:\n";
    for (int i = 0; i < nkeep; i++) { pairOut(o, cRoot(kp[i]), cv2, allEx); if (gnm < 16) { gmx[gnm] = kp[i].v; gmy[gnm] = v; gnm++; } }
    return o;
  }
  bad = false; nfb = 0;
  numSolve(o, gN, e);
  if (nT <= 0) {
    if (nnr) o += "Точки графика:\n";
    for (int i = 0; i < nnr && i < 6; i++) pairOut(o, cNum(nrts[i]), cv2, allEx);
    for (int i = 0; i < nnr && gnm < 16; i++) { gmx[gnm] = nrts[i]; gmy[gnm] = v; gnm++; }
  } else {
    for (int i = 0; i < nnr; i++) for (int k = -6; k <= 6 && gnm < 16; k++) { const double x = nrts[i] + k * nT; if (fabs(x) < 60) { gmx[gnm] = x; gmy[gnm] = v; gnm++; } }
  }
  return o;
}

static String solve(const char *src) {
  String o;
  solveCnt++;
  bad = false; nfb = 0; useSub = false; vch = 'x'; np = 0; perr = nullptr; absD = 0; ncd = 0; ps = src;
  for (;;) {  // условия: уравнение, неравенство или несколько через ;
    if (ncd >= 3) { perr = "Не больше трёх условий"; break; }
    Cond &c = cd[ncd];
    c.l = pExpr(); skp();
    bool has = true; c.op = 0;
    if (*ps == '=') ps++;
    else if (*ps == '<') { ps++; if (*ps == '=') { ps++; c.op = 3; } else c.op = 1; }
    else if (*ps == '>') { ps++; if (*ps == '=') { ps++; c.op = 4; } else c.op = 2; }
    else if (*ps == '!' && ps[1] == '=') { ps += 2; c.op = 5; }
    else if (u3(ps, 0xE2, 0x89, 0xA4)) { ps += 3; c.op = 3; }
    else if (u3(ps, 0xE2, 0x89, 0xA5)) { ps += 3; c.op = 4; }
    else if (u3(ps, 0xE2, 0x89, 0xA0)) { ps += 3; c.op = 5; }
    else has = false;
    c.r = has ? pExpr() : nnum({0, 1});
    ncd++; skp();
    if (perr) break;
    if (*ps == ';') { ps++; skp(); if (!*ps) break; continue; }
    break;
  }
  if (!perr && *ps) perr = "Лишние символы";
  if (perr) { o = perr; o += "\nПримеры: (x2-3x)/(x-4)=12/(x-4)\nx2-5x+6<0; sin(x)=0.5\nx+y=5; x-y=1"; return o; }
  bool anyY = false;
  for (int i = 0; i < ncd; i++) anyY = anyY || hasV(cd[i].l, T_Y) || hasV(cd[i].r, T_Y);
  if (anyY) {
    if (ncd != 2) { o = "С переменными x и y нужна система из двух уравнений через ; например: x+y=5; x-y=1"; return o; }
    if (cd[0].op || cd[1].op) { o = "Для x и y пока только системы уравнений"; return o; }
    sysSolve(o); return o;
  }
  if (ncd > 1 || cd[0].op) { ineqSolve(o); return o; }
  const int l = cd[0].l, r = cd[0].r;
  o += "Уравнение:\n$"; tex(o, l, 0); o += "="; tex(o, r, 0); o += "$\n";
  if (!hasX(l) && !hasX(r)) { const double a = ev(l, 0), b = ev(r, 0); o += fin(a) && fin(b) && fabs(a - b) < 1e-9 * (1 + fabs(a)) ? "Верное равенство\n" : "Неверное равенство\n"; return o; }
  const int E = pool[r].t == T_NUM && !pool[r].v.n ? l : nn(T_ADD, l, nn(T_NEG, r));
  RF rf;
  if (np < NMAX - 1 && rat(E, rf) && !bad) { ratSolve(o, rf); return o; }
  bad = false;
  numSolve(o, l, r);
  return o;
}
}  // namespace eq

// ---- График y = f(x) или кривая F(x, y) = 0: масштаб по осям одинаковый (1:1), автомасштаб, ручной масштаб, отмеченные точки
class Grapher {
 public:
  double cx = 0, cy = 0, sc = 6;  // центр окна (в единицах графика) и масштаб: пикселей на единицу, одинаково по x и y
  bool autoMode = true;           // автомасштаб (иначе масштаб изменён вручную)
  int nm = 0;                     // отмеченные точки
  double mx[16], my[16];

  void reset() { autoMode = true; nm = 0; fit(); }
  void setMarks() { nm = eq::gnm; for (int i = 0; i < nm; i++) { mx[i] = eq::gmx[i]; my[i] = eq::gmy[i]; } }
  void zoom(int dir) {  // dir > 0 - приблизить, < 0 - отдалить (от центра окна)
    const double ns = sc * (dir > 0 ? 1.25 : 0.8);
    if (ns < 1e-6 || ns > 1e7) return;
    autoMode = false; sc = ns;
  }
  // Автомасштаб: окно подбирается так, чтобы кривая поместилась, а масштаб по x и y был один и тот же
  void fit() {
    eq::gEnsure();
    if (eq::gImplicit()) { fitImplicit(); return; }
    const double T = eq::gPeriod();
    double Wd = 10;
    if (T > 0) Wd = T <= 2 * M_PI + 1e-9 ? 2 * M_PI : T;
    double lo = -Wd, hi = Wd;
    int nl = 0, nr = 0;
    for (int i = 0; i < 64; i++) { const double x = lo + (hi - lo) * (i + 0.5) / 64; if (eq::fin(eq::gEval(x))) (x < 0 ? nl : nr)++; }
    if (nl * 5 < 32 && nr * 2 >= 32) { lo = -0.2 * Wd; hi = 1.8 * Wd; }        // слева функция не определена (корень, ln)
    else if (nr * 5 < 32 && nl * 2 >= 32) { lo = -1.8 * Wd; hi = 0.2 * Wd; }
    static double v[256];
    int c = 0;
    for (int i = 0; i < 256; i++) { const double y = eq::gEval(lo + (hi - lo) * i / 255.0); if (eq::fin(y) && fabs(y) < 1e9) v[c++] = y; }
    cx = 0.5 * (lo + hi);
    const double sx = (W - 1) / (hi - lo);       // масштаб, при котором весь x-диапазон помещается
    if (c < 2) { cy = c ? v[0] : 0; sc = sx; return; }
    std::sort(v, v + c);
    double l = v[(int)(0.03 * (c - 1))], h = v[(int)(0.97 * (c - 1) + 0.5)];
    double span = h - l;
    if (span < 1e-9 * (1 + fabs(l))) { l -= 1; h += 1; span = 2; }
    const double pad = 0.08 * span;
    double s = (H - 1) / (span + 2 * pad);       // и весь y-диапазон
    cy = 0.5 * (l + h);
    if (s > sx) s = sx;
    const double smin = (T > 0 ? 0.8 : 0.5) * sx;
    if (s < smin) {                              // функция слишком "вытянута": показываем окрестность центра вместо крошечного графика
      s = smin;
      const double y0 = eq::gEval(cx);
      cy = eq::fin(y0) ? y0 : v[c / 2];
    }
    sc = s;
  }
  void draw(Oled &o) {
    eq::gEnsure();
    o.setTextSize(1); o.setTextColor(WHITE);
    const double hx = 0.5 * (W - 1), hy = 0.5 * (H - 1);
    auto PX = [&](double x) { return (x - cx) * sc + hx; };
    auto PY = [&](double y) { return hy - (y - cy) * sc; };
    const double xmin = cx - hx / sc, xmax = cx + hx / sc, ymin = cy - hy / sc, ymax = cy + hy / sc;
    const bool ax = ymin <= 0 && ymax >= 0, ay = xmin <= 0 && xmax >= 0;
    const int y0 = ax ? (int)lround(PY(0)) : H - 2, x0 = ay ? (int)lround(PX(0)) : 1;
    if (ax) for (int x = 0; x < W; x += 2) o.drawPixel(x, y0, 1);   // оси пунктиром
    if (ay) for (int y = 0; y < H; y += 2) o.drawPixel(x0, y, 1);
    const double st = tickStep(22 / sc);                              // деления: одинаковый шаг по обеим осям
    int it = 0;
    for (double t = ceil(xmin / st) * st; t <= xmax && it < 40; t += st, it++) o.drawFastVLine((int)lround(PX(t)), y0 - 1, 3, WHITE);
    it = 0;
    for (double t = ceil(ymin / st) * st; t <= ymax && it < 40; t += st, it++) o.drawFastHLine(x0 - 1, (int)lround(PY(t)), 3, WHITE);
    if (eq::gImplicit()) drawImplicit(o);
    else drawExplicit(o);
    for (int i = 0; i < nm; i++) {  // отмеченные точки
      const double px = PX(mx[i]), py = PY(my[i]);
      if (px >= -3 && px < W + 3 && py >= -3 && py < H + 3) o.drawRect((int)lround(px) - 2, (int)lround(py) - 2, 5, 5);
    }
    // масштаб в правом нижнем углу: сколько пикселей в одной единице (1:5 - единица = 5 пикселей)
    char b[20], n1[12];
    if (sc >= 1) { num(n1, sc); snprintf(b, sizeof b, "1:%s", n1); } else { num(n1, 1 / sc); snprintf(b, sizeof b, "%s:1", n1); }
    const int w = (int)strlen(b) * 6;
    o.fillRect(W - w - 3, H - 9, w + 3, 9, BLACK);
    o.setCursor(W - w - 1, H - 8); o.print(b);
  }

 private:
  static const int W = 128, H = 64;  // экран целиком: 128 x 64

  static void num(char *b, double v) { if (v >= 1000) snprintf(b, 12, "%.0f", v); else snprintf(b, 12, "%.3g", v); }
  static double tickStep(double target) {  // шаг делений 1, 2 или 5 * 10^k, не меньше target
    const double mag = pow(10.0, floor(log10(target))), n = target / mag;
    return (n <= 1 ? 1 : n <= 2 ? 2 : n <= 5 ? 5 : 10) * mag;
  }
  void drawExplicit(Oled &o) {
    const double hx = 0.5 * (W - 1), hy = 0.5 * (H - 1);
    int pxi = 0, pyi = 0; double py1 = 0, yprev = 0;
    bool pv = false;
    for (int col = 0; col < W; col++) {
      const double x = cx + (col - hx) / sc, y = eq::gEval(x);
      bool v = eq::fin(y);
      const double py = v ? hy - (y - cy) * sc : 0;
      if (v && fabs(py) > 3000) v = false;
      if (v) {
        const int pyr = (int)lround(py);
        bool join = pv;
        if (join && fabs(py - py1) > H) {  // большой скачок: разрыв (полюс) или просто крутой участок?
          const double ym = eq::gEval(x - 0.5 / sc);
          if (!eq::fin(ym) || ((ym - yprev) * (ym - y) > 0 && fabs(ym) > fabs(yprev) && fabs(ym) > fabs(y))) join = false;
        }
        if (join) o.drawLine(pxi, pyi, col, pyr); else o.drawPixel(col, pyr, 1);
        pxi = col; pyi = pyr; py1 = py; yprev = y;
      }
      pv = v;
    }
  }
  // Неявная кривая F(x, y) = 0: метод "марширующих квадратов" по ячейкам 2x2 пикселя
  void drawImplicit(Oled &o) {
    const int C = 2, NX = (W + C - 1) / C + 1, NY = (H + C - 1) / C + 1;
    const double hx = 0.5 * (W - 1), hy = 0.5 * (H - 1);
    static double ra[70], rb[70];
    double *top = ra, *bot = rb;
    auto val = [&](int gi, int gj) { return eq::gF(cx + (gi * C - hx) / sc, cy - (gj * C - hy) / sc); };
    for (int i = 0; i < NX; i++) top[i] = val(i, 0);
    for (int j = 0; j + 1 < NY; j++) {
      for (int i = 0; i < NX; i++) bot[i] = val(i, j + 1);
      for (int i = 0; i + 1 < NX; i++) {
        const double a = top[i], b = top[i + 1], c = bot[i + 1], d = bot[i];
        if (!eq::fin(a) || !eq::fin(b) || !eq::fin(c) || !eq::fin(d)) continue;
        const int m = (a > 0 ? 8 : 0) | (b > 0 ? 4 : 0) | (c > 0 ? 2 : 0) | (d > 0 ? 1 : 0);
        if (m == 0 || m == 15) continue;
        const double px0 = i * C, py0 = j * C;
        // точка пересечения ребра e (0 верх, 1 право, 2 низ, 3 лево) с кривой; false - ребро у разрыва
        auto E = [&](int e, double &px, double &py) {
          double u, w, t, qx, qy;
          if (e == 0) { u = a; w = b; t = u / (u - w); px = px0 + t * C; py = py0; }
          else if (e == 1) { u = b; w = c; t = u / (u - w); px = px0 + C; py = py0 + t * C; }
          else if (e == 2) { u = d; w = c; t = u / (u - w); px = px0 + t * C; py = py0 + C; }
          else { u = a; w = d; t = u / (u - w); px = px0; py = py0 + t * C; }
          qx = cx + (px - hx) / sc; qy = cy - (py - hy) / sc;
          const double f = eq::gF(qx, qy);
          return eq::fin(f) && fabs(f) <= fmax(fabs(u), fabs(w));   // у полюса значение растёт, а не стремится к нулю
        };
        auto S = [&](int e1, int e2) { double x1, y1, x2, y2; if (E(e1, x1, y1) && E(e2, x2, y2)) o.drawLine((int)lround(x1), (int)lround(y1), (int)lround(x2), (int)lround(y2)); };
        const bool cp = (a + b + c + d) > 0;  // знак в центре (для седловых ячеек)
        switch (m) {
          case 1: S(3, 2); break;
          case 2: S(2, 1); break;
          case 3: S(3, 1); break;
          case 4: S(0, 1); break;
          case 5: if (cp) { S(0, 3); S(2, 1); } else { S(0, 1); S(3, 2); } break;
          case 6: S(0, 2); break;
          case 7: S(0, 3); break;
          case 8: S(0, 3); break;
          case 9: S(0, 2); break;
          case 10: if (cp) { S(0, 1); S(2, 3); } else { S(0, 3); S(2, 1); } break;
          case 11: S(0, 1); break;
          case 12: S(3, 1); break;
          case 13: S(2, 1); break;
          case 14: S(3, 2); break;
        }
      }
      double *t = top; top = bot; bot = t;
    }
  }
  // Автомасштаб неявной кривой: ищем, в каком окне кривая помещается целиком
  void fitImplicit() {
    static const double RS[] = {0.3, 1, 3, 10, 30, 100, 300, 1000, 3000, 10000};
    double rFirst = 0, fx0 = 0, fx1 = 0, fy0 = 0, fy1 = 0;
    bool fits = false;
    for (double R : RS) {
      double bx0 = 1e300, bx1 = -1e300, by0 = 1e300, by1 = -1e300;
      const int N = 40; const double h = 2 * R / N;
      static double row[2][41];
      int cur = 0;
      for (int i = 0; i <= N; i++) row[0][i] = eq::gF(-R + i * h, -R);
      auto add = [&](double x, double y) { bx0 = fmin(bx0, x); bx1 = fmax(bx1, x); by0 = fmin(by0, y); by1 = fmax(by1, y); };
      for (int i = 0; i < N; i++) { const double a = row[0][i], b = row[0][i + 1]; if (eq::fin(a) && eq::fin(b) && ((a > 0) != (b > 0))) add(-R + i * h + h * a / (a - b), -R); }
      for (int j = 1; j <= N; j++) {
        const double y = -R + j * h;
        const int nx = cur ^ 1;
        for (int i = 0; i <= N; i++) row[nx][i] = eq::gF(-R + i * h, y);
        for (int i = 0; i <= N; i++) {
          const double a = row[cur][i], b = row[nx][i];
          if (eq::fin(a) && eq::fin(b) && ((a > 0) != (b > 0))) add(-R + i * h, y - h + h * a / (a - b));
          if (i < N) { const double c = row[nx][i + 1]; if (eq::fin(b) && eq::fin(c) && ((b > 0) != (c > 0))) add(-R + i * h + h * b / (b - c), y); }
        }
        cur = nx;
      }
      if (bx1 < bx0) continue;  // на этом окне кривой нет
      if (!rFirst) rFirst = R;
      fx0 = bx0; fx1 = bx1; fy0 = by0; fy1 = by1;
      if (fmax(fabs(bx0), fabs(bx1)) < 0.92 * R && fmax(fabs(by0), fabs(by1)) < 0.92 * R) { fits = true; break; }
    }
    if (fits) {
      const double w = fmax(fx1 - fx0, 1e-6) * 1.15, hh = fmax(fy1 - fy0, 1e-6) * 1.15;
      cx = 0.5 * (fx0 + fx1); cy = 0.5 * (fy0 + fy1);
      sc = fmin((W - 1) / w, (H - 1) / hh);
      return;
    }
    double half = rFirst ? rFirst * 8 : 10;      // кривая уходит в бесконечность - берём спокойное окно
    if (half < 5) half = 5; else if (half > 20) half = 20;
    cx = 0; cy = 0; sc = (W - 1) / (2 * half);
  }
};

class Hub {
 public:
  enum Item { FLAPPY, TETRIS, MARIO, AI, AIMEM, MODEL, NETTEST, SOLVE, GRAPH, FLIP, RGB, RGBPIN, BATSHOW, RESUME, VOLT, WIFI, DELETE, COUNT };
  struct Info { bool flip, rgb, pin, bat, aiOk; int bF, bT, bM; bool resume; };
  void open() { sel = 0; off = 0; osec = -1; }
  void move(int d) { sel = (sel + d + COUNT) % COUNT; }
  int selected() const { return sel; }
  void draw(Oled &o, const Info &in) const {
    static const char *const TAB[4] = {"ИГРЫ", "НЕЙРО", "МАТ", "ОПЦИИ"};
    static const uint8_t TX[4] = {0, 31, 68, 93}, TW[4] = {30, 36, 24, 35}, FIRST[4] = {FLAPPY, AI, SOLVE, FLIP}, CNT[4] = {3, 4, 2, 8};
    static const char *const LBL[COUNT] = {"Flappy Bird", "Tetris", "Super Mario", "Чат без памяти", "Чат с памятью", "Модель ИИ", "Проверка связи", "Решатель", "График", "Поворот 180", "RGB подсветка", "Закреплять RGB", "Показ заряда", "Сохр. стр.", "Напряжение", "Настройки Wi-Fi", "Удалить файлы"};
    static const uint8_t IC[COUNT][7] = {
      {0x1C, 0x3E, 0x7A, 0x7F, 0x3E, 0x1C, 0x00},  // птица
      {0x60, 0x60, 0x7E, 0x1E, 0x1E, 0x06, 0x06},  // фигуры
      {0x1C, 0x3E, 0x6B, 0x7F, 0x1C, 0x1C, 0x1C},  // гриб
      {0x7F, 0x41, 0x55, 0x41, 0x7F, 0x30, 0x20},  // облачко чата
      {0x7F, 0x41, 0x5D, 0x41, 0x7F, 0x30, 0x20},  // облачко с памятью
      {0x5F, 0x00, 0x5F, 0x00, 0x5F, 0x00, 0x00},  // список моделей
      {0x3E, 0x41, 0x1C, 0x22, 0x08, 0x08, 0x00},  // проверка связи
      {0x1F, 0x10, 0x10, 0x10, 0x50, 0x20, 0x00},  // корень (математика)
      {0x41, 0x42, 0x44, 0x48, 0x50, 0x60, 0x7F},  // график
      {0x08, 0x1C, 0x3E, 0x00, 0x3E, 0x1C, 0x08},  // перевернуть
      {0x08, 0x2A, 0x1C, 0x77, 0x1C, 0x2A, 0x08},  // свет
      {0x1C, 0x22, 0x22, 0x7F, 0x77, 0x77, 0x7F},  // замок
      {0x1C, 0x3E, 0x22, 0x22, 0x3E, 0x3E, 0x3E},  // батарейка
      {0x7C, 0x42, 0x5A, 0x42, 0x5A, 0x42, 0x7C},  // книга
      {0x0E, 0x1C, 0x38, 0x3E, 0x0E, 0x18, 0x20},  // молния
      {0x3E, 0x41, 0x1C, 0x22, 0x08, 0x08, 0x00},  // Wi-Fi
      {0x1C, 0x7F, 0x22, 0x2A, 0x2A, 0x22, 0x3E}}; // корзина
    const int sec = sel <= MARIO ? 0 : sel <= NETTEST ? 1 : sel <= GRAPH ? 2 : 3, VIS = 6;
    const int k = sel - FIRST[sec];
    if (sec != osec) { osec = sec; off = 0; }  // в разделе больше 6 пунктов - список прокручивается
    if (k < off) off = k; else if (k >= off + VIS) off = k - VIS + 1;
    for (int t = 0; t < 4; t++) {  // вкладки разделов
      int x = TX[t], w = TW[t], tx = x + (w - 6 * u8::length(TAB[t])) / 2;
      if (t == sec) { ro_rect(o, x + 1, 0, x + w - 2, 7, OLED_FILL); ro_rect(o, x, 1, x + w - 1, 7, OLED_FILL); o.setTextColor(BLACK, WHITE); }
      ro_cur(o, tx, 0);
      o.print(TAB[t]);
      o.setTextColor(WHITE);
    }
    ro_rect(o, 0, 11, 127, 11, OLED_FILL);
    for (int j = 0; j < VIS && off + j < CNT[sec]; j++) {  // пункты раздела: страницы 2..7
      int it = FIRST[sec] + off + j, page = 2 + j, y = page * 8;
      bool s = it == sel;
      int col = s ? OLED_CLEAR : OLED_FILL;
      if (s) { ro_rect(o, 1, y, 126, y + 7, OLED_FILL); ro_rect(o, 0, y + 1, 127, y + 6, OLED_FILL); o.setTextColor(BLACK, WHITE); }
      for (int r = 0; r < 7; r++) for (int c = 0; c < 7; c++) if (IC[it][r] & (0x40 >> c)) o.drawPixel(3 + c, y + r, col);
      ro_cur(o, 14, page);
      o.print(LBL[it]);
      if (it <= MARIO) {  // рекорд справа
        char b[12];
        snprintf(b, sizeof b, "%d", it == FLAPPY ? in.bF : it == TETRIS ? in.bT : in.bM);
        ro_cur(o, 124 - 6 * (int)strlen(b), page);
        o.print(b);
      }
      o.setTextColor(WHITE);
      if (it >= FLIP && it <= RESUME) {  // переключатель
        bool on = it == FLIP ? in.flip : it == RGB ? in.rgb : it == RGBPIN ? in.pin : it == BATSHOW ? in.bat : in.resume;
        int x0 = 111, ky = y + 2;
        ro_rect(o, x0 + 1, y, x0 + 11, y, col); ro_rect(o, x0 + 1, y + 6, x0 + 11, y + 6, col);
        ro_rect(o, x0, y + 1, x0, y + 5, col); ro_rect(o, x0 + 12, y + 1, x0 + 12, y + 5, col);
        if (on) { ro_rect(o, x0 + 1, y + 1, x0 + 11, y + 5, col); ro_rect(o, x0 + 8, ky, x0 + 10, ky + 2, s ? OLED_FILL : OLED_CLEAR); }
        else ro_rect(o, x0 + 2, ky, x0 + 4, ky + 2, col);
      }
    }
    if (CNT[sec] > VIS) ro_rect(o, 126, 16 + 48 * off / CNT[sec], 127, 16 + 48 * (off + VIS) / CNT[sec] - 1, OLED_FILL);  // полоса прокрутки
  }

 private:
  int sel = 0;
  mutable int off = 0, osec = -1;
};

// Решатель уравнений берёт много стека: считаем в отдельной задаче (если не вышло создать - прямо здесь)
struct EqJob { String (*fn)(const char *); const char *src; String out; volatile bool done; };
static void eqTask(void *p) { EqJob *j = (EqJob *)p; j->out = j->fn(j->src); j->done = true; vTaskDelete(nullptr); }
static String eqRun(String (*fn)(const char *), const char *src) {
  EqJob j{fn, src, String(), false};
  if (xTaskCreate(eqTask, "eq", 12288, &j, 1, nullptr) != pdPASS) return fn(src);
  while (!j.done) delay(5);
  return j.out;
}
static String eqSolve(const char *src) { return eqRun(eq::solve, src); }

// Подсказка для ИИ: отвечать коротко и писать формулы в LaTeX-подмножестве, которое умеет рисовать библиотека razeOLED
static const char AI_SYS[] = R"SYS(Ты помощник на маленьком OLED-экране 128x64. Отвечай кратко и по делу на языке вопроса, без эмодзи. Можно оформлять markdown: **жирный**, *курсив*, `код`, заголовки через #, списки через - . Таблицы и блоки кода ``` не используй.
Любую математику и формулы пиши в LaTeX строго между одиночными знаками доллара, например $x=\frac{-b\pm\sqrt{D}}{2a}$ (не используй $$ и \( \)), каждая формула в одной строке. Разрешено только: \frac{a}{b}, \sqrt{x}, \sqrt[3]{x}, x^2, x^{n+1}, x_i, a_{12}, \sum_{i=1}^{n}, \prod, \int_a^b, \lim_{x\to0}, \log_2 x, \ln, \sin, \cos, \tan, \overline{AB}, \vec{a}, \left( ... \right), \text{слова}, греческие буквы (\alpha \beta \gamma \delta \pi \theta \lambda \mu \sigma \omega), символы \pm \cdot \times \div \neq \leq \geq \approx \to \Rightarrow \infty \in \cup \cap \angle. Не используй \begin, \end, \mathbb, \mathcal, \boxed, таблицы и окружения. Обычные числа и слова пиши без знаков доллара.)SYS";

class App : public WebHooks {
 public:
  App() : web(settings, files, *this) {}

  void begin() {
    Serial.begin(9600);
    randomSeed(micros());
    up.begin(cfg::PIN_UP);
    down.begin(cfg::PIN_DOWN);
    ok.begin(cfg::PIN_OK);
    oled.setMonospace(true);  // моноширинный шрифт: 6 px на символ, 21 символ в строке
    oled.setWrap(false);      // переносы строк делает сама программа
    if (!oled.begin(cfg::PIN_SDA, cfg::PIN_SCL, 0x3C, 128, 64, 400000)) Serial.println("OLED не найден");
    if (!LittleFS.begin(true)) Serial.println("Ошибка LittleFS");
    else if (LittleFS.exists(voice::PATH)) LittleFS.remove(voice::PATH);
    WiFi.mode(WIFI_OFF);
    web.setup();
    settings.load();
    rgbOn = settings.rgbBoot;
    files.openAt(settings.lastFile);
    restoreView();
    oled.setBrightness(settings.brightness);
    applyOrientation();
    analogSetPinAttenuation(cfg::PIN_BAT, ADC_11db);
    battLoad();
    battAt = millis();
    lastActivity = millis();
    draw();
  }

  void loop() {
    uint32_t now = millis();
    up.update(now);
    down.update(now);
    ok.update(now);

    rgbTick(now);
    if (dark && (up.stable || down.stable || ok.stable)) {  // пробуждение экрана (подсветка работала всё время)
      dark = false; oled.power(true); justWoke = true; lastActivity = now; draw();
    }
    if (web.active()) web.service();
    else if (!dark && settings.sleepEnabled && settings.sleepTimeoutMs() > 0 && now - lastActivity >= settings.sleepTimeoutMs()) {
      if (rgbOn) { oled.power(false); dark = true; }  // со светодиодом лёгкий сон не используем - он бы замер
      else enterLightSleep();
    }

    if (battUpdate(now) && !dark && ((settings.batShow && (state == ST_LIST || state == ST_MARK)) || state == ST_BATT)) draw();
    handleButtons(now);
    if (state == ST_FLAPPY) {
      lastActivity = now;
      if (flappy.tick(now)) draw();
      if (flappy.best > settings.best) { settings.best = flappy.best; settings.touch(now); }
    }
    if (state == ST_TETRIS) {
      lastActivity = now;
      if (tetris.tick(now)) draw();
      if (tetris.best > settings.tetBest) { settings.tetBest = tetris.best; settings.touch(now); }
    }
    if (state == ST_MARIO) {
      lastActivity = now;
      if (mario.tick(now)) draw();
      if (mario.best > settings.marBest) { settings.marBest = mario.best; settings.touch(now); }
    }
    if (state == ST_VIDEO) { lastActivity = now; if (video.tick(now)) draw(); }  // видео .hv
    if (state == ST_MODEL && modelSel < settings.nModels && u8::length(settings.models[modelSel]) > 18 && now - modelScrollAt > cfg::SCROLL_MS) { modelScrollAt = now; modelScroll++; draw(); }  // бегущая строка модели
    if (state == ST_AIMOD && u8::length(cat::at(cat::PROV[provSel], aiModSel).name) > 11 && now - modelScrollAt > cfg::SCROLL_MS) { modelScrollAt = now; modelScroll++; draw(); }  // бегущая строка в каталоге
    if (state == ST_MSRC) { char v[48]; curLabel(v, sizeof v); if (u8::length(v) > 21 && now - modelScrollAt > cfg::SCROLL_MS) { modelScrollAt = now; modelScroll++; draw(); } }  // бегущая строка в подвале меню модели
    if (state == ST_PRESET && settings.nPresets && u8::length(settings.presets[presetSel]) > 20 && now - modelScrollAt > cfg::SCROLL_MS) { modelScrollAt = now; modelScroll++; draw(); }  // бегущая строка заготовки
    if (state == ST_WSCAN && scanSel < nNets && u8::length(nets[scanSel].ssid) > 17 && now - modelScrollAt > cfg::SCROLL_MS) { modelScrollAt = now; modelScroll++; draw(); }  // бегущая строка имени сети
    if (state == ST_AIKB && kb.tick(now)) draw();  // мигающий курсор
    if (state == ST_PROMPT) {
      lastActivity = now;  // во время суфлёра не засыпаем
      if (!promptPaused && now - promptLast >= (uint32_t)settings.promptCs * 10UL) {
        promptLast = now;
        if (!reader.promptAdvance()) exitPrompt(); else draw();
      }
    }
    if ((state == ST_LIST || state == ST_MARK) && files.tickScroll(now)) draw();
    settings.tick(now);
    delay(5);
  }

  // WebHooks
  void filesChanged() override { files.refresh(); }
  void displayChanged() override { applyOrientation(); draw(); }
  void sleepChanged() override { lastActivity = millis(); }

 private:
  enum State { ST_LIST, ST_VIEW, ST_WIFI, ST_CALC, ST_MARK, ST_CONFIRM, ST_FLAPPY, ST_TETRIS, ST_PROMPT, ST_MARIO, ST_AIKB, ST_HUB, ST_BATT, ST_WSET, ST_MODEL, ST_VIDEO, ST_MSRC, ST_AIPROV, ST_AIMOD, ST_PRESET, ST_WSCAN, ST_WCHOICE, ST_GRAPH };

  Oled oled;
  Settings settings;
  FileBrowser files;
  Reader reader;
  Calculator calc;
  FlappyBird flappy;
  Tetris tetris;
  Mario mario;
  AiKeyboard kb;
  Grapher graph;
  char gFormula[96] = "";   // формула графика (для возврата к вводу)
  bool viewToGraph = false;  // экран с текстом закрывается возвратом на график
  Hub hub;
  VideoPlayer video;
  bool aiAnswer = false, aiSaved = false;  // показан ответ ИИ / он уже сохранён в файлы
  bool backHub = false;  // запуск из меню 0000: выход возвращает в меню
  bool aiMem = false;  // чат с памятью истории
  enum KbTarget { KT_CHAT, KT_AP_SSID, KT_AP_PASS, KT_STA_SSID, KT_STA_PASS, KT_MODEL_NEW, KT_EQ, KT_GRAPH, KT_GVAL };
  KbTarget kbTarget = KT_CHAT;  // что вводим общей клавиатурой
  int wsetSel = 0, modelSel = 0, modelOff = 0, modelScroll = 0;
  uint32_t modelScrollAt = 0;
  int srcSel = 0, provSel = 0, aiModSel = 0, aiModOff = 0, presetSel = 0, presetOff = 0;
  struct Net { char ssid[33]; int8_t rssi; bool open; };  // найденные сети для выбора
  Net nets[16];
  int nNets = 0, scanSel = 0, scanOff = 0, wchSel = 0;
  bool kbBackSrc = false;  // ввод своей модели начат из выбора источника
  const char *uiMsg = nullptr;  // короткое сообщение в нижней строке экранов Wi-Fi и модели
  struct Turn { PsStr q, a; };  // история чата - в PSRAM
  Turn aiHist[cfg::AI_HIST_N];
  int aiHistN = 0;
  bool aiView = false;  // после ответа ИИ вернуться к клавиатуре
  WebUI web;
  Button up, down, ok;
  State state = ST_LIST;
  uint32_t lastActivity = 0;
  bool promptPaused = false, promptArm = false;
  uint32_t promptLast = 0;
  uint32_t bothSince = 0;
  bool bothHeld = false;
  bool justWoke = false;
  bool rgbOn = false, dark = false;
  uint32_t rgbLast = 0;
  int rgbHue = 0;

  // плавная радуга на встроенном светодиоде: полный круг ~10 с
  void rgbTick(uint32_t now) {
    if (!rgbOn || now - rgbLast < 20) return;
    rgbLast = now;
    rgbHue = (rgbHue + 3) % 1536;
    int f = rgbHue % 256, u = f, d = 255 - f, r, g, b;
    switch (rgbHue / 256) {
      case 0: r = 255; g = u; b = 0; break;
      case 1: r = d; g = 255; b = 0; break;
      case 2: r = 0; g = 255; b = u; break;
      case 3: r = 0; g = d; b = 255; break;
      case 4: r = u; g = 0; b = 255; break;
      default: r = 255; g = 0; b = d; break;
    }
    neopixelWrite(cfg::PIN_RGB, r * 64 / 255, g * 64 / 255, b * 64 / 255);  // яркость 64/255
  }
  bool bothDone = false;
  int confirmSel = 1;  // 0 = Да, 1 = Нет

  void applyOrientation() { oled.flip(settings.leftHanded); }

  void draw() {
    oled.clear();
    switch (state) {
      case ST_LIST: case ST_MARK: files.draw(oled, settings.batShow ? 3 : 0); if (settings.batShow) drawBattIcon(113, 0); break;
      case ST_VIDEO: video.draw(oled); break;
      case ST_WSET: drawWset(); break;
      case ST_MODEL: drawModel(); break;
      case ST_MSRC: drawMsrc(); break;
      case ST_PRESET: drawPreset(); break;
      case ST_WSCAN: drawWscan(); break;
      case ST_WCHOICE: drawWchoice(); break;
      case ST_AIPROV: drawAiProv(); break;
      case ST_AIMOD: drawAiMod(); break;
      case ST_BATT: drawBattScreen(); break;
      case ST_CONFIRM: drawConfirm(); break;
      case ST_FLAPPY: flappy.draw(oled); break;
      case ST_TETRIS: tetris.draw(oled); break;
      case ST_MARIO: mario.draw(oled); break;
      case ST_AIKB: kb.draw(oled); break;
      case ST_HUB: hub.draw(oled, Hub::Info{settings.leftHanded, rgbOn, settings.rgbBoot, settings.batShow, settings.aiReady(), settings.best, settings.tetBest, settings.marBest, settings.resume}); break;
      case ST_VIEW: case ST_PROMPT: reader.draw(oled); break;
      case ST_WIFI: drawWifiInfo(); break;
      case ST_CALC: calc.draw(oled); break;
      case ST_GRAPH: graph.draw(oled); break;
    }
    oled.display();
  }

  float battV = 0, battSaved = 0;  // battV - показываемое напряжение
  int battPct = 0, battLastPct = -1, battLastCv = -1;
  uint32_t battAt = 0;
  bool battReady = false;  // первый замер сделан

  // типовая кривая LiPo (350 мАч, небольшой ток): 3.5 В = 1%, 4.15 В = 100%
  static int battPercent(float v) {
    static const float V[] = {3.20f, 3.35f, 3.45f, 3.52f, 3.58f, 3.63f, 3.68f, 3.73f, 3.79f, 3.86f, 3.93f, 4.0f};
    static const int P[] = {1, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    const int N = sizeof V / sizeof V[0];
    if (v <= V[0]) return 1;
    if (v >= V[N - 1]) return 100;
    int i = 1;
    while (v > V[i]) i++;
    return P[i - 1] + (int)((v - V[i - 1]) / (V[i] - V[i - 1]) * (P[i] - P[i - 1]) + 0.5f);
  }

  void battSave() {
    File f = LittleFS.open(cfg::BAT_PATH, "w");
    if (f) { f.printf("%.3f\n", battV); f.close(); }
    battSaved = battV;
  }

  void battLoad() {  // значение, которое было на экране до выключения (показывается до первого замера)
    if (!LittleFS.exists(cfg::BAT_PATH)) return;
    File f = LittleFS.open(cfg::BAT_PATH, "r");
    if (!f) return;
    const float v = f.parseFloat();
    f.close();
    if (v >= cfg::BAT_MIN_OK && v <= cfg::BAT_MAX_OK) { battV = battSaved = v; battPct = battPercent(v); }
  }

  // первый замер через 2 с после старта, дальше каждые 5 с - текущее значение, без усреднения;
  // true - значение на экране изменилось
  bool battUpdate(uint32_t now) {
    if (now - battAt < (battReady ? cfg::BAT_STEP_MS : cfg::BAT_FIRST_MS)) return false;
    battAt = now;
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(cfg::PIN_BAT);  // 16 отсчётов - только против шума АЦП
    const float v = settings.calibrate(sum / 16.0f * cfg::BAT_RATIO / 1000.0f);  // калибровка из веб-настроек
    if (v < cfg::BAT_MIN_OK || v > cfg::BAT_MAX_OK) return false;  // мусор (заряд, выключатель): остаётся прежнее значение
    battReady = true;
    battV = v;
    if (fabsf(battV - battSaved) >= 0.03f) battSave();
    battPct = battPercent(battV);
    const int cv = (int)(battV * 100 + 0.5f);
    const bool changed = battPct != battLastPct || cv != battLastCv;
    battLastPct = battPct; battLastCv = cv;
    return changed;
  }

  void drawBattIcon(int x, int y) {  // 15x7: корпус 13 + носик 2
    ro_rect(oled, x, y, x + 12, y + 6, OLED_FILL);
    ro_rect(oled, x + 1, y + 1, x + 11, y + 5, OLED_CLEAR);
    ro_rect(oled, x + 13, y + 2, x + 14, y + 4, OLED_FILL);
    int w = (battPct * 9 + 50) / 100;
    if (battPct > 0 && w < 1) w = 1;
    ro_rect(oled, x + 2, y + 2, x + 1 + w, y + 4, OLED_FILL);
  }

  void drawBattScreen() {
    char b[32];
    ro_cur(oled, 0, 0); oled.print("Напряжение");
    ro_rect(oled, 4, 14, 116, 38, OLED_FILL);    // корпус
    ro_rect(oled, 6, 16, 114, 36, OLED_CLEAR);
    ro_rect(oled, 117, 21, 121, 31, OLED_FILL);  // носик
    int w = battPct * 105 / 100;
    if (battPct > 0 && w < 1) w = 1;
    if (w > 0) ro_rect(oled, 8, 18, 7 + w, 34, OLED_FILL);
    if (battV < 1.0f) { ro_cur(oled, 31, 6); oled.print("нет данных"); }
    else {
      snprintf(b, sizeof b, "~%d мАч из %d", battPct * cfg::BAT_MAH / 100, cfg::BAT_MAH);
      ro_cur(oled, (128 - 6 * u8::length(b)) / 2, 5); oled.print(b);
      snprintf(b, sizeof b, "%.2f В   %d%%", battV, battPct);
      ro_cur(oled, (128 - 6 * u8::length(b)) / 2, 6); oled.print(b);
    }
    ro_cur(oled, 0, 7); oled.print("ОК - назад");
  }

  // ---- настройки Wi-Fi: строфа 1 - точка доступа, строфа 2 - сеть для ИИ
  void drawWset() {
    static const char *const H[2] = {"ТОЧКА ДОСТУПА", "СЕТЬ ДЛЯ ИИ"};
    const char *val[4] = {
      settings.ssid, settings.pass,
      settings.staSsid, settings.staPass
    };

    for (int g = 0; g < 2; g++) {
      const int hp = g * 4;

      // Заголовок без инверсии
      ro_cur(oled, (128 - 6 * u8::length(H[g])) / 2, hp);
      oled.print(H[g]);

      // Разделительная линия под заголовком
      oled.drawLine(0, hp * 8 + 7, 127, hp * 8 + 7);

      for (int r = 0; r < 2; r++) {
        const int i = g * 2 + r;
        const int page = hp + 1 + r;

        char v[24], b[40];

        if (!val[i][0]) strlcpy(v, "нет", sizeof v);
        else if (r == 1) {
          int n = min((int)strlen(val[i]), 12);
          memset(v, '*', n);
          v[n] = 0;
        }
        else u8::copy(v, sizeof v, val[i], 0, 15);

        snprintf(b, sizeof b, "%s%s", r ? "Пароль: " : "Имя: ", v);

        // Выделение выбранного поля оставляем инверсией
        if (i == wsetSel) {
          ro_rect(oled, 0, page * 8, 127, page * 8 + 7, OLED_FILL);
          oled.setTextColor(BLACK, WHITE);
        }

        ro_cur(oled, 2, page);
        oled.print(b);
        oled.setTextColor(WHITE);
      }
    }
  }

  // ---- выбор модели ИИ: * - активная, последняя строка - ввод новой
  void drawModel() {
    // Заголовок без инверсии
    ro_cur(oled, 37, 0);
    oled.print("МОДЕЛЬ ИИ");

    // Разделительная линия под заголовком
    oled.drawLine(0, 7, 127, 7);

    const int cnt = settings.nModels + 1;

    for (int j = 0; j < 6 && modelOff + j < cnt; j++) {
      const int i = modelOff + j, page = 1 + j;
      char b[32], v[24];

      if (i < settings.nModels) {
        const char *m = settings.models[i];
        if (i == modelSel && u8::length(m) > 18) {  // бегущая строка у выбранной модели
          char lp[cfg::MODEL_LEN * 2 + 8];
          snprintf(lp, sizeof lp, "%s    %s", m, m);
          u8::copy(v, sizeof v, lp, modelScroll % (u8::length(m) + 4), 18);
        } else u8::copy(v, sizeof v, m, 0, 18);
        snprintf(b, sizeof b, "%c %s",
          !strcmp(settings.models[i], settings.model) ? '*' : ' ', v);
      } else {
        strlcpy(b, "+ Добавить модель", sizeof b);
      }

      // Инверсия только выбранной модели
      if (i == modelSel) {
        ro_rect(oled, 0, page * 8, 127, page * 8 + 7, OLED_FILL);
        oled.setTextColor(BLACK, WHITE);
      }

      ro_cur(oled, 2, page);
      oled.print(b);
      oled.setTextColor(WHITE);
    }

    if (cnt > 6)
      ro_rect(oled, 126, 8 + 48 * modelOff / cnt,
                127, 8 + 48 * (modelOff + 6) / cnt - 1, OLED_FILL);
  }

  // ---- выбор модели: источник -> ИИ (значок) -> модель
  // "ИИ модель" для подвала меню выбора
  void curLabel(char *out, size_t cap) const {
    int p = -1;
    const cat::M *cm = cat::find(settings.model, &p);
    if (cm) snprintf(out, cap, "%s %s", cat::PROV[p].name, cm->name); else strlcpy(out, settings.model, cap);
  }

  void drawMsrc() {
    static const char *const L[3] = {"Готовые ИИ", "Мой список", "Своя модель"};
    static const uint8_t IC[3][7] = {
      {0x08, 0x08, 0x1C, 0x7F, 0x1C, 0x08, 0x08},  // искра
      {0x5F, 0x00, 0x5F, 0x00, 0x5F, 0x00, 0x00},  // список
      {0x00, 0x08, 0x08, 0x3E, 0x08, 0x08, 0x00}}; // плюс
    ro_rect(oled, 1, 0, 126, 7, OLED_FILL); ro_rect(oled, 0, 1, 127, 7, OLED_FILL);  // плашка-заголовок
    oled.setTextColor(BLACK, WHITE);
    ro_cur(oled, 37, 0); oled.print("МОДЕЛЬ ИИ");
    oled.setTextColor(WHITE);
    for (int i = 0; i < 3; i++) {
      const int page = 2 + i, y = page * 8, col = i == srcSel ? OLED_CLEAR : OLED_FILL;
      if (i == srcSel) { ro_rect(oled, 1, y, 126, y + 7, OLED_FILL); ro_rect(oled, 0, y + 1, 127, y + 6, OLED_FILL); oled.setTextColor(BLACK, WHITE); }
      for (int r = 0; r < 7; r++) for (int c = 0; c < 7; c++) if (IC[i][r] & (0x40 >> c)) oled.drawPixel(4 + c, y + r, col);
      ro_cur(oled, 16, page); oled.print(L[i]);
      if (i < 2) {  // сколько вариантов внутри
        char n[8];
        snprintf(n, sizeof n, "%d", i == 0 ? cat::NP : settings.nModels);
        ro_cur(oled, 112 - 6 * (int)strlen(n), page); oled.print(n);
      }
      for (int d = 0; d < 4; d++) { oled.drawPixel(118 + d, y + d, col); oled.drawPixel(118 + d, y + 6 - d, col); }  // стрелка ">"
      oled.setTextColor(WHITE);
    }
    for (int x = 0; x < 128; x += 2) oled.drawPixel(x, 44, OLED_FILL);  // пунктир-разделитель
    char v[48], lp[112], t[24];
    curLabel(v, sizeof v);
    const int len = u8::length(v);
    if (len > 21) { snprintf(lp, sizeof lp, "%s    %s", v, v); u8::copy(t, sizeof t, lp, modelScroll % (len + 4), 21); }  // бегущая строка
    else strlcpy(t, v, sizeof t);
    ro_cur(oled, 0, 6); oled.print("Сейчас:");
    ro_cur(oled, 0, 7); oled.print(uiMsg ? uiMsg : t);
  }

  // значок в формате Adafruit: строками, старший бит слева, строка добивается до целых байт (48 px = 6 байт)
  void drawIcon(int x0, int y0, const uint8_t *bm, int w, int h) { oled.drawBitmap(x0, y0, bm, w, h); }

  void aiIcon(int p) {  // значок 48x48 слева, подпись и точки-индикатор под ним
    const cat::P &pr = cat::PROV[p];
    if (pr.icon) drawIcon(2, 0, pr.icon, 48, 48);
    else ro_rect(oled, 2, 0, 49, 47, OLED_STROKE);
    ro_cur(oled, (52 - 6 * u8::length(pr.name)) / 2, 6); oled.print(pr.name);
    for (int i = 0; i < cat::NP; i++) {
      const int x = 8 + i * 8;
      if (i == p) ro_rect(oled, x, 58, x + 3, 61, OLED_FILL); else ro_rect(oled, x + 1, 59, x + 2, 60, OLED_FILL);
    }
  }

  void drawAiProv() {
    aiIcon(provSel);
    const cat::P &pr = cat::PROV[provSel];
    char a[24];
    int p = -1;
    const cat::M *cm = cat::find(settings.model, &p);
    const bool mine = p == provSel && cm;  // выбран именно этот ИИ: показываем выбранную модель, иначе рекомендуемую
    const char *nm = mine ? cm->name : pr.m[0].name;
    ro_cur(oled, 54, 1); oled.print(mine ? "Выбрано:" : "Рекоменд.:");
    u8::copy(a, sizeof a, nm, 0, 12); ro_cur(oled, 54, 2); oled.print(a);
    if (u8::length(nm) > 12) { u8::copy(a, sizeof a, nm, 12, 12); ro_cur(oled, 54, 3); oled.print(a); }
    snprintf(a, sizeof a, "Моделей: %d", cat::cnt(pr)); ro_cur(oled, 54, 5); oled.print(a);  // всегда на одной высоте, как бы ни была длинна подпись модели
    if (mine) { ro_cur(oled, 54, 7); oled.print("* ваш выбор"); }  // в самом низу
  }

  void drawAiMod() {
    aiIcon(provSel);
    const cat::P &pr = cat::PROV[provSel];
    ro_rect(oled, 52, 0, 127, 7, OLED_FILL);
    oled.setTextColor(BLACK, WHITE);
    ro_cur(oled, 72, 0); oled.print("МОДЕЛИ");
    oled.setTextColor(WHITE);
    for (int j = 0; j < 6 && aiModOff + j < cat::cnt(pr); j++) {
      const int k = aiModOff + j, page = 1 + j;
      const cat::M &m = cat::at(pr, k);
      char v[24], b[28];
      const char mark = !strcmp(m.id, settings.model) ? '*' : k == 0 ? '+' : ' ';
      if (k == aiModSel && u8::length(m.name) > 11) {  // бегущая строка у выбранной
        char lp[48];
        snprintf(lp, sizeof lp, "%s    %s", m.name, m.name);
        u8::copy(v, sizeof v, lp, modelScroll % (u8::length(m.name) + 4), 11);
      } else u8::copy(v, sizeof v, m.name, 0, 11);
      snprintf(b, sizeof b, "%c%s", mark, v);
      if (k == aiModSel) { ro_rect(oled, 52, page * 8, 127, page * 8 + 7, OLED_FILL); oled.setTextColor(BLACK, WHITE); }
      ro_cur(oled, 54, page); oled.print(b);
      oled.setTextColor(WHITE);
    }
    ro_cur(oled, 54, 7); oled.print(uiMsg ? uiMsg : "*акт +реком");
  }

  void aiModMove(int d) {
    const int cnt = cat::cnt(cat::PROV[provSel]);
    aiModSel = (aiModSel + d + cnt) % cnt;
    if (aiModSel < aiModOff) aiModOff = aiModSel; else if (aiModSel >= aiModOff + 6) aiModOff = aiModSel - 5;
    modelScroll = 0; modelScrollAt = millis();
  }

  // ---- поиск Wi-Fi сетей для настройки ИИ
  void wifiScan() {
    const bool apOn = web.active();
    WiFi.mode(apOn ? WIFI_AP_STA : WIFI_STA);  // точка доступа настроек, если она работает, остаётся
    nNets = 0;
    const uint32_t t0 = millis();
    int pass = 0;
    while (millis() - t0 < 10000) {  // ~10 секунд: несколько проходов, результаты объединяются
      drawStatus("Поиск сетей", "~10 секунд...", pass++);
      if (apOn) web.service();
      const int found = WiFi.scanNetworks(false, true);
      for (int i = 0; i < found && nNets < 16; i++) {
        const String name = WiFi.SSID(i);
        if (!name.length() || name.length() > 32) continue;
        const int8_t rssi = WiFi.RSSI(i);
        const bool open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
        int d = -1;
        for (int k = 0; k < nNets; k++) if (!strcmp(nets[k].ssid, name.c_str())) { d = k; break; }
        if (d >= 0) { if (rssi > nets[d].rssi) { nets[d].rssi = rssi; nets[d].open = open; } continue; }  // одна сеть на нескольких точках - берём сильнейшую
        strlcpy(nets[nNets].ssid, name.c_str(), sizeof nets[nNets].ssid);
        nets[nNets].rssi = rssi; nets[nNets].open = open; nNets++;
      }
      WiFi.scanDelete();
    }
    for (int i = 1; i < nNets; i++) for (int j = i; j > 0 && nets[j].rssi > nets[j - 1].rssi; j--) { Net t = nets[j]; nets[j] = nets[j - 1]; nets[j - 1] = t; }  // сильные сверху
    if (apOn) WiFi.mode(WIFI_AP); else WiFi.mode(WIFI_OFF);
  }

  void drawWchoice() {
    ro_cur(oled, 10, 1); oled.print("Сеть для ИИ");
    static const char *const L[2] = {"Написать самому", "Сканировать"};
    for (int i = 0; i < 2; i++) {
      const int page = 3 + i, y = page * 8;
      if (i == wchSel) { ro_rect(oled, 1, y, 126, y + 7, OLED_FILL); ro_rect(oled, 0, y + 1, 127, y + 6, OLED_FILL); oled.setTextColor(BLACK, WHITE); }
      ro_cur(oled, 10, page); oled.print(L[i]);
      oled.setTextColor(WHITE);
    }
  }

  void scanMove(int d) {
    const int cnt = nNets + 1;
    scanSel = (scanSel + d + cnt) % cnt;
    if (scanSel < scanOff) scanOff = scanSel; else if (scanSel >= scanOff + 8) scanOff = scanSel - 7;
    modelScroll = 0; modelScrollAt = millis();
  }

  void drawWscan() {
    static const uint8_t LOCK[7] = {0x0E, 0x11, 0x11, 0x1F, 0x1F, 0x1F, 0x1F};  // замок 5x7
    const int cnt = nNets + 1;
    for (int j = 0; j < 8 && scanOff + j < cnt; j++) {
      const int i = scanOff + j, page = j, y = page * 8, col = i == scanSel ? OLED_CLEAR : OLED_FILL;
      if (i == scanSel) { ro_rect(oled, 1, y, 126, y + 7, OLED_FILL); ro_rect(oled, 0, y + 1, 127, y + 6, OLED_FILL); oled.setTextColor(BLACK, WHITE); }
      char v[40];
      if (i < nNets) {
        const Net &n = nets[i];
        if (i == scanSel && u8::length(n.ssid) > 17) {  // бегущая строка у выбранной
          char lp[96];
          snprintf(lp, sizeof lp, "%s    %s", n.ssid, n.ssid);
          u8::copy(v, sizeof v, lp, modelScroll % (u8::length(n.ssid) + 4), 17);
        } else u8::copy(v, sizeof v, n.ssid, 0, 17);
        ro_cur(oled, 3, page); oled.print(v);
        if (!strcmp(n.ssid, settings.staSsid)) { ro_cur(oled, 108, page); oled.print("*"); }  // сейчас выбрана
        if (!n.open) for (int r = 0; r < 7; r++) for (int c = 0; c < 5; c++) if (LOCK[r] & (0x10 >> c)) oled.drawPixel(118 + c, y + r, col);  // сеть с паролем
      } else {
        for (int k = 0; k < 7; k++) { oled.drawPixel(3 + k, y + 3, col); oled.drawPixel(6, y + k, col); }  // плюс
        ro_cur(oled, 12, page); oled.print("Ввести вручную");
      }
      oled.setTextColor(WHITE);
    }
    if (cnt > 8) ro_rect(oled, 126, 64 * scanOff / cnt, 127, 64 * (scanOff + 8) / cnt - 1, OLED_FILL);
  }

  void drawPreset() {  // список на весь экран: 8 строк
    if (!settings.nPresets) {
      ro_cur(oled, 0, 3); oled.print("Список пуст.");
      ro_cur(oled, 0, 4); oled.print("Добавьте заготовки в");
      ro_cur(oled, 0, 5); oled.print("веб-настройках.");
      return;
    }
    for (int j = 0; j < 8 && presetOff + j < settings.nPresets; j++) {
      const int i = presetOff + j, page = j;
      const char *t = settings.presets[i];
      char v[48];
      if (i == presetSel && u8::length(t) > 20) {  // бегущая строка у выбранной
        char lp[160];
        snprintf(lp, sizeof lp, "%s    %s", t, t);
        u8::copy(v, sizeof v, lp, modelScroll % (u8::length(t) + 4), 20);
      } else u8::copy(v, sizeof v, t, 0, 20);
      if (i == presetSel) { ro_rect(oled, 0, page * 8, 127, page * 8 + 7, OLED_FILL); oled.setTextColor(BLACK, WHITE); }
      ro_cur(oled, 4, page); oled.print(v);
      oled.setTextColor(WHITE);
    }
    if (settings.nPresets > 8) ro_rect(oled, 126, 64 * presetOff / settings.nPresets, 127, 64 * (presetOff + 8) / settings.nPresets - 1, OLED_FILL);  // полоса прокрутки
  }

  void presetMove(int d) {
    const int cnt = settings.nPresets;
    presetSel = (presetSel + d + cnt) % cnt;
    if (presetSel < presetOff) presetOff = presetSel; else if (presetSel >= presetOff + 8) presetOff = presetSel - 7;
    modelScroll = 0; modelScrollAt = millis();
  }

  void modelMove(int d) {
    const int cnt = settings.nModels + 1;
    modelSel = (modelSel + d + cnt) % cnt;
    modelScroll = 0; modelScrollAt = millis();
    if (modelSel < modelOff) modelOff = modelSel; else if (modelSel >= modelOff + 6) modelOff = modelSel - 5;
  }

  // Enter на общей клавиатуре в настройках: применить введённый текст
  void kbCommit() {
    char t[cfg::AI_Q_BYTES + 1];
    strlcpy(t, kb.query(), sizeof t);
    str::trim(t);
    uiMsg = nullptr;
    switch (kbTarget) {
      case KT_AP_SSID: if (t[0]) strlcpy(settings.ssid, t, sizeof settings.ssid); else uiMsg = "Пустое имя нельзя"; break;
      case KT_AP_PASS: if (!t[0] || strlen(t) >= 8) strlcpy(settings.pass, t, sizeof settings.pass); else uiMsg = "Пароль: от 8 символов"; break;
      case KT_STA_SSID: strlcpy(settings.staSsid, t, sizeof settings.staSsid); break;
      case KT_STA_PASS: strlcpy(settings.staPass, t, sizeof settings.staPass); break;
      case KT_MODEL_NEW:
        if (!Settings::modelOk(t)) uiMsg = "Только a-z 0-9 ._:/-";
        else if (!settings.addModel(t)) uiMsg = "Список полон";
        else { strlcpy(settings.model, t, sizeof settings.model); modelScroll = 0; modelScrollAt = millis(); modelSel = settings.modelIndex(); modelOff = modelSel >= 6 ? modelSel - 5 : 0; if (kbBackSrc) uiMsg = "Выбрано!"; }
        break;
      default: break;
    }
    settings.touch(millis());
    state = kbTarget == KT_MODEL_NEW ? (kbBackSrc ? ST_MSRC : ST_MODEL) : ST_WSET;
  }

  void drawConfirm() {
    char b[40];
    ro_cur(oled, 0, 0); oled.print("Все выделенные только");
    ro_cur(oled, 0, 1); oled.print("что файлы вы хотите");
    snprintf(b, sizeof b, "удалить? (%d шт.)", files.markCount());
    ro_cur(oled, 0, 2); oled.print(b);
    ro_cur(oled, 0, 5); oled.print(confirmSel == 0 ? "> Да" : "  Да");
    ro_cur(oled, 0, 6); oled.print(confirmSel == 1 ? "> Нет" : "  Нет");
  }

  void deleteMarked() {
    for (int i = 0; i < files.markCount(); i++) {
      const char *p = files.markAt(i);
      if (p[0] != '/' || !strcmp(p, "/")) continue;
      File f = LittleFS.open(p);
      if (!f) continue;
      bool d = f.isDirectory();
      f.close();
      if (d) fsx::removeDirRecursive(p); else LittleFS.remove(p);
    }
    files.fixDir();
    if (settings.lastFile[0] && !LittleFS.exists(settings.lastFile)) { settings.lastFile[0] = 0; settings.lastOpen = false; settings.touch(millis()); }
  }

  // секретные коды калькулятора (без WiFi)
  State exitTarget() { return backHub ? ST_HUB : web.active() ? ST_WIFI : ST_LIST; }

  void runHub(int id) {
    backHub = true;
    switch (id) {
      case Hub::FLAPPY: flappy.best = settings.best; flappy.reset(); state = ST_FLAPPY; break;
      case Hub::TETRIS: tetris.best = settings.tetBest; tetris.reset(); state = ST_TETRIS; break;
      case Hub::MARIO: mario.best = settings.marBest; mario.start(); state = ST_MARIO; break;
      case Hub::AI:
      case Hub::AIMEM:
        aiMem = id == Hub::AIMEM;
        if (!settings.aiReady()) showText("ИИ", "ИИ не настроен. Меню 0000, раздел ОПЦИИ, Настройки Wi-Fi: укажите сеть с интернетом и пароль. API-ключ ProxyAPI вводится на странице 192.168.4.1/settings (зажмите ОК в списке файлов).", false);
        else { kbTarget = KT_CHAT; kb.clear(); kb.open(); state = ST_AIKB; }
        break;
      case Hub::MODEL: srcSel = 0; modelScroll = 0; modelScrollAt = millis(); uiMsg = nullptr; state = ST_MSRC; break;
      case Hub::NETTEST: netTest(); break;
      case Hub::GRAPH: kbTarget = KT_GRAPH; kb.editMath(gFormula, 80, "y=x^2-3"); state = ST_AIKB; break;  // график: ввод формулы
      case Hub::SOLVE: kbTarget = KT_EQ; kb.editMath("", 80, "x2-5x+6<0"); state = ST_AIKB; break;  // математика: ввод уравнения (математическая клавиатура)
      case Hub::RESUME: settings.resume = !settings.resume; settings.touch(millis()); break;
      case Hub::BATSHOW: settings.batShow = !settings.batShow; settings.touch(millis()); break;
      case Hub::WIFI: wsetSel = 0; uiMsg = nullptr; state = ST_WSET; break;
      case Hub::FLIP: settings.leftHanded = !settings.leftHanded; applyOrientation(); settings.touch(millis()); break;
      case Hub::RGB: rgbOn = !rgbOn; if (!rgbOn) neopixelWrite(cfg::PIN_RGB, 0, 0, 0); break;
      case Hub::RGBPIN: settings.rgbBoot = !settings.rgbBoot; settings.touch(millis()); if (settings.rgbBoot) rgbOn = true; break;
      case Hub::VOLT: state = ST_BATT; break;
      case Hub::DELETE: backHub = false; files.beginMark(); state = ST_MARK; break;
    }
  }

  bool secretCode(const char *c) {
    backHub = false;
    if (!strcmp(c, "0000")) {  // единое меню: игры, нейросеть, функции
      calc.reset();
      hub.open();
      state = ST_HUB;
      return true;
    }
    return false;
  }

  void drawWifiInfo() {
    char b[64];
    snprintf(b, sizeof b, "WiFi: %s", settings.ssid);
    ro_cur(oled, 0, 0); oled.print(b);
    const IPAddress &ip = web.ip();
    snprintf(b, sizeof b, "IP: %d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    ro_cur(oled, 0, 2); oled.print(b);
    snprintf(b, sizeof b, "Pass: %s", settings.pass[0] ? settings.pass : "None");
    ro_cur(oled, 0, 4); oled.print(b);
    snprintf(b, sizeof b, "Яркость: %d", settings.brightness);
    ro_cur(oled, 0, 6); oled.print(b);
  }

  void enterLightSleep() {
    oled.power(false);
    gpio_wakeup_enable((gpio_num_t)cfg::PIN_UP, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)cfg::PIN_DOWN, GPIO_INTR_LOW_LEVEL);
    gpio_wakeup_enable((gpio_num_t)cfg::PIN_OK, GPIO_INTR_LOW_LEVEL); 
    esp_sleep_enable_gpio_wakeup(); 
    esp_light_sleep_start();
    justWoke = true;  
    lastActivity = millis();
    oled.power(true);
    draw();
  }

  void rememberSelection() {
    const Entry *e = files.current();
    strlcpy(settings.lastFile, (e && !e->isDir) ? e->path : "", sizeof settings.lastFile);
    settings.touch(millis());
  }

  void handleButtons(uint32_t now) {
    bool anyHeld = up.stable || down.stable || ok.stable;
    bool anyPressed = up.pressed || down.pressed || ok.pressed;
    if (justWoke) { if (!anyHeld) justWoke = false; return; }
    if (state == ST_TETRIS) tetris.fast = ok.stable && ok.longFired;  // ускорение падения - пока удерживается ОК (после долгого нажатия)
    if (anyHeld || anyPressed || up.repeat || down.repeat) lastActivity = now;

    if (state == ST_FLAPPY || state == ST_TETRIS || state == ST_MARIO) {  // во всех играх: все кнопки вместе 1 с - выход
      static uint32_t allSince = 0;
      bool all = up.stable && down.stable && ok.stable;
      if (!all) allSince = 0; else if (!allSince) allSince = now;
      if (all && now - allSince >= 1000) {
        mario.inL = mario.inR = mario.inA = false;
        tetris.fast = false;
        bothHeld = false;
        justWoke = true;  // дождаться отпускания кнопок, чтобы не открылся калькулятор
        state = exitTarget(); draw();
        return;
      }
    }
    if (state == ST_MARIO) {  // ▲ влево, ▼ вправо, ОК прыжок
      Button &bl = settings.leftHanded ? down : up, &br = settings.leftHanded ? up : down;
      mario.inL = bl.stable; mario.inR = br.stable; mario.inA = ok.stable;
      if (ok.pressed) mario.jump();
      return;
    }
    if (state == ST_BATT) {  // экран напряжения: ОК - назад в меню
      if (ok.longPress || (ok.released && !ok.longFired)) { state = ST_HUB; draw(); }
      return;
    }
    if (state == ST_HUB) {  // меню 0000: ▲▼ выбор, ОК действие, зажать ОК - выход
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = web.active() ? ST_WIFI : ST_LIST; draw(); return; }
      if (nu.pressed || nu.repeat) { hub.move(-1); draw(); }
      if (nd.pressed || nd.repeat) { hub.move(1); draw(); }
      if (ok.released && !ok.longFired) { runHub(hub.selected()); draw(); }
      return;
    }
    if (state == ST_WSET) {  // настройки Wi-Fi: две строфы по две строки
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = ST_HUB; draw(); return; }
      if (nu.pressed || nu.repeat) { wsetSel = (wsetSel + 3) % 4; uiMsg = nullptr; draw(); }
      if (nd.pressed || nd.repeat) { wsetSel = (wsetSel + 1) % 4; uiMsg = nullptr; draw(); }
      if (ok.released && !ok.longFired && wsetSel == 2) {  // сеть для ИИ: сначала список найденных сетей
        wchSel = 0; uiMsg = nullptr; state = ST_WCHOICE; draw();
        return;
      }
      if (ok.released && !ok.longFired) {
        static const KbTarget T[4] = {KT_AP_SSID, KT_AP_PASS, KT_STA_SSID, KT_STA_PASS};
        static const char *const HT[4] = {"Имя точки доступа", "Пароль точки доступа", "Имя сети для ИИ", "Пароль сети для ИИ"};
        const char *cur[4] = {settings.ssid, settings.pass, settings.staSsid, settings.staPass};
        kbTarget = T[wsetSel];
        kb.edit(cur[wsetSel], (wsetSel & 1) ? 63 : 32, HT[wsetSel]);
        uiMsg = nullptr;
        state = ST_AIKB; draw();
      }
      return;
    }
    if (state == ST_WCHOICE) {  // выбор: ввести имя вручную / сканировать
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = ST_WSET; draw(); return; }
      if (nu.pressed || nu.repeat || nd.pressed || nd.repeat) { wchSel ^= 1; draw(); }
      if (ok.released && !ok.longFired) {
        if (wchSel == 0) { kbTarget = KT_STA_SSID; kb.edit(settings.staSsid, 32, "Имя сети для ИИ"); state = ST_AIKB; }
        else { wifiScan(); scanSel = 0; scanOff = 0; modelScroll = 0; modelScrollAt = millis(); state = ST_WSCAN; }
        draw();
      }
      return;
    }
    if (state == ST_WSCAN) {  // список сетей: ОК - выбрать, затем пароль; последняя строка - ввод имени вручную
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { uiMsg = nullptr; state = ST_WSET; draw(); return; }
      const int cnt = nNets + 1;
      if (nu.pressed || nu.repeat) { scanMove(-1); draw(); }
      if (nd.pressed || nd.repeat) { scanMove(1); draw(); }
      if (ok.released && !ok.longFired) {
        uiMsg = nullptr;
        if (scanSel >= nNets) { kbTarget = KT_STA_SSID; kb.edit(settings.staSsid, 32, "Имя сети для ИИ"); state = ST_AIKB; }
        else {
          const Net &n = nets[scanSel];
          if (strcmp(settings.staSsid, n.ssid)) { strlcpy(settings.staSsid, n.ssid, sizeof settings.staSsid); settings.staPass[0] = 0; }  // другая сеть - старый пароль не годится
          settings.touch(now);
          if (n.open) { settings.staPass[0] = 0; wsetSel = 3; state = ST_WSET; uiMsg = "Сеть выбрана"; }
          else { kbTarget = KT_STA_PASS; kb.edit(settings.staPass, 63, "Пароль сети для ИИ"); state = ST_AIKB; }
        }
        (void)cnt;
        draw();
      }
      return;
    }
    if (state == ST_PRESET) {  // заготовки запросов: ОК вставляет в поле ввода, зажать ОК - назад
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = ST_AIKB; draw(); return; }
      if (settings.nPresets && (nu.pressed || nu.repeat)) { presetMove(-1); draw(); }
      if (settings.nPresets && (nd.pressed || nd.repeat)) { presetMove(1); draw(); }
      if (settings.nPresets && ok.released && !ok.longFired) { kb.insertPrefix(settings.presets[presetSel]); state = ST_AIKB; draw(); }
      return;
    }
    if (state == ST_MSRC) {  // выбор источника модели
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { uiMsg = nullptr; state = ST_HUB; draw(); return; }
      if (nu.pressed || nu.repeat) { srcSel = (srcSel + 2) % 3; uiMsg = nullptr; draw(); }
      if (nd.pressed || nd.repeat) { srcSel = (srcSel + 1) % 3; uiMsg = nullptr; draw(); }
      if (ok.released && !ok.longFired) {
        uiMsg = nullptr;
        if (srcSel == 0) { const int p = cat::provOf(settings.model); provSel = p >= 0 ? p : 0; state = ST_AIPROV; }
        else if (srcSel == 1) { modelScroll = 0; modelScrollAt = now; modelSel = max(0, settings.modelIndex()); modelOff = modelSel >= 6 ? modelSel - 5 : 0; state = ST_MODEL; }
        else { kbBackSrc = true; kbTarget = KT_MODEL_NEW; kb.edit("", cfg::MODEL_LEN - 1, "Новая модель (id)"); state = ST_AIKB; }
        draw();
      }
      return;
    }
    if (state == ST_AIPROV) {  // карусель ИИ: значок слева, рекомендуемая модель справа
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = ST_MSRC; draw(); return; }
      if (nu.pressed || nu.repeat) { provSel = (provSel + cat::NP - 1) % cat::NP; draw(); }
      if (nd.pressed || nd.repeat) { provSel = (provSel + 1) % cat::NP; draw(); }
      if (ok.released && !ok.longFired) {
        const cat::P &pr = cat::PROV[provSel];
        aiModSel = 0;
        for (int k = 0; k < cat::cnt(pr); k++) if (!strcmp(cat::at(pr, k).id, settings.model)) { aiModSel = k; break; }  // сразу на текущей
        aiModOff = aiModSel >= 6 ? aiModSel - 5 : 0;
        modelScroll = 0; modelScrollAt = now; uiMsg = nullptr;
        state = ST_AIMOD; draw();
      }
      return;
    }
    if (state == ST_AIMOD) {  // модели выбранного ИИ
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { uiMsg = nullptr; state = ST_AIPROV; draw(); return; }
      if (nu.pressed || nu.repeat) { aiModMove(-1); uiMsg = nullptr; draw(); }
      if (nd.pressed || nd.repeat) { aiModMove(1); uiMsg = nullptr; draw(); }
      if (ok.released && !ok.longFired) {
        strlcpy(settings.model, cat::at(cat::PROV[provSel], aiModSel).id, sizeof settings.model);
        settings.touch(now);
        uiMsg = "Выбрано!";
        draw();
      }
      return;
    }
    if (state == ST_MODEL) {  // мой список моделей
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { uiMsg = nullptr; state = ST_MSRC; draw(); return; }
      if (nu.pressed || nu.repeat) { modelMove(-1); uiMsg = nullptr; draw(); }
      if (nd.pressed || nd.repeat) { modelMove(1); uiMsg = nullptr; draw(); }
      if (ok.released && !ok.longFired) {
        if (modelSel < settings.nModels) { strlcpy(settings.model, settings.models[modelSel], sizeof settings.model); settings.touch(now); uiMsg = "Модель выбрана"; }
        else { kbBackSrc = false; kbTarget = KT_MODEL_NEW; kb.edit("", cfg::MODEL_LEN - 1, "Новая модель (id)"); uiMsg = nullptr; state = ST_AIKB; }
        draw();
      }
      return;
    }
    if (state == ST_GRAPH) {  // график: ▲/▼ - масштаб, зажать ▲ - к формуле, зажать ▼ - значение x или y, ОК - автомасштаб, зажать ОК - выход
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) { state = exitTarget(); draw(); return; }
      if (nu.released && !nu.longFired) { graph.zoom(1); draw(); }    // нажатие ▲ - приблизить, ▼ - отдалить
      if (nd.released && !nd.longFired) { graph.zoom(-1); draw(); }
      if (nu.longPress) { kbTarget = KT_GRAPH; kb.editMath(gFormula, 80, "y=x^2-3"); state = ST_AIKB; draw(); }   // зажать ▲ - к формуле
      if (nd.longPress) { kbTarget = KT_GVAL; kb.editMath("", 30, "x=2 или y=4"); state = ST_AIKB; draw(); }      // зажать ▼ - значение x или y
      if (ok.released && !ok.longFired) { graph.reset(); draw(); }
      return;
    }
    if (state == ST_AIKB) {  // клавиатура ИИ: ▲▼ выбор, ОК ввод, зажать ОК - выход
      Button &nu = settings.leftHanded ? down : up, &nd = settings.leftHanded ? up : down;
      if (ok.longPress) {  // зажать ОК: на клавише - отмена выбора (назад к строкам), на выборе строки - выход из ИИ
        if (kb.back()) draw();
        else { state = kbTarget == KT_CHAT || kbTarget == KT_EQ || kbTarget == KT_GRAPH ? exitTarget() : kbTarget == KT_GVAL ? ST_GRAPH : kbTarget == KT_MODEL_NEW ? (kbBackSrc ? ST_MSRC : ST_MODEL) : ST_WSET; draw(); }
        return;
      }
      AiKeyboard::Res r = kb.handle(nu.pressed || nu.repeat, nd.pressed || nd.repeat, ok.released && !ok.longFired);
      if (r == AiKeyboard::SEND) { if (kbTarget == KT_CHAT) aiAsk(kb.query()); else if (kbTarget == KT_EQ) showText("Решение", eqSolve(kb.query()), true);
        else if (kbTarget == KT_GRAPH) {
          const char *ge = nullptr;
          if (eq::gSet(kb.query(), ge)) { strlcpy(gFormula, kb.query(), sizeof gFormula); graph.reset(); state = ST_GRAPH; }
          else showText("График", String(ge) + "\nПримеры: y=x^2-3\nx^2+y^2=25", true);
        }
        else if (kbTarget == KT_GVAL) { const String b = eqRun(eq::gQuery, kb.query()); graph.setMarks(); showText("Координаты", b, false); viewToGraph = true; }
        else kbCommit(); lastActivity = millis(); draw(); }
      else if (r == AiKeyboard::VOICE) { voiceInput(); lastActivity = millis(); draw(); }
      else if (r == AiKeyboard::PRESET) { presetSel = 0; presetOff = 0; modelScroll = 0; modelScrollAt = millis(); state = ST_PRESET; draw(); }
      else if (r == AiKeyboard::REDRAW) draw();
      return;
    }
    Button &cUp = settings.leftHanded ? down : up, &cDown = settings.leftHanded ? up : down;
    if (cUp.stable && ok.stable && !cDown.stable && state != ST_FLAPPY && state != ST_TETRIS && state != ST_PROMPT && state != ST_VIDEO) {  // верхняя кнопка + ОК дольше 0.4 с - меню 0000
      if (!bothHeld) { bothHeld = true; bothDone = false; bothSince = now; }
      else if (!bothDone && now - bothSince > 400) {
        bothDone = true;
        if (state == ST_MARK || state == ST_CONFIRM) files.endMark();
        calc.reset(); backHub = false; hub.open();
        state = ST_HUB; justWoke = true; draw();  // justWoke: дождаться отпускания кнопок, чтобы ОК не нажал пункт меню
      }
      return;
    }
    if (cDown.stable && ok.stable) {  // нижняя кнопка + ОК дольше 0.4 с - калькулятор (единственный способ его открыть)
      if (state == ST_VIEW && reader.bar && aiAnswer) {  // ответ ИИ: обе кнопки ~0.6 с - сохранить в файлы
        if (!bothHeld) { bothHeld = true; bothDone = false; bothSince = now; }
        else if (!bothDone && now - bothSince > 600) {
          bothDone = true;
          char t[40];
          if (aiSaved) drawStatus("Уже сохранено", "в файлах", 1);
          else if (saveAi(t, sizeof t)) { aiSaved = true; drawStatus("Сохранено", t, 1); }
          else drawStatus("Не удалось", "нет места", 1);
          delay(900);
          draw();
        }
        return;
      }
      if (state == ST_TETRIS) {  // в тетрисе обе кнопки вместе - без ускорения (ускорение - удержание ОК)
        if (!bothHeld) { bothHeld = true; tetris.chordStart(now); }
        return;
      }
      if (!bothHeld) { bothHeld = true; bothDone = false; bothSince = now; }
      else if (!bothDone && now - bothSince > 400) {
        bothDone = true;
        if (state == ST_MARK || state == ST_CONFIRM) { files.endMark(); state = ST_LIST; draw(); }  // выход из режима удаления
        else if (state != ST_CALC && state != ST_FLAPPY && state != ST_TETRIS && state != ST_PROMPT && state != ST_VIDEO) { calc.reset(); state = ST_CALC; justWoke = true; draw(); }
      }
      return;
    }
    bothHeld = false;

    Button &navUp = settings.leftHanded ? down : up;
    Button &navDown = settings.leftHanded ? up : down;
    bool upStep = navUp.pressed || navUp.repeat, downStep = navDown.pressed || navDown.repeat;

    switch (state) {
      case ST_LIST:
        if (upStep) { files.move(-1); rememberSelection(); draw(); }
        if (downStep) { files.move(1); rememberSelection(); draw(); }
        if (ok.released && !ok.longFired) openSelected();
        if (ok.longPress) toggleWifi();
        break;
      case ST_VIEW:
        if (navUp.pressed) promptArm = !reader.bar && reader.canPrompt();  // нажатие НАЧАЛОСЬ на первой странице?
        if (navUp.longPress && promptArm) {  // ▲ зажата на первой странице — запуск суфлёра
          promptArm = false;
          reader.promptStart();
          state = ST_PROMPT;
          promptPaused = false;
          promptLast = now;
          draw();
          break;
        }
        if (upStep && reader.prev()) { savePos(); draw(); }
        if (downStep && reader.next()) { savePos(); draw(); }
        if (reader.bar && ok.longPress) { state = exitTarget(); draw(); break; }  // ИИ: зажать ОК - выход
        if (ok.released && !ok.longFired) {
          if (!reader.bar) { settings.lastOpen = false; settings.touch(now); }  // файл закрыт - при включении не открывать
          if (reader.bar && viewToGraph) { viewToGraph = false; state = ST_GRAPH; }
          else state = reader.bar ? (aiView ? ST_AIKB : exitTarget()) : ST_LIST;
          draw();
        }
        break;
      case ST_VIDEO:  // ОК - пауза, ▲ - сначала, ▼ - полоса прогресса, зажать ОК - выход
        if (navUp.pressed) { video.restart(now); draw(); }
        if (navDown.pressed) { video.showBar = !video.showBar; draw(); }
        if (ok.released && !ok.longFired) { video.togglePause(now); draw(); }
        if (ok.longPress) { video.close(); state = ST_LIST; draw(); }
        break;
      case ST_PROMPT:
        if (navUp.pressed) { promptPaused = !promptPaused; promptLast = now; }  // пауза / продолжить
        if (downStep) {  // ▼ — вручную на строку вниз (авто-прокрутка встаёт на паузу)
          promptPaused = true;
          if (!reader.promptAdvance()) exitPrompt(); else draw();
        }
        if (ok.released && !ok.longFired) exitPrompt();
        break;
      case ST_WIFI:
        if (upStep) changeBrightness(15);
        if (downStep) changeBrightness(-15);
        if (ok.longPress) toggleWifi();
        break;
      case ST_FLAPPY:
        if (navUp.pressed) { flappy.flap(); draw(); }
        if (navDown.pressed) { flappy.pause(); draw(); }
        break;
      case ST_TETRIS:
        if (up.pressed || up.repeat) { tetris.move(1, now); draw(); }     // фигура вверх по экрану
        if (down.pressed || down.repeat) { tetris.move(-1, now); draw(); }  // вниз по экрану
        if (ok.released && !ok.longFired) { tetris.rotate(); draw(); }  // быстрое нажатие - поворот
        break;
      case ST_MARK:
        if (upStep) { files.move(-1); draw(); }
        if (downStep) { files.move(1); draw(); }
        if (ok.released && !ok.longFired) { files.toggleMark(); draw(); }  // выделить/снять
        if (ok.longPress) {
          const Entry *e = files.current();
          if (e) {
            if (e->isDir) files.enterSelected();  // зайти в папку (или ".." назад)
            else {
              if (!files.markCount()) files.toggleMark();
              confirmSel = 1;
              state = ST_CONFIRM;
            }
            draw();
          }
        }
        break;
      case ST_CONFIRM:
        if (upStep || downStep) { confirmSel ^= 1; draw(); }
        if (ok.released && !ok.longFired) {
          if (confirmSel == 0) deleteMarked();
          files.endMark();
          state = ST_LIST;
          rememberSelection();
          draw();
        }
        break;
      case ST_CALC:
        if (upStep) { calc.moveSel(-1); draw(); }
        if (downStep) { calc.moveSel(1); draw(); }
        if (ok.released && !ok.longFired) {
          if (!(!strcmp(calc.selectedKey(), "=") && secretCode(calc.text()))) calc.pressSelected();
          draw();
        }
        if (ok.longPress) { state = web.active() ? ST_WIFI : ST_LIST; draw(); }
        break;
    }
  }

  void exitPrompt() {
    reader.promptStop();
    state = ST_VIEW;  // страница та же, что была до суфлёра
    draw();
  }

  // ---- ИИ: ProxyAPI (OpenAI-совместимый /chat/completions)
  void drawStatus(const char *a, const char *b, int step) {
    oled.clear();
    ro_rect(oled, 6, 12, 121, 51, OLED_STROKE);
    ro_cur(oled, (128 - u8::length(a) * 6) / 2, 2); oled.print(a);
    ro_cur(oled, (128 - u8::length(b) * 6) / 2, 3); oled.print(b);
    for (int i = 0; i < 3; i++) ro_rect(oled, 49 + i * 10, 38, 52 + i * 10, 41, i == step % 3 ? OLED_FILL : OLED_STROKE);
    oled.display();
  }

  // ответ/ошибка/уведомление: пишем во временный файл и показываем читалкой (листание страниц как в шпаргалках)
  void showText(const char *title, const String &body, bool backToKb, bool md = false) {
    aiAnswer = false;
    viewToGraph = false;
    File f = LittleFS.open(cfg::AI_PATH, "w");
    if (f) { f.print(title); f.print('\n'); f.print(body); f.close(); }
    reader.openText(cfg::AI_PATH, md);
    reader.bar = true;  // полоса прокрутки справа
    aiView = backToKb;
    state = ST_VIEW;
  }

  // сохранить ответ ИИ в файлы: "Ответ от ИИ", затем "Ответ от ИИ (1)", "(2)" ...
  bool saveAi(char *title, size_t cap) {
    File in = LittleFS.open(cfg::AI_PATH, "r");
    if (!in) return false;
    in.readStringUntil('\n');  // пропустить служебный заголовок
    if (!fsx::hasSpace((long)in.size() + 80)) { in.close(); return false; }
    static const char P[] = "Ответ от ИИ (";
    bool base = false;
    int maxN = 0;
    unsigned long maxId = 0;
    fsx::scanDir("/", [&](const char *p, File &f) {
      if (f.isDirectory()) return;
      const char *name = str::baseName(p);
      if (!strncmp(name, "d_", 2)) { unsigned long id = strtoul(name + 2, nullptr, 10); if (id > maxId) maxId = id; }
      char t[40];
      int n = f.readBytesUntil('\n', t, sizeof t - 1);
      t[n > 0 ? n : 0] = 0;
      if (n > 0 && t[n - 1] == '\r') t[n - 1] = 0;
      if (!strcmp(t, "Ответ от ИИ")) base = true;
      else if (!strncmp(t, P, sizeof P - 1)) { int k = atoi(t + sizeof P - 1); if (k > maxN) maxN = k; }
    });
    if (!base) strlcpy(title, "Ответ от ИИ", cap);
    else snprintf(title, cap, "Ответ от ИИ (%d)", maxN + 1);
    char path[32];
    snprintf(path, sizeof path, "/d_%lu.md", maxId + 1);  // .md - при открытии markdown снова красиво отображается
    File out = LittleFS.open(path, "w");
    if (!out) { in.close(); return false; }
    out.print(title);
    out.print('\n');
    uint8_t buf[128];
    int n;
    while ((n = in.read(buf, sizeof buf)) > 0) out.write(buf, n);
    out.close();
    in.close();
    files.refresh();
    return true;
  }

  void aiDisconnect(bool apWas) {
    if (apWas) WiFi.disconnect(false);  // точка доступа настроек продолжает работать
    else { WiFi.disconnect(true); WiFi.mode(WIFI_OFF); }
  }

  template <class S> static void jsonEsc(S &o, const char *s) {
    for (; *s; s++) {
      const uint8_t c = (uint8_t)*s;
      if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
      else if (c == '\n') o += "\\n";
      else if (c == '\r') o += "\\r";
      else if (c == '\t') o += "\\t";
      else if (c >= 0x20) o += (char)c;
      else o += ' ';
    }
  }
  size_t aiHistBytes() const { size_t n = 0; for (int i = 0; i < aiHistN; i++) n += aiHist[i].q.length() + aiHist[i].a.length(); return n; }
  void aiHistDropOldest() {
    if (!aiHistN) return;
    for (int i = 0; i + 1 < aiHistN; i++) { aiHist[i].q = std::move(aiHist[i + 1].q); aiHist[i].a = std::move(aiHist[i + 1].a); }
    aiHist[--aiHistN] = Turn();
  }
  void aiHistPush(const char *q, const String &a) {
    if (aiHistN == cfg::AI_HIST_N) aiHistDropOldest();
    aiHist[aiHistN].q = q; aiHist[aiHistN].a = a; aiHistN++;
    while (aiHistN > 1 && aiHistBytes() > cfg::AI_HIST_BYTES) aiHistDropOldest();
  }

  // POST тела из памяти "вручную": неполные write повторяются, обрыв соединения определяется, pct - на каком % отправки оборвалось
  template <class C>
  int rawPost(C &c, const String &url, const uint8_t *data, size_t len, String &body, int &pct) {
    const bool https = url.startsWith("https://");
    const int p = url.indexOf("://") + 3, slash = url.indexOf('/', p);
    const String hostPort = slash < 0 ? url.substring(p) : url.substring(p, slash);
    const String path = slash < 0 ? String("/") : url.substring(slash);
    const int colon = hostPort.indexOf(':');
    const String host = colon < 0 ? hostPort : hostPort.substring(0, colon);
    const int port = colon < 0 ? (https ? 443 : 80) : hostPort.substring(colon + 1).toInt();
    pct = 0;
    if (!c.connect(host.c_str(), port, 10000)) return -1;
    String h = String("POST ") + path + " HTTP/1.1\r\nHost: " + host + "\r\nContent-Type: " + voice::CONTENT_TYPE + "\r\nContent-Length: " + (unsigned)len + "\r\nUser-Agent: ESP32HTTPClient\r\nAccept: */*\r\nConnection: close\r\n";
    if (settings.apiKey[0]) h += String("Authorization: Bearer ") + settings.apiKey + "\r\n";
    h += "\r\n";
    bool failed = c.write((const uint8_t *)h.c_str(), h.length()) != h.length();
    size_t off = 0;
    uint32_t last = millis();
    while (!failed && off < len) {
      const size_t w = c.write(data + off, min((size_t)1024, len - off));
      if (w) { off += w; last = millis(); pct = off * 100 / len; }
      else {
        if (!c.connected() || millis() - last > 20000) { failed = true; break; }
        delay(15);
      }
      delay(0);
    }
    if (failed) {  // сервер мог закрыть соединение, ответив ошибкой: читаем её, чтобы показать причину
      const uint32_t tw = millis();
      while (!c.available() && millis() - tw < 1500) delay(20);
      if (!c.available()) return -3;
    }
    uint32_t t0 = millis();
    while (!c.available() && c.connected() && millis() - t0 < 30000) delay(20);
    if (!c.available()) return -11;
    String line = c.readStringUntil('\n');
    const int code = line.substring(line.indexOf(' ') + 1).toInt();
    while (millis() - t0 < 30000) {  // заголовки ответа пропускаем
      line = c.readStringUntil('\n');
      if (line.length() <= 1) break;
    }
    body = "";
    while ((c.connected() || c.available()) && millis() - t0 < 30000 && body.length() < 4096) {
      while (c.available() && body.length() < 4096) body += (char)c.read();
      delay(5);
    }
    const int a = body.indexOf('{'), z = body.lastIndexOf('}');  // ответ может прийти частями (chunked): берём сам JSON
    if (a >= 0 && z > a) body = body.substring(a, z + 1);
    return code;
  }

  bool buttonDown() const { return !digitalRead(cfg::PIN_UP) || !digitalRead(cfg::PIN_DOWN) || !digitalRead(cfg::PIN_OK); }

  // Wi-Fi и (по возможности) точное время для проверки сертификата. false - отмена или ошибка (экран уже показан)
  bool connectProxy(bool apWas, const char *errorTitle, bool &timeOk) {
    drawStatus("Подключение", "к Wi-Fi", 0);
    WiFi.mode(apWas ? WIFI_AP_STA : WIFI_STA);
    WiFi.begin(settings.staSsid, settings.staPass[0] ? settings.staPass : nullptr);
    uint32_t t0 = millis(), tDot = t0;
    int step = 0;
    bool cancel = false;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
      delay(50);
      if (millis() - tDot >= 300) { tDot = millis(); drawStatus("Подключение", "к Wi-Fi", ++step); }
      if (buttonDown()) { cancel = true; break; }
    }
    if (cancel || WiFi.status() != WL_CONNECTED) {
      aiDisconnect(apWas);
      justWoke = true;
      if (!cancel) showText(errorTitle, String("Не удалось подключиться к сети \"") + settings.staSsid + "\". Проверьте имя и пароль в настройках Wi-Fi.", true);
      return false;
    }
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_11dBm);  // пики тока Wi-Fi на 19.5 дБм просаживают питание от аккумулятора и рвут связь  // энергосбережение Wi-Fi обрывает долгую отправку и даёт ошибки -3/-11
    timeOk = false;  // время не синхронизируем и сертификат не проверяем (как в обычных запросах ИИ): экономит внутреннюю ОЗУ и ~8 с
    return true;
  }

  // ---- голосовой ввод (INMP441 -> файл на LittleFS -> распознавание -> текст в конец строки). ОК - стоп, ▲/▼ - отмена
  void voiceInput() {
    const char *title = "Микрофон";
    if (!settings.aiReady()) { showText(title, "Настройте Wi-Fi для ИИ и API-ключ.", true); return; }
    if (!psramFound()) { showText(title, "PSRAM не найдена. Включите PSRAM в настройках платы (OPI/QSPI).", true); return; }
    const bool defHost = !settings.sttEndpoint[0] && !settings.endpoint[0];
    String url = settings.sttEndpoint[0] ? settings.sttEndpoint : settings.endpoint[0] ? settings.endpoint : "https://api.proxyapi.ru/v1/chat/completions";
    const int ci = url.indexOf("/chat/completions");
    if (ci >= 0) url = url.substring(0, ci) + "/audio/transcriptions";
    const char *model = settings.sttModel[0] ? settings.sttModel : defHost ? "openai/gpt-4o-mini-transcribe" : "openai/gpt-4o-mini-transcribe";
    while (!digitalRead(cfg::PIN_OK)) delay(10);

    voice::Capture capture;
    const char *error = capture.begin(cfg::PIN_MIC_SCK, cfg::PIN_MIC_WS, cfg::PIN_MIC_SD, model);
    if (error) { showText(title, error, true); return; }
    drawStatus("Микрофон", "Подготовка", 0);
    uint32_t started = millis();
    while (millis() - started < 260) {  // разгон микрофона, звук не пишем
      error = capture.sample(false);
      if (error) { showText(title, error, true); return; }
    }
    started = millis();
    int sec = -1;
    bool cancel = false;
    while (millis() - started < voice::MAX_MS) {
      error = capture.sample(true);
      if (error) { showText(title, error, true); return; }
      const int s2 = (millis() - started) / 1000;
      if (s2 != sec) { sec = s2; char l2[24]; snprintf(l2, sizeof l2, "ОК-стоп %d/%dс", sec, (int)(voice::MAX_MS / 1000)); drawStatus("Говорите", l2, 0); }
      if (!digitalRead(cfg::PIN_UP) || !digitalRead(cfg::PIN_DOWN)) { cancel = true; break; }
      if (!digitalRead(cfg::PIN_OK)) break;
    }
    uint32_t w0 = millis();
    while (buttonDown() && millis() - w0 < 5000) delay(20);
    justWoke = true;
    if (cancel) return;
    error = capture.finish();
    if (error) { showText(title, error, true); return; }
    delay(35);

    const bool apWas = web.active();
    bool timeOk = false;
    if (!connectProxy(apWas, title, timeOk)) return;
    if (!psramFound()) while (aiHistN && ESP.getMaxAllocHeap() < 70000) aiHistDropOldest();  // с PSRAM история внутреннюю память не занимает
    if (ESP.getMaxAllocHeap() < 28000) {  // порог мягкий: TLS без проверки сертификата проходит и на ~35 КБ
      aiDisconnect(apWas);
      showText(title, String("Мало памяти для HTTPS (") + (ESP.getMaxAllocHeap() / 1024) + " КБ). Перезагрузите устройство.", true);
      return;
    }
    drawStatus("Распознавание", "ждите текст", 1);

    String response, body;
    int code = -1, pct = 0;
    for (int attempt = 0; attempt < 3 && code <= 0; attempt++) {  // 1-я попытка с проверкой сертификата, остальные без неё
      if (attempt) { drawStatus("Повтор", "запроса", 1); delay(400); }
      if (url.startsWith("https://")) {
        WiFiClientSecure client;
        if (attempt == 0 && timeOk && defHost) client.setCACert(PROXY_CA); else client.setInsecure();
        code = rawPost(client, url, capture.data(), capture.size(), body, pct);
        client.stop();
      } else {
        WiFiClient plain;
        code = rawPost(plain, url, capture.data(), capture.size(), body, pct);
        plain.stop();
      }
      if (code == 200) response = body;
    }
    aiDisconnect(apWas);
    if (code != 200) {
      String message = code <= 0 ? String("Связь оборвалась, отправлено ") + pct + "%, ОЗУ " + (ESP.getMaxAllocHeap() / 1024) + " КБ." :
                       code == 401 ? "Проверьте API-ключ." :
                       code == 402 ? "Недостаточно средств на балансе." :
                       code == 429 ? "Слишком много запросов. Повторите позже." : "Сервер не распознал запись.";
      message += " (" + String(code) + ")";
      if (code > 0 && body.length()) message += "\n" + body.substring(0, 160);
      showText(title, message, true);
      return;
    }
    String transcript;
    if (response.length() && response[0] == '{') aijson::str(response.c_str(), "text", transcript); else transcript = response;
    transcript.replace('\n', ' ');
    transcript.trim();
    if (transcript.isEmpty()) showText(title, "Речь не распознана. Попробуйте ещё раз.", true);
    else kb.appendText(transcript.c_str());
  }

  void aiAsk(const char *q) {
    const bool apWas = web.active();
    drawStatus("Подключение", "к Wi-Fi", 0);
    WiFi.mode(apWas ? WIFI_AP_STA : WIFI_STA);
    WiFi.begin(settings.staSsid, settings.staPass[0] ? settings.staPass : nullptr);
    uint32_t t0 = millis(), tDot = t0;
    int step = 0;
    bool cancel = false;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
      delay(50);
      rgbTick(millis());
      if (apWas) web.service();
      if (millis() - tDot >= 300) { tDot = millis(); drawStatus("Подключение", "к Wi-Fi", ++step); }
      if (!digitalRead(cfg::PIN_UP) || !digitalRead(cfg::PIN_DOWN) || !digitalRead(cfg::PIN_OK)) { cancel = true; break; }  // любая кнопка - отмена
    }
    if (cancel || WiFi.status() != WL_CONNECTED) {
      aiDisconnect(apWas);
      justWoke = true;  // дождаться отпускания кнопок
      if (!cancel) showText("Ошибка ИИ", String("Не удалось подключиться к сети \"") + settings.staSsid + "\". Проверьте имя и пароль в настройках Wi-Fi.", true);
      return;
    }
    drawStatus("Запрос к ИИ", "ждите ответ", 1);
    String qe; jsonEsc(qe, q);
    if (aiMem) while (aiHistN && (psramFound() ? aiHistBytes() * 12 / 10 + 100000 > ESP.getFreePsram() : qe.length() + aiHistBytes() * 11 / 10 + 40000 > ESP.getMaxAllocHeap())) aiHistDropOldest();  // не больше, чем влезет в PSRAM (или в кучу без неё)
    String modelId = settings.model;
    if (!settings.endpoint[0] && modelId.indexOf('/') < 0) modelId = String("openai/") + modelId;
    PsBuf body;  // тело запроса - в PSRAM
    body.reserve(qe.length() + (aiMem ? aiHistBytes() * 11 / 10 + aiHistN * 60 : 0) + 700);
    body += "{\"model\":\""; body += modelId;
    body += "\",\"max_tokens\":2500,\"messages\":[{\"role\":\"system\",\"content\":\"";
    jsonEsc(body, AI_SYS);
    body += "\"}";
    if (aiMem) for (int i = 0; i < aiHistN; i++) {
      body += ",{\"role\":\"user\",\"content\":\""; jsonEsc(body, aiHist[i].q.c_str()); body += "\"}";
      body += ",{\"role\":\"assistant\",\"content\":\""; jsonEsc(body, aiHist[i].a.c_str()); body += "\"}";
    }
    body += ",{\"role\":\"user\",\"content\":\""; body += qe; body += "\"}]}";
    if (ESP.getMaxAllocHeap() < 45000) {  // TLS нужно ~40 КБ непрерывной памяти
      aiDisconnect(apWas);
      showText("Ошибка ИИ", "Недостаточно свободной памяти для защищённого соединения. Очистите историю чата (выйдите из чата с памятью) или перезагрузите устройство.", true);
      return;
    }
    WiFiClientSecure cli;
    cli.setInsecure();  // без проверки сертификата (экономит память и не требует хранить корневые сертификаты)
    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(30000);
    String resp;
    int code = -1;
    const char *url = settings.endpoint[0] ? settings.endpoint : "https://api.proxyapi.ru/v1/chat/completions";
    WiFiClient plain;
    if (strncmp(url, "https://", 8) ? http.begin(plain, url) : http.begin(cli, url)) {
      http.addHeader("Content-Type", "application/json");
      if (settings.apiKey[0]) http.addHeader("Authorization", String("Bearer ") + settings.apiKey);
      code = http.POST(const_cast<uint8_t *>(body.data()), body.length());
      if (code > 0) resp = http.getString();
      http.end();
    }
    aiDisconnect(apWas);
    String ans;
    if (code == 200 && aijson::str(resp.c_str(), "content", ans, strstr(strstr(resp.c_str(), "\"choices\"") ? strstr(resp.c_str(), "\"choices\"") : resp.c_str(), "\"message\"")) && ans.length()) {
      if (strstr(resp.c_str(), "\"finish_reason\":\"length\"")) ans += "\n[ответ обрезан лимитом]";
      if (aiMem) aiHistPush(q, ans);
      kb.clear();
      showText("Ответ ИИ", ans, true, true);
      aiAnswer = true; aiSaved = false;
      return;
    }
    String e, m;
    aijson::str(resp.c_str(), "message", e);
    if (code <= 0) m = "Нет связи с сервером ProxyAPI. Проверьте интернет (код " + String(code) + ").";
    else if (code == 401) m = "Неверный API-ключ (401).";
    else if (code == 402) m = "Недостаточно средств на балансе ProxyAPI (402).";
    else if (code == 429) m = "Слишком много запросов (429), подождите немного.";
    else if (code == 200) m = strstr(resp.c_str(), "\"finish_reason\":\"length\"") ? "Пустой ответ: модель потратила весь лимит на рассуждения. Выберите модель без рассуждений." : "Пустой ответ от ИИ.";
    else m = "Ошибка сервера, код " + String(code) + ".";
    if (e.length()) { m += "\n"; m += e; }
    // ProxyAPI возвращает подробности ошибки в JSON; покажем тело ответа,
    // если поле message не удалось извлечь нашим компактным JSON-парсером.
    if (code >= 400 && !resp.isEmpty() && e.isEmpty()) {
      m += "\nОтвет API: ";
      m += resp.substring(0, 220);
    }
    showText("Ошибка ИИ", m, true);
  }

  void restoreView() {  // после включения: тот же файл и та же страница
    if (!settings.resume || !settings.lastOpen || !settings.lastFile[0]) return;
    const Entry *e = files.current();
    if (!e || e->isDir || e->isVideo || strcmp(e->path, settings.lastFile)) return;
    if (e->isImage) reader.openImage(e->path);
    else {
      reader.openText(e->path);
      oled.clear();
      if (reader.isRich()) reader.setRichPos(settings.lastPos);  // файл с формулами: позиция - смещение в пикселях
      else {
        for (int i = 0; i < cfg::MAX_PAGES && reader.pagePos() < settings.lastPos; i++) { reader.draw(oled); if (!reader.next()) break; }  // страницы строятся по порядку
        if (reader.pagePos() > settings.lastPos) reader.prev();
      }
    }
    state = ST_VIEW;
  }

  void savePos() {  // запомнить страницу открытого файла (не ответа ИИ)
    if (reader.bar) return;
    settings.lastOpen = true; settings.lastPos = reader.pagePos(); settings.touch(millis());
  }

  void netTest() {  // проверка связи с сервером ProxyAPI
    if (!settings.staSsid[0]) { showText("Проверка связи", "Не указана сеть Wi-Fi. Меню 0000, раздел ОПЦИИ, Настройки Wi-Fi.", false); return; }
    const bool apWas = web.active();
    drawStatus("Подключение", "к Wi-Fi", 0);
    WiFi.mode(apWas ? WIFI_AP_STA : WIFI_STA);
    WiFi.begin(settings.staSsid, settings.staPass[0] ? settings.staPass : nullptr);
    uint32_t t0 = millis(), tDot = t0;
    int step = 0;
    bool cancel = false;
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
      delay(50);
      rgbTick(millis());
      if (apWas) web.service();
      if (millis() - tDot >= 300) { tDot = millis(); drawStatus("Подключение", "к Wi-Fi", ++step); }
      if (!digitalRead(cfg::PIN_UP) || !digitalRead(cfg::PIN_DOWN) || !digitalRead(cfg::PIN_OK)) { cancel = true; break; }
    }
    int code = -1;
    if (!cancel && WiFi.status() == WL_CONNECTED) {
      drawStatus("Проверка связи", "с ProxyAPI", 1);
      WiFiClientSecure cli;
      cli.setInsecure();
      HTTPClient http;
      http.setConnectTimeout(8000);
      http.setTimeout(8000);
      if (http.begin(cli, "https://api.proxyapi.ru/")) { code = http.GET(); http.end(); }  // любой ответ сервера = связь есть
    }
    aiDisconnect(apWas);
    justWoke = true;
    if (cancel) { draw(); return; }
    showText("Проверка связи", code > 0 ? "Есть соединение с сервером ProxyAPI." : "Нет соединения с сервером ProxyAPI.", false);
  }

  void openSelected() {
    const Entry *e = files.current();
    if (!e) return;
    if (e->isDir) { files.enterSelected(); draw(); return; }
    if (e->isVideo) {
      if (video.open(e->path, millis())) { state = ST_VIDEO; rememberSelection(); }
      else { drawStatus("Ошибка", "файл .hv повреждён", 0); delay(900); }
      draw();
      return;
    }
    if (e->isImage) reader.openImage(e->path);
    else
      reader.openText(e->path);
    state = ST_VIEW;
    rememberSelection();
    settings.lastOpen = true; settings.lastPos = 0;
    draw();
  }

  void changeBrightness(int delta) {
    settings.brightness = (uint8_t)constrain((int)settings.brightness + delta, 5, 255);
    oled.setBrightness(settings.brightness);
    settings.touch(millis());
    draw();
  }

  void toggleWifi() {
    if (!web.active()) { web.start(); state = ST_WIFI; }
    else { web.stop(); state = ST_LIST; files.refresh(); }
    lastActivity = millis();
    draw();
  }
};

static App app;  

void setup() { app.begin(); }
void loop() { app.loop(); }
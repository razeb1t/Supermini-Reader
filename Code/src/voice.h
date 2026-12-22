#pragma once

#include <Arduino.h>
#include <algorithm>
#include <math.h>
#include <driver/gpio.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>

// Запись с INMP441 (I2S) целиком в PSRAM: готовое тело multipart-запроса (префикс + WAV + звук + суффикс).
// После записи звук сам подстраивается (шёпот/голос, шум, громкость): срез щелчка кнопки, фильтр,
// обрезка тишины по краям и нормализация по громкости речи с мягким ограничителем.
namespace voice {
constexpr char PATH[] = "/_voice.tmp";  // имя оставлено для списков скрытых файлов, запись идёт в PSRAM
constexpr char CONTENT_TYPE[] = "multipart/form-data; boundary=SuperminiReaderVoice2026";
constexpr char SUFFIX[] = "\r\n--SuperminiReaderVoice2026--\r\n";
constexpr uint32_t RATE = 16000;
constexpr uint32_t MAX_MS = 20000;
constexpr size_t MAX_BYTES = RATE * sizeof(int16_t) * MAX_MS / 1000;
constexpr size_t FRAME = RATE / 50;  // 20 мс
constexpr i2s_port_t PORT = I2S_NUM_0;

class Capture {
 public:
  ~Capture() {
    stop();
    if (buf) heap_caps_free(buf);
  }

  const char *begin(int sck, int ws, int sd, const char *model, const char *lang = "ru") {
    auto field = [](const char *name, const String &value) {
      return String("--SuperminiReaderVoice2026\r\nContent-Disposition: form-data; name=\"") + name + "\"\r\n\r\n" + value + "\r\n";
    };
    String head = field("model", model);
    head += field("temperature", "0");  // 0 = Whisper сам повышает температуру только при низкой уверенности: меньше выдумок
    if (lang && lang[0]) head += field("language", lang);  // явный язык: автоопределение на тихой/короткой речи даёт «лапшу»
    head += "--SuperminiReaderVoice2026\r\nContent-Disposition: form-data; name=\"file\"; filename=\"question.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
    headLen = head.length();
    pcmOff = (headLen + 44 + 3) & ~(size_t)3;  // звук выровнен по 4 байта (доступ как к int16_t)
    startOff = pcmOff - 44 - headLen;
    buf = static_cast<uint8_t *>(heap_caps_malloc(pcmOff + MAX_BYTES + sizeof SUFFIX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return "Не хватает PSRAM для записи. Проверьте, что PSRAM включена в настройках платы.";
    memcpy(buf + startOff, head.c_str(), headLen);

    i2s_config_t config{};
    config.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX);
    config.sample_rate = RATE;
    config.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
    config.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
    config.communication_format = I2S_COMM_FORMAT_STAND_I2S;
    config.dma_buf_count = 6;
    config.dma_buf_len = 256;
    if (i2s_driver_install(PORT, &config, 0, nullptr) != ESP_OK) return "Не удалось запустить I2S.";
    installed = true;

    i2s_pin_config_t pins{};
    pins.mck_io_num = I2S_PIN_NO_CHANGE;
    pins.bck_io_num = sck;
    pins.ws_io_num = ws;
    pins.data_out_num = I2S_PIN_NO_CHANGE;
    pins.data_in_num = sd;
    if (i2s_set_pin(PORT, &pins) != ESP_OK) return "Не удалось настроить выводы I2S.";
    gpio_set_pull_mode(static_cast<gpio_num_t>(sd), GPIO_PULLDOWN_ONLY);
    return nullptr;
  }

  const char *sample(bool save) {
    int32_t raw[256];
    size_t received = 0;
    if (i2s_read(PORT, raw, sizeof raw, &received, pdMS_TO_TICKS(120)) != ESP_OK || !received) {
      return "Нет данных I2S. Проверьте SCK, WS и SD.";
    }
    if (!save) return nullptr;

    int16_t pcm[128];
    const size_t count = received / (2 * sizeof raw[0]);
    for (size_t index = 0; index < count; ++index) {
      const int32_t input = (raw[2 * index] >> 13) + (raw[2 * index + 1] >> 13);  // +18 дБ: шёпот выше шума квантования, громкая речь не клиппирует
      dc += (input - dc) / 128;
      pcm[index] = static_cast<int16_t>(constrain(input - dc, -32768, 32767));
    }
    const size_t bytes = count * sizeof pcm[0];
    if (audioBytes + bytes <= MAX_BYTES) {  // переполнение буфера невозможно: лишнее отбрасывается
      memcpy(buf + pcmOff + audioBytes, pcm, bytes);
      audioBytes += bytes;
    }
    return nullptr;
  }

  const char *finish() {
    stop();
    size_t n = audioBytes / 2;
    if (n > RATE) n -= RATE / 8;  // последние 125 мс - щелчок кнопки «стоп»
    if (n < RATE / 3) return "Говорите дольше.";
    int16_t *x = reinterpret_cast<int16_t *>(buf + pcmOff);

    // 1. биквад ФВЧ (Баттерворт) на месте
    auto highpass = [&](float hz) {
      const float w0 = 2.0f * (float)M_PI * hz / RATE, c = cosf(w0), al = sinf(w0) / 1.41421356f;
      const float a0 = 1.0f + al, b0 = (1.0f + c) / 2.0f / a0, b1 = -(1.0f + c) / a0, a1 = -2.0f * c / a0, a2 = (1.0f - al) / a0;
      float z1 = 0, z2 = 0;
      for (size_t i = 0; i < n; i++) {
        const float in = x[i], out = b0 * in + z1;
        z1 = b1 * in - a1 * out + z2;
        z2 = b0 * in - a2 * out;
        x[i] = (int16_t)constrain((int)out, -32767, 32767);
      }
    };
    highpass(100.0f);

    // 2. энергия по кадрам 20 мс: уровень шума (10%) и уровень речи (95%)
    const size_t frames = n / FRAME;
    if (frames < 12) return "Говорите дольше.";
    uint16_t *rms = static_cast<uint16_t *>(malloc(frames * 2 * sizeof(uint16_t)));
    if (!rms) return "Не хватает памяти для обработки звука.";
    uint16_t *srt = rms + frames;
    auto measure = [&]() {
      for (size_t f = 0; f < frames; f++) {
        float sum = 0;
        for (size_t i = 0; i < FRAME; i++) { const float v = x[f * FRAME + i]; sum += v * v; }
        rms[f] = srt[f] = (uint16_t)min(65535.0f, sqrtf(sum / FRAME));
      }
    };
    measure();
    // шёпот или голос: у голоса есть основной тон (повторяемость 80-400 Гц), у шёпота нет
    std::sort(srt, srt + frames);
    if (isWhisper(x, rms, frames, srt[frames * 3 / 4])) {
      highpass(200.0f);
      highpass(200.0f);
      measure();
    }
    std::sort(srt, srt + frames);
    const float noise = srt[frames / 10], loud = srt[frames * 95 / 100];
    // порог сам зависит от обстановки: чем чище запись, тем выше отрыв от шума
    const float k = constrain(0.8f * sqrtf(loud / max(noise, 1.0f)), 1.4f, 2.5f);
    const float thr = max(max(noise * k, noise + (loud - noise) * 0.12f), 6.0f);
    if (loud < noise * 1.8f || loud < 10.0f) { free(rms); return "Речь не слышна. Говорите ближе к микрофону."; }

    // 3. обрезаем тишину по краям (по ней Whisper «дописывает» субтитры), оставляя 240 мс до и 360 мс после речи
    size_t first = frames, last = 0, voiced = 0;
    for (size_t f = 0; f < frames; f++) if (rms[f] > thr) { if (first == frames) first = f; last = f; voiced++; }
    if (voiced < 8) { free(rms); return "Речь не слышна. Говорите ближе к микрофону."; }
    const size_t from = first > 12 ? first - 12 : 0, to = min(frames, last + 1 + 18);
    memmove(x, x + from * FRAME, (to - from) * FRAME * sizeof(int16_t));
    n = (to - from) * FRAME;

    free(rms);

    // 4. громкость по речи (а не по пику: один щелчок не «задавит» шёпот), всплески мягко ограничиваются.
    // Шумоподавитель убран: он приглушал слабые согласные.
    {
      const float g = constrain(3500.0f / loud, 0.7f, 300.0f);
      for (size_t i = 0; i < n; i++) {
        const float v = x[i] * g;
        float m = fabsf(v);
        if (m > 24000.0f) m = 24000.0f + 8000.0f * tanhf((m - 24000.0f) / 8000.0f);
        x[i] = (int16_t)copysignf(min(m, 32767.0f), v);
      }
    }

    audioBytes = n * sizeof(int16_t);
    writeHeader();
    memcpy(buf + pcmOff + audioBytes, SUFFIX, sizeof SUFFIX - 1);
    total = pcmOff + audioBytes + sizeof SUFFIX - 1 - startOff;
    return nullptr;
  }

  const uint8_t *data() const { return buf + startOff; }
  size_t size() const { return total; }

 private:
  uint8_t *buf = nullptr;
  bool installed = false;
  size_t headLen = 0, pcmOff = 0, startOff = 0, audioBytes = 0, total = 0;
  int32_t dc = 0;

  // проверяет до ~40 самых громких кадров; голос - если периодичных не меньше 20%
  static bool isWhisper(const int16_t *x, const uint16_t *rms, size_t frames, uint16_t level) {
    size_t loudCount = 0;
    for (size_t f = 0; f + 1 < frames; f++) if (rms[f] >= level) loudCount++;
    const size_t step = loudCount / 40 + 1;
    size_t seen = 0, checked = 0, periodic = 0;
    for (size_t f = 0; f + 1 < frames; f++) {
      if (rms[f] < level || seen++ % step) continue;
      const int16_t *p = x + f * FRAME;
      checked++;
      for (size_t lag = RATE / 400; lag <= RATE / 80; lag++) {
        float ab = 0, aa = 1, bb = 1;
        for (size_t i = 0; i < FRAME; i++) {
          const float a = p[i], b = p[i + lag];
          ab += a * b; aa += a * a; bb += b * b;
        }
        if (ab > 0.6f * sqrtf(aa * bb)) { periodic++; break; }
      }
    }
    return periodic * 5 < checked;
  }

  void stop() {
    if (installed) i2s_driver_uninstall(PORT);
    installed = false;
  }

  void writeHeader() {
    const uint32_t riffSize = 36 + audioBytes, byteRate = RATE * sizeof(int16_t), byteCount = audioBytes;
    uint8_t header[44] = {
        'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
        16,0,0,0, 1,0,1,0, 0,0,0,0, 0,0,0,0, 2,0,16,0,
        'd','a','t','a', 0,0,0,0};
    memcpy(header + 4, &riffSize, sizeof riffSize);
    memcpy(header + 24, &RATE, sizeof RATE);
    memcpy(header + 28, &byteRate, sizeof byteRate);
    memcpy(header + 40, &byteCount, sizeof byteCount);
    memcpy(buf + pcmOff - 44, header, sizeof header);
  }
};
}  // namespace voice

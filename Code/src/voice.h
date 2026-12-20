#pragma once

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>

// Запись с INMP441 (I2S) целиком в PSRAM: готовое тело multipart-запроса (префикс + WAV + звук + суффикс).
namespace voice {
constexpr char PATH[] = "/_voice.tmp";  // имя оставлено для списков скрытых файлов, запись теперь идёт в PSRAM
constexpr char CONTENT_TYPE[] = "multipart/form-data; boundary=SuperminiReaderVoice2026";
constexpr char SUFFIX[] = "\r\n--SuperminiReaderVoice2026--\r\n";
constexpr uint32_t RATE = 16000;
constexpr uint32_t MAX_MS = 20000;
constexpr size_t MAX_BYTES = RATE * sizeof(int16_t) * MAX_MS / 1000;
constexpr i2s_port_t PORT = I2S_NUM_0;

// Поток-обёртка над буфером в PSRAM: HTTPClient отправляет его небольшими порциями (надёжнее одного огромного write по TLS)
class MemoryStream : public Stream {
 public:
  MemoryStream(const uint8_t *d, size_t n) : data(d), len(n) {}
  size_t size() const { return len; }
  int available() override { return len - pos; }
  int read() override { return pos < len ? data[pos++] : -1; }
  int peek() override { return pos < len ? data[pos] : -1; }
  size_t readBytes(char *b, size_t n) override {
    n = min(n, len - pos);
    memcpy(b, data + pos, n);
    pos += n;
    return n;
  }
  size_t write(uint8_t) override { return 0; }
  void flush() override {}

 private:
  const uint8_t *data;
  size_t len, pos = 0;
};

class Capture {
 public:
  ~Capture() {
    stop();
    if (buf) heap_caps_free(buf);
  }

  const char *begin(int sck, int ws, int sd, const char *model) {
    const String head = String("--SuperminiReaderVoice2026\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n") + model +
                        "\r\n--SuperminiReaderVoice2026\r\nContent-Disposition: form-data; name=\"file\"; filename=\"question.wav\"\r\n"
                        "Content-Type: audio/wav\r\n\r\n";
    headLen = head.length();
    pcmOff = headLen + 44;
    buf = static_cast<uint8_t *>(heap_caps_malloc(pcmOff + MAX_BYTES + sizeof SUFFIX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) return "Не хватает PSRAM для записи. Проверьте, что PSRAM включена в настройках платы.";
    memcpy(buf, head.c_str(), headLen);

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
      const int32_t input = (raw[2 * index] >> 12) + (raw[2 * index + 1] >> 12);
      dc += (input - dc) / 128;
      const int32_t value = constrain(input - dc, -32768, 32767);
      pcm[index] = static_cast<int16_t>(value);
      if (value > peak) peak = value;
      if (-value > peak) peak = -value;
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
    if (audioBytes < RATE * sizeof(int16_t) / 3) return "Говорите дольше.";
    if (peak < 32) return "Сигнал слишком тихий. Проверьте питание и L/R → GND.";
    writeHeader();
    memcpy(buf + pcmOff + audioBytes, SUFFIX, sizeof SUFFIX - 1);
    total = pcmOff + audioBytes + sizeof SUFFIX - 1;
    return nullptr;
  }

  const uint8_t *data() const { return buf; }
  size_t size() const { return total; }

 private:
  uint8_t *buf = nullptr;
  bool installed = false;
  size_t headLen = 0, pcmOff = 0, audioBytes = 0, total = 0;
  int32_t peak = 0, dc = 0;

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
    memcpy(buf + headLen, header, sizeof header);
  }
};
}  // namespace voice

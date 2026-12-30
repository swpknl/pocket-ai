#include "ir_remote.h"

#include <driver/rmt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/ringbuf.h>

namespace
{
constexpr gpio_num_t IR_TX_PIN = GPIO_NUM_46;
constexpr gpio_num_t IR_RX_PIN = GPIO_NUM_42;
constexpr rmt_channel_t TX_CH = RMT_CHANNEL_0;
constexpr rmt_channel_t RX_CH = RMT_CHANNEL_4;

bool txReady = false;

bool txInit()
{
  if (txReady)
    return true;

  rmt_config_t c = RMT_DEFAULT_CONFIG_TX(IR_TX_PIN, TX_CH);
  c.clk_div = 80; // 80 MHz / 80 = 1 us ticks
  c.tx_config.carrier_en = true;
  c.tx_config.carrier_freq_hz = 38000;
  c.tx_config.carrier_duty_percent = 33;
  c.tx_config.carrier_level = RMT_CARRIER_LEVEL_HIGH;
  c.tx_config.idle_output_en = true;
  c.tx_config.idle_level = RMT_IDLE_LEVEL_LOW;

  if (rmt_config(&c) != ESP_OK)
    return false;
  if (rmt_driver_install(TX_CH, 0, 0) != ESP_OK)
    return false;

  txReady = true;
  return true;
}

inline uint16_t clampUs(uint32_t us)
{
  return us > 32767 ? 32767 : (us == 0 ? 1 : us);
}

bool push(uint16_t *out, size_t capacity, size_t &n, uint16_t v)
{
  if (n >= capacity)
    return false;
  out[n++] = v;
  return true;
}
} // namespace

bool irSend(const uint16_t *timings, size_t count, uint8_t repeats,
            uint16_t gapMs)
{
  if (count == 0 || !txInit())
    return false;

  const size_t itemCount = (count + 1) / 2;
  rmt_item32_t *items = static_cast<rmt_item32_t *>(
      malloc(itemCount * sizeof(rmt_item32_t)));
  if (!items)
    return false;

  for (size_t i = 0; i < itemCount; ++i)
  {
    items[i].duration0 = clampUs(timings[2 * i]);
    items[i].level0 = 1;
    items[i].duration1 =
        (2 * i + 1 < count) ? clampUs(timings[2 * i + 1]) : 1;
    items[i].level1 = 0;
  }

  bool ok = true;
  for (uint8_t r = 0; r < repeats && ok; ++r)
  {
    if (r > 0)
      delay(gapMs);
    ok = rmt_write_items(TX_CH, items, itemCount, true) == ESP_OK;
  }

  free(items);
  return ok;
}

size_t irLearn(uint16_t *out, size_t capacity, uint32_t timeoutMs,
               bool (*cancel)())
{
  rmt_config_t c = RMT_DEFAULT_CONFIG_RX(IR_RX_PIN, RX_CH);
  c.clk_div = 80;
  c.mem_block_num = 2;
  c.rx_config.filter_en = true;
  c.rx_config.filter_ticks_thresh = 100;  // ignore pulses < 100 us
  c.rx_config.idle_threshold = 25000;     // frame ends after 25 ms of silence

  if (rmt_config(&c) != ESP_OK)
    return 0;
  gpio_set_pull_mode(IR_RX_PIN, GPIO_PULLUP_ONLY);
  if (rmt_driver_install(RX_CH, 4096, 0) != ESP_OK)
    return 0;

  RingbufHandle_t rb = nullptr;
  rmt_get_ringbuf_handle(RX_CH, &rb);
  rmt_rx_start(RX_CH, true);

  size_t n = 0;
  const unsigned long deadline = millis() + timeoutMs;

  while (rb && millis() < deadline)
  {
    if (cancel && cancel())
    {
      Serial.println("IR learn: cancelled (shake or A press)");
      break;
    }

    size_t size = 0;
    rmt_item32_t *items = static_cast<rmt_item32_t *>(
        xRingbufferReceive(rb, &size, pdMS_TO_TICKS(100)));
    if (!items)
      continue;

    n = 0;
    const size_t itemCount = size / sizeof(rmt_item32_t);
    for (size_t i = 0; i < itemCount; ++i)
    {
      if (items[i].duration0 == 0 || !push(out, capacity, n, items[i].duration0))
        break;
      if (items[i].duration1 == 0 || !push(out, capacity, n, items[i].duration1))
        break;
    }
    vRingbufferReturnItem(rb, items);
    Serial.printf("IR learn: chunk of %u items -> %u timings\n",
                  static_cast<unsigned>(itemCount),
                  static_cast<unsigned>(n));

    if (n >= 6) // anything shorter is noise
      break;
    n = 0;
  }

  if (n == 0 && millis() >= deadline)
    Serial.println("IR learn: timed out, nothing received");
  rmt_rx_stop(RX_CH);
  rmt_driver_uninstall(RX_CH);
  return n;
}

size_t irBuildNec(uint16_t *out, size_t capacity, uint32_t value,
                  uint16_t headerMark, uint16_t headerSpace)
{
  size_t n = 0;
  push(out, capacity, n, headerMark);
  push(out, capacity, n, headerSpace);
  for (int bit = 31; bit >= 0; --bit)
  {
    push(out, capacity, n, 560);
    push(out, capacity, n, (value >> bit) & 1 ? 1690 : 560);
  }
  push(out, capacity, n, 560); // stop mark
  return n;
}

size_t irBuildSony(uint16_t *out, size_t capacity, uint32_t value,
                   uint8_t bits)
{
  size_t n = 0;
  push(out, capacity, n, 2400);
  push(out, capacity, n, 600);
  for (int bit = bits - 1; bit >= 0; --bit)
  {
    push(out, capacity, n, (value >> bit) & 1 ? 1200 : 600);
    push(out, capacity, n, 600);
  }
  return n;
}

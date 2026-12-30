#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <Preferences.h>
#include <mbedtls/base64.h>
#include <LittleFS.h>

#include "ir_remote.h"

#include "secrets.h"

// secrets.h defines:
// WIFI_SSID
// WIFI_PASSWORD
// WIFI_SSID_FALLBACK (optional; leave "" to skip)
// WIFI_PASSWORD_FALLBACK
// OPENCODE_API_KEY (OpenCode Go key, chat)
// OPENROUTER_API_KEY (speech-to-text)

// Everything (chat and speech-to-text) goes through OpenCode Go.
const char *OPENCODE_URL =
    "https://opencode.ai/inference/go/openai/v1/chat/completions";

// Chat models, cycled by double-tapping A. The first is the default; the
// next one in the list is the fallback if a model is rate-limited.
struct ModelOption
{
  const char *id;
  const char *label;
};

const ModelOption MODELS[] = {
    {"claude-haiku-5-5", "Haiku 5.5"},
    {"gpt-6-luna", "GPT-6 Luna"},
    {"grok-4.7", "Grok 4.7"},
    {"deepseek-v4.1-flash", "DeepSeek Flash"},
    {"glm-5.3-flash", "GLM Flash"},
};
constexpr size_t MODEL_COUNT = sizeof(MODELS) / sizeof(MODELS[0]);

// Speech-to-text stays on OpenRouter: OpenCode Go has no transcription
// endpoint. TRANSCRIBE_MODEL is free; the fallback is the cheapest paid one
// ($0.0000033/s of audio), retried once if the primary is rate-limited.
const char *TRANSCRIBE_URL =
    "https://openrouter.ai/api/v1/audio/transcriptions";
const char *TRANSCRIBE_MODEL = "fish-audio/transcribe-2-pro:free";
const char *TRANSCRIBE_MODEL_FALLBACK = "openai/whisper-large-v3-turbo";

constexpr uint32_t SAMPLE_RATE = 16000;
constexpr unsigned long IDLE_SLEEP_MS = 2UL * 60UL * 1000UL;
constexpr unsigned long SLEEP_HOLD_MS = 3000;
// StickS3 Button A is active-low on GPIO11.
constexpr gpio_num_t WAKE_BUTTON_PIN = GPIO_NUM_11;
constexpr size_t CHUNK_SAMPLES = 1600;
constexpr size_t MAX_RECORD_SECONDS = 30;
constexpr size_t MAX_SAMPLES =
    SAMPLE_RATE * MAX_RECORD_SECONDS;

enum class Screen
{
  Home,
  Text,
  Battery,
  Status,
  Remote
};

Screen currentScreen = Screen::Home;

String screenText;
String serialQuestion;

size_t pageStart = 0;
size_t nextPageStart = 0;
size_t pageStack[64];
int pageDepth = 0;

bool waitForARelease = false;
bool waitForBRelease = false;
bool bHoldHandled = false;
bool sleepPending = false;
unsigned long lastActivity = 0;
constexpr unsigned long A_HOLD_MS = 350;
constexpr unsigned long TAP_WINDOW_MS = 300;
constexpr int LOW_BATTERY_PCT = 20;
constexpr unsigned long SLEEP_WARN_MS = 15000;
constexpr float SHAKE_G = 2.5f;
constexpr unsigned long HISTORY_TTL_MS = 5UL * 60UL * 1000UL;
void bShortAction(bool leaveAtEnd);

Preferences prefs;
size_t modelIndex = 0;
int tapCount = 0;
unsigned long lastTapAt = 0;
unsigned long lastShake = 0;
unsigned long lastHomeDraw = 0;

// Follow-up questions: the last few exchanges are sent along with each new
// question, and forgotten after HISTORY_TTL_MS of silence or a reboot.
struct Exchange
{
  String question;
  String answer;
};
constexpr size_t HISTORY_MAX = 3;
Exchange history[HISTORY_MAX];
size_t historyCount = 0;
unsigned long lastAnswerAt = 0;
String lastQuestion;

unsigned long lastBatteryRefresh = 0;

// ---------- Display ----------

void showStatus(const String &text)
{
  currentScreen = Screen::Status;

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(4, 4);
  M5.Display.println(text);

  Serial.println(text);
}

void showPage()
{
  currentScreen = Screen::Text;

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(0, 0);

  // Default font at size 2: 12 pixels wide, 16 high.
  const int charWidth = 12;
  const int lineHeight = 16;
  const int footerHeight = 36;

  const int columns =
      M5.Display.width() / charWidth;

  const int rows =
      (M5.Display.height() - footerHeight) / lineHeight;

  size_t position = pageStart;

  for (int row = 0;
       row < rows && position < screenText.length();
       ++row)
  {
    String line;

    while (
        position < screenText.length() &&
        line.length() < static_cast<unsigned>(columns))
    {
      const char ch = screenText[position++];

      if (ch == '\r')
        continue;
      if (ch == '\n')
        break;

      line += ch;
    }

    M5.Display.setCursor(0, row * lineHeight);
    M5.Display.print(line);
  }

  nextPageStart = position;

  M5.Display.setCursor(
      0,
      M5.Display.height() - 2 * lineHeight);

  M5.Display.print(
      nextPageStart < screenText.length()
          ? "A:next  B:prev"
          : "A:home  B:prev");
  M5.Display.setCursor(0, M5.Display.height() - lineHeight);
  M5.Display.print("Hold A: ask");
}

void showMessage(const String &text)
{
  screenText = text;
  pageStart = 0;
  pageDepth = 0;

  showPage();
  Serial.println(text);
}

bool batteryLow()
{
  const int level = M5.Power.getBatteryLevel();
  return level >= 0 && level <= LOW_BATTERY_PCT && !M5.Power.isCharging();
}

long idleRemainingMs()
{
  const unsigned long idle = millis() - lastActivity;
  return idle >= IDLE_SLEEP_MS
             ? 0
             : static_cast<long>(IDLE_SLEEP_MS - idle);
}

// Parts of the home screen that change while it is shown: battery level,
// sleep countdown, low-battery warning. Each is padded so it overwrites.
void drawHomeDynamic()
{
  const int level = M5.Power.getBatteryLevel();
  const bool low = batteryLow();
  char buf[24];

  M5.Display.setTextSize(2);

  M5.Display.setCursor(M5.Display.width() - 5 * 12, 0);
  M5.Display.setTextColor(low ? TFT_RED : TFT_GREEN, TFT_BLACK);
  if (level >= 0)
    snprintf(buf, sizeof(buf), "%3d%%%c", level,
             M5.Power.isCharging() ? '+' : ' ');
  else
    snprintf(buf, sizeof(buf), "  --%% ");
  M5.Display.print(buf);

  const long secs = (idleRemainingMs() + 999) / 1000;
  M5.Display.setCursor(0, 6 * 16);
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  snprintf(buf, sizeof(buf), "Sleep in %ld:%02ld", secs / 60, secs % 60);
  M5.Display.printf("%-19s", buf);

  M5.Display.setCursor(0, 7 * 16);
  if (low)
  {
    M5.Display.setTextColor(TFT_WHITE, TFT_RED);
    M5.Display.printf("%-19s", "LOW BATTERY! Charge");
  }
  else
  {
    M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    M5.Display.printf("%-19s", "B hold 3s: sleep");
  }

  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  lastHomeDraw = millis();
}

void showHome()
{
  currentScreen = Screen::Home;
  M5.Power.setExtOutput(false, m5::ext_none); // IR/Grove rail off to save power

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(2);

  M5.Display.setCursor(0, 0);
  M5.Display.print("Pocket AI");
  M5.Display.setCursor(0, 1 * 16);
  M5.Display.print("Hold A: speak");
  M5.Display.setCursor(0, 2 * 16);
  M5.Display.print("Tap A: battery");
  M5.Display.setCursor(0, 3 * 16);
  M5.Display.printf("2xA: %s", MODELS[modelIndex].label);
  M5.Display.setCursor(0, 4 * 16);
  M5.Display.print("3xA or B: IR remote");
  M5.Display.setCursor(0, 5 * 16);
  M5.Display.print(
      WiFi.status() == WL_CONNECTED
          ? "WiFi: connected"
          : "WiFi: offline");

  drawHomeDynamic();

  Serial.println(
      "\nPocket AI ready. Hold A to speak, "
      "or type a question in Serial Monitor.");
}

// Shown on the answer and battery screens shortly before idle sleep.
void drawSleepWarning()
{
  const long remaining = idleRemainingMs();
  if (remaining > static_cast<long>(SLEEP_WARN_MS))
    return;

  char buf[24];
  snprintf(buf, sizeof(buf), "Sleep in %lds-tap A", (remaining + 999) / 1000);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(0, M5.Display.height() - 16);
  M5.Display.setTextColor(TFT_BLACK, TFT_YELLOW);
  M5.Display.printf("%-19s", buf);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
}

void showBatteryPage()
{
  currentScreen = Screen::Battery;
  lastBatteryRefresh = millis();

  const int level = M5.Power.getBatteryLevel();
  const bool charging = M5.Power.isCharging();

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setTextSize(2);
  M5.Display.setCursor(0, 0);

  M5.Display.println("Battery");
  M5.Display.println();

  if (level >= 0)
  {
    M5.Display.setTextColor(
        batteryLow() ? TFT_RED : TFT_GREEN, TFT_BLACK);
    M5.Display.printf("Level: %d%%\n", level);
  }
  else
  {
    M5.Display.println("Level: unknown");
  }

  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.println(
      charging ? "Charging" : "Not charging");
  // Diagnostics: battery voltage and the voltage seen on the USB input.
  M5.Display.printf(
      "%.2fV USB %.1fV\n",
      M5.Power.getBatteryVoltage() / 1000.0f,
      M5.Power.getVBUSVoltage() / 1000.0f);
  if (batteryLow())
    M5.Display.println("LOW - please charge");

  M5.Display.println("Tap A or B: home");
  M5.Display.println("Hold A: ask");
}

// Ignore buttons held during blocking network operations.
void resetButtonState()
{
  M5.update();

  waitForARelease = true;
  waitForBRelease = true;
  bHoldHandled = false;
  sleepPending = false;
  tapCount = 0;
  lastActivity = millis();
  lastShake = millis();
}

bool shakeDetected()
{
  float ax, ay, az;
  if (!M5.Imu.getAccel(&ax, &ay, &az))
    return false;
  const float g = sqrtf(ax * ax + ay * ay + az * az);
  if (g < SHAKE_G || millis() - lastShake < 1000)
    return false;
  lastShake = millis();
  return true;
}

bool connectWiFi(bool showFailure = true);

// Deep sleep draws far less current than light sleep. Waking resets the
// chip and reruns setup() from scratch, so no RAM state (screen, answer,
// page position) survives -- the device always boots back to the home
// screen after sleep.
void deepSleepNow()
{
  if (M5.getBoard() != m5::board_t::board_M5StickS3)
  {
    showMessage("Sleep requires StickS3.");
    resetButtonState();
    return;
  }

  const esp_err_t result =
      esp_sleep_enable_ext0_wakeup(WAKE_BUTTON_PIN, 0);

  if (result != ESP_OK)
  {
    showMessage("Could not configure wake button.");
    resetButtonState();
    return;
  }

  showStatus("Sleeping...\nPress A to wake");
  delay(1200);

  M5.Mic.end();
  M5.Speaker.end();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println("Deep sleeping. Press A to wake.");
  Serial.flush();
  M5.Display.sleep();
  M5.Display.waitDisplay();

  esp_deep_sleep_start();
  // Never reached: deep sleep resets the chip.
}

// While USB power is connected the stick is charging, and the power chip
// charges reliably only while the ESP32 is awake. So instead of deep sleep
// it turns the screen off and idles until A or B is pressed. On battery (or
// if the cable is pulled out) it falls back to real deep sleep.
bool usbPowered()
{
  return M5.Power.getVBUSVoltage() > 4000; // mV
}

void dockSleep()
{
  showStatus("Charging...\nTap A or B to wake");
  delay(1000);

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  M5.Mic.end();
  M5.Speaker.end();
  M5.Display.sleep();
  M5.Display.waitDisplay();
  setCpuFrequencyMhz(80);

  unsigned long lastCheck = millis();
  while (true)
  {
    M5.update();
    if (M5.BtnA.wasPressed() || M5.BtnB.wasPressed())
      break;

    if (millis() - lastCheck >= 2000)
    {
      lastCheck = millis();
      if (!usbPowered())
      {
        setCpuFrequencyMhz(240);
        deepSleepNow(); // unplugged: save the battery
      }
    }
    delay(30);
  }

  setCpuFrequencyMhz(240);
  M5.Display.wakeup();
  resetButtonState();
  connectWiFi(false);
  showHome();
}

void enterSleep()
{
  if (usbPowered())
    dockSleep();
  else
    deepSleepNow();
}

// ---------- Wi-Fi ----------

struct WifiNetwork
{
  const char *ssid;
  const char *password;
};

bool connectWiFi(bool showFailure)
{
  if (WiFi.status() == WL_CONNECTED)
    return true;

  const WifiNetwork networks[] = {
      {WIFI_SSID, WIFI_PASSWORD},
      {WIFI_SSID_FALLBACK, WIFI_PASSWORD_FALLBACK},
  };
  constexpr size_t networkCount = sizeof(networks) / sizeof(networks[0]);

  WiFi.mode(WIFI_STA);

  for (size_t i = 0; i < networkCount; ++i)
  {
    if (networks[i].ssid == nullptr || strlen(networks[i].ssid) == 0)
      continue;

    if (i > 0)
    {
      Serial.println("Retrying with fallback Wi-Fi network...");
      showStatus("Retrying...");
    }
    else
    {
      showStatus("Connecting...");
    }

    WiFi.begin(networks[i].ssid, networks[i].password);

    const unsigned long started = millis();

    while (
        WiFi.status() != WL_CONNECTED &&
        millis() - started < 30000)
    {
      M5.update();
      delay(20);
    }

    if (WiFi.status() == WL_CONNECTED)
      return true;

    WiFi.disconnect(true);
  }

  // Wake reconnects preserve the existing answer even if Wi-Fi is unavailable.
  if (showFailure)
    showMessage(
      "WiFi failed.\n"
      "Check your iPhone hotspot and\n"
      "Maximize Compatibility setting.\n\n"
      "Hold A to retry.");

  return false;
}

bool readyForRequest()
{
  if (
      strlen(OPENCODE_API_KEY) == 0 ||
      String(OPENCODE_API_KEY) == "YOUR_OPENCODE_API_KEY")
  {
    showMessage(
        "Set your OpenCode Go API key in secrets.h.");
    return false;
  }

  if (
      strlen(OPENROUTER_API_KEY) == 0 ||
      String(OPENROUTER_API_KEY) == "YOUR_OPENROUTER_API_KEY")
  {
    showMessage(
        "Set your OpenRouter API key in secrets.h\n(speech-to-text).");
    return false;
  }

  return connectWiFi();
}

// ---------- HTTP ----------

bool isRetryableStatus(int status)
{
  return status == 429 || status == 404 || status == 503 ||
         status == 500 || status == 502;
}

bool postRequest(
    const char *url,
    const String &contentType,
    uint8_t *body,
    size_t bodyLength,
    JsonDocument &response,
    int *statusOut = nullptr,
    const char *apiKey = OPENCODE_API_KEY,
    bool openCode = true)
{
  WiFiClientSecure tls;

  // Prototype only: skips server certificate verification.
  // For regular use, configure a trusted CA certificate
  // and synchronize the device clock.
  tls.setInsecure();

  HTTPClient http;

  http.useHTTP10(true);
  http.setReuse(false);
  http.setConnectTimeout(15000);
  http.setTimeout(60000);

  if (!http.begin(tls, url))
  {
    showMessage("Could not initialize HTTPS.");
    return false;
  }

  http.addHeader("Content-Type", contentType);
  http.addHeader("Accept", "application/json");
  http.addHeader(
      "Authorization",
      String("Bearer ") + apiKey);

  if (openCode)
  {
    // OpenCode Go rejects requests without a stable session ID.
    char session[32];
    snprintf(
        session,
        sizeof(session),
        "pocket-ai-%012llx",
        static_cast<unsigned long long>(ESP.getEfuseMac()));
    http.addHeader("x-opencode-session", session);
    http.setUserAgent("pocket-ai/1.0");
  }

  const int status = http.POST(body, bodyLength);

  if (statusOut)
    *statusOut = status;

  if (status <= 0)
  {
    const String error =
        HTTPClient::errorToString(status);

    http.end();
    showMessage("Connection error:\n" + error);
    return false;
  }

  String responseBody = http.getString();

  http.end();

  Serial.printf(
      "\nHTTP: %d | Received: %u\n",
      status,
      static_cast<unsigned>(responseBody.length()));

  if (responseBody.isEmpty())
  {
    showMessage(
        String("HTTP ") + status +
        "\nEmpty response.\nPlease try again.");
    return false;
  }

  const DeserializationError error =
      deserializeJson(response, responseBody);

  if (error)
  {
    Serial.print("JSON error: ");
    Serial.println(error.c_str());
    Serial.println(responseBody.substring(0, 1000));

    showMessage(
        String("HTTP ") + status +
        "\nJSON: " + error.c_str() +
        "\nSee Serial Monitor.");
    return false;
  }

  if (status != 200 || !response["error"].isNull())
  {
    const char *message =
        response["error"]["message"] | "Request failed";

    Serial.print("API error: ");
    serializeJson(response["error"], Serial);
    Serial.println();

    showMessage(
        String("HTTP ") + status + "\n" + message);
    return false;
  }

  return true;
}

// ---------- Chat ----------

void askQuestion(const String &question)
{
  lastQuestion = question;

  if (!readyForRequest())
    return;

  Serial.println("\nQuestion: " + question);
  showStatus(String("Thinking...\n") + MODELS[modelIndex].label);

  if (historyCount > 0 && millis() - lastAnswerAt > HISTORY_TTL_MS)
    historyCount = 0;

  JsonDocument response;
  bool ok = false;
  int status = 0;

  // Selected model first, then the next one in the list as a fallback.
  for (size_t attempt = 0; attempt < 2; ++attempt)
  {
    const char *model = MODELS[(modelIndex + attempt) % MODEL_COUNT].id;

    if (attempt > 0)
    {
      Serial.println("Retrying with fallback model...");
      showStatus("Retrying...");
    }

    String body;

    {
      JsonDocument request;

      request["model"] = model;
      request["stream"] = false;
      request["max_tokens"] = 1024;

      JsonArray messages =
          request["messages"].to<JsonArray>();

      JsonObject system = messages.add<JsonObject>();
      system["role"] = "system";
      system["content"] =
          "You are a helpful assistant on a tiny screen. "
          "Keep your final answer under 100 words. "
          "Use plain English and ASCII characters. "
          "Do not use markdown or emoji. "
          "Earlier questions in this chat may be follow-ups.";

      for (size_t h = 0; h < historyCount; ++h)
      {
        JsonObject q = messages.add<JsonObject>();
        q["role"] = "user";
        q["content"] = history[h].question;
        JsonObject a = messages.add<JsonObject>();
        a["role"] = "assistant";
        a["content"] = history[h].answer;
      }

      JsonObject user = messages.add<JsonObject>();
      user["role"] = "user";
      user["content"] = question;

      serializeJson(request, body);
    }

    response.clear();

    ok = postRequest(
        OPENCODE_URL,
        "application/json",
        reinterpret_cast<uint8_t *>(
            const_cast<char *>(body.c_str())),
        body.length(),
        response,
        &status);

    if (ok || !isRetryableStatus(status))
      break;
  }

  if (!ok)
    return;

  Serial.print("Model: ");
  Serial.println(response["model"] | "unknown");

  String reply;

  if (
      response["choices"][0]["message"]["content"]
          .is<const char *>())
  {
    reply =
        response["choices"][0]["message"]["content"]
            .as<String>();
  }

  reply.trim();

  if (reply.isEmpty())
  {
    const char *finish =
        response["choices"][0]["finish_reason"] | "unknown";

    Serial.print("Finish: ");
    Serial.println(finish);

    Serial.print("Usage: ");
    serializeJson(response["usage"], Serial);
    Serial.println();

    showMessage(
        String("No answer text.\nFinish: ") + finish +
        "\nShake to retry.");
    return;
  }

  if (historyCount == HISTORY_MAX)
  {
    for (size_t h = 1; h < HISTORY_MAX; ++h)
      history[h - 1] = history[h];
    --historyCount;
  }
  history[historyCount++] = {question, reply};
  lastAnswerAt = millis();

  showMessage(
      "You asked:\n" + question +
      "\n\nAnswer:\n" + reply);
}

// ---------- WAV formatting ----------

void put16(uint8_t *p, uint16_t value)
{
  p[0] = value & 0xff;
  p[1] = (value >> 8) & 0xff;
}

void put32(uint8_t *p, uint32_t value)
{
  p[0] = value & 0xff;
  p[1] = (value >> 8) & 0xff;
  p[2] = (value >> 16) & 0xff;
  p[3] = (value >> 24) & 0xff;
}

void writeWavHeader(uint8_t *wav, size_t samples)
{
  const uint32_t pcmBytes =
      samples * sizeof(int16_t);

  memcpy(wav, "RIFF", 4);
  put32(wav + 4, 36 + pcmBytes);

  memcpy(wav + 8, "WAVEfmt ", 8);
  put32(wav + 16, 16);
  put16(wav + 20, 1); // PCM
  put16(wav + 22, 1); // Mono
  put32(wav + 24, SAMPLE_RATE);
  put32(wav + 28, SAMPLE_RATE * 2);
  put16(wav + 32, 2);  // Block alignment
  put16(wav + 34, 16); // Bits per sample

  memcpy(wav + 36, "data", 4);
  put32(wav + 40, pcmBytes);
}

// ---------- Transcription ----------

String transcribe(uint8_t *wav, size_t wavLength)
{
  showStatus("Transcribing...");

  const String boundary = "----PocketAI7cf942e1";
  const String tail = "\r\n--" + boundary + "--\r\n";

  const char *models[] = {TRANSCRIBE_MODEL, TRANSCRIBE_MODEL_FALLBACK};
  constexpr size_t modelCount = sizeof(models) / sizeof(models[0]);

  JsonDocument response;
  bool ok = false;
  int status = 0;

  for (size_t i = 0; i < modelCount; ++i)
  {
    if (i > 0)
    {
      Serial.println("Retrying with fallback transcription model...");
      showStatus("Retrying...");
    }

    String head = "--" + boundary + "\r\n";
    head +=
        "Content-Disposition: form-data; "
        "name=\"model\"\r\n\r\n";
    head += models[i];

    head += "\r\n--" + boundary + "\r\n";
    head +=
        "Content-Disposition: form-data; "
        "name=\"file\"; filename=\"question.wav\"\r\n";
    head += "Content-Type: audio/wav\r\n\r\n";

    const size_t total =
        head.length() + wavLength + tail.length();

    uint8_t *upload = static_cast<uint8_t *>(
        heap_caps_malloc(
            total,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    if (!upload)
    {
      showMessage("Not enough PSRAM for audio upload.");
      return "";
    }

    memcpy(upload, head.c_str(), head.length());

    memcpy(
        upload + head.length(),
        wav,
        wavLength);

    memcpy(
        upload + head.length() + wavLength,
        tail.c_str(),
        tail.length());

    response.clear();

    ok = postRequest(
        TRANSCRIBE_URL,
        "multipart/form-data; boundary=" + boundary,
        upload,
        total,
        response,
        &status,
        OPENROUTER_API_KEY,
        false);

    heap_caps_free(upload);

    if (ok || !isRetryableStatus(status))
      break;
  }

  if (!ok)
    return "";

  Serial.print("Transcription model: ");
  Serial.println(response["model"] | "unknown");

  String text;

  if (response["text"].is<const char *>())
  {
    text = response["text"].as<String>();
  }

  // Some models add diarization/noise tags such as "<|speaker:0|> [noise]".
  int tagStart;
  while ((tagStart = text.indexOf("<|")) >= 0)
  {
    const int tagEnd = text.indexOf("|>", tagStart);
    if (tagEnd < 0)
      break;
    text.remove(tagStart, tagEnd + 2 - tagStart);
  }
  text.replace("[noise]", "");
  text.trim();

  if (text.isEmpty())
  {
    showMessage(
        "No speech recognized.\n"
        "Hold A and speak clearly,\n"
        "then release.");
    return "";
  }

  Serial.println("\nTranscribed question: " + text);
  return text;
}

// ---------- Recording ----------

void recordQuestion()
{
  if (!readyForRequest())
    return;

  M5.update();

  // Connecting may have taken time.
  if (!M5.BtnA.isPressed())
  {
    showMessage("Connected.\nHold A again to record.");
    return;
  }

  const size_t capacity =
      44 + MAX_SAMPLES * sizeof(int16_t);

  uint8_t *wav = static_cast<uint8_t *>(
      heap_caps_malloc(
          capacity,
          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

  if (!wav)
  {
    showMessage(
        "Audio needs PSRAM.\n"
        "Check your PlatformIO PSRAM settings.");
    return;
  }

  M5.Speaker.end();

  if (!M5.Mic.begin())
  {
    M5.Mic.end();
    heap_caps_free(wav);

    showMessage(
        "Microphone failed to start.\n"
        "Check M5Unified version.");
    return;
  }

  int16_t *pcm =
      reinterpret_cast<int16_t *>(wav + 44);

  size_t samples = 0;
  bool failed = false;
  bool cancelled = false;
  lastShake = millis(); // grace period so pressing A doesn't cancel

  showStatus(
      String("Recording...\nRelease A\nto send.\nShake/B: cancel"));

  while (samples + CHUNK_SAMPLES <= MAX_SAMPLES)
  {
    M5.update();

    if (!M5.BtnA.isPressed())
      break;

    if (shakeDetected() || M5.BtnB.wasPressed())
    {
      cancelled = true;
      break;
    }

    if (!M5.Mic.record(
            pcm + samples,
            CHUNK_SAMPLES,
            SAMPLE_RATE,
            false))
    {
      failed = true;
      break;
    }

    const unsigned long started = millis();

    while (M5.Mic.isRecording())
    {
      M5.update();
      delay(1);

      if (millis() - started > 2000)
      {
        failed = true;
        break;
      }
    }

    if (failed)
      break;

    samples += CHUNK_SAMPLES;
  }

  M5.Mic.end();

  if (cancelled)
  {
    heap_caps_free(wav);
    showMessage("Cancelled.\nHold A to ask again.");
    return;
  }

  if (failed)
  {
    heap_caps_free(wav);
    showMessage(
        "Microphone recording failed.\nPlease retry.");
    return;
  }

  if (samples < SAMPLE_RATE / 2)
  {
    heap_caps_free(wav);

    showMessage(
        "Recording too short.\n"
        "Hold A while speaking,\n"
        "then release.");
    return;
  }

  Serial.printf(
      "Recorded %.1f seconds\n",
      static_cast<double>(samples) / SAMPLE_RATE);

  // Quiet microphone: boost so the speech model can hear it.
  int peak = 0;
  for (size_t i = 0; i < samples; ++i)
    peak = max(peak, abs(static_cast<int>(pcm[i])));
  Serial.printf("Peak level: %d\n", peak);

  if (peak > 0 && peak < 12000)
  {
    const float gain = 16000.0f / peak;
    for (size_t i = 0; i < samples; ++i)
      pcm[i] = static_cast<int16_t>(
          constrain(static_cast<int>(pcm[i] * gain), -32768, 32767));
    Serial.printf("Applied gain x%.1f\n", gain);
  }

  writeWavHeader(wav, samples);

  const String question = transcribe(
      wav,
      44 + samples * sizeof(int16_t));

  heap_caps_free(wav);

  if (!question.isEmpty())
  {
    askQuestion(question);
  }
}

// ---------- Setup ----------

void setup()
{
  auto cfg = M5.config();
  cfg.internal_mic = true;
  cfg.internal_spk = false; // speaker amp interferes with IR reception

  M5.begin(cfg);
  Serial.begin(115200);

  // The StickS3 power chip's battery charging must be enabled explicitly.
  M5.Power.setBatteryCharge(true);

  M5.Display.setRotation(1);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);

  // Voice input only.
  M5.Speaker.end();
  M5.Mic.end();

  prefs.begin("pocketai", false);
  modelIndex = prefs.getUChar("model", 0);
  if (modelIndex >= MODEL_COUNT)
    modelIndex = 0;

  showStatus("Pocket AI");
  delay(500);

  if (connectWiFi())
  {
    showHome();
  }

  resetButtonState();
}

// ---------- B-button alternatives ----------
// A case makes B hard to press, so the same actions are reachable by
// shaking the device (IMU). The power button is owned by the PMIC.

// Same as a short press of B. From shake/PWR, the end of a long answer
// returns home instead of wrapping to the first page.
void bShortAction(bool leaveAtEnd)
{
  if (currentScreen == Screen::Battery && leaveAtEnd)
  {
    showHome();
  }
  else if (currentScreen == Screen::Home || currentScreen == Screen::Battery)
  {
    showBatteryPage();
  }
  else if (currentScreen == Screen::Text && !screenText.isEmpty())
  {
    if (leaveAtEnd && nextPageStart >= screenText.length())
    {
      showHome();
      return;
    }
    if (pageDepth < 64)
      pageStack[pageDepth++] = pageStart;
    pageStart = nextPageStart < screenText.length() ? nextPageStart : 0;
    showPage();
  }
}

// ---------- Infrared remote ----------
// Menu on the tiny screen, driven by A only:
//   tap = next item, hold = select, shake = back.

constexpr size_t DEV_COUNT = 4;
const char *const DEV_NAMES[DEV_COUNT] = {"Sony TV", "AC (learn)", "Audio/Projector", "Other"};
constexpr size_t MAX_BTN = 12;
const char *const BTN_NAMES[] = {"Power", "Vol+", "Vol-", "Mute", "Ch+", "Ch-",
                                 "Input", "OK", "Up", "Down"};
// Suggested order for an AC: each press sends the whole state, so learn one
// button per state you use.
const char *const AC_BTN_NAMES[] = {"Off",   "On 24C", "On 22C", "On 26C",
                                    "Temp+", "Temp-",  "Fan",    "Swing",
                                    "Sleep", "Turbo"};

struct IrButton
{
  bool used = false;
  char name[13] = "";
};
IrButton irButtons[DEV_COUNT][MAX_BTN];
bool irFsReady = false;

// Sony TV (SIRC, device address 1, 12-bit). The value is the 7-bit command
// then the 5-bit address, each sent LSB first, shown here as the MSB-first
// literal used with irBuildSony().
constexpr uint32_t sonyCode(uint32_t c, uint32_t a = 1)
{
  return ((c & 1) << 11) | ((c & 2) << 9) | ((c & 4) << 7) |
         ((c & 8) << 5) | ((c & 16) << 3) | ((c & 32) << 1) |
         ((c & 64) >> 1) |
         ((a & 1) << 4) | ((a & 2) << 2) | (a & 4) |
         ((a & 8) >> 2) | ((a & 16) >> 4);
}

struct BuiltinCode
{
  const char *label;
  uint32_t value;
};
// First SONY_MAIN_COUNT entries show in the TV list; the rest are under
// "Numbers >".
const BuiltinCode SONY[] = {
    {"Power", sonyCode(21)}, {"Vol+", sonyCode(18)}, {"Vol-", sonyCode(19)},
    {"Mute", sonyCode(20)},  {"Ch+", sonyCode(16)},  {"Ch-", sonyCode(17)},
    {"Input", sonyCode(37)}, {"Up", sonyCode(116)},  {"Down", sonyCode(117)},
    {"Left", sonyCode(52)},  {"Right", sonyCode(51)}, {"OK", sonyCode(101)},
    {"Home", sonyCode(96)},
    {"1", sonyCode(0)},      {"2", sonyCode(1)},     {"3", sonyCode(2)},
    {"4", sonyCode(3)},      {"5", sonyCode(4)},     {"6", sonyCode(5)},
    {"7", sonyCode(6)},      {"8", sonyCode(7)},     {"9", sonyCode(8)},
    {"0", sonyCode(9)},
};
constexpr size_t SONY_MAIN_COUNT = 13;
constexpr size_t SONY_COUNT = sizeof(SONY) / sizeof(SONY[0]);

enum class RLevel
{
  Devices,
  Buttons,
  Numbers
};
enum class RKind
{
  Device,
  Exit,
  Saved,
  Builtin,
  NumbersMenu,
  Learn,
  DeleteMode,
  Back
};
struct RItem
{
  RKind kind;
  int arg;
  String label;
};

RLevel rLevel = RLevel::Devices;
int rDev = 0;
int rSel = 0;
bool rDelete = false;
String rToast;
unsigned long rToastAt = 0;
RItem rItems[32];
int rCount = 0;

String irPath(int dev, int slot)
{
  return String("/ir/") + dev + "_" + slot + ".bin";
}

// File layout: char name[12], uint16 count, uint16 timings[count].
void irLoadIndex()
{
  if (!irFsReady)
  {
    irFsReady = LittleFS.begin(true);
    if (irFsReady)
      LittleFS.mkdir("/ir");
  }

  for (size_t d = 0; d < DEV_COUNT; ++d)
    for (size_t b = 0; b < MAX_BTN; ++b)
    {
      irButtons[d][b].used = false;
      if (!irFsReady)
        continue;
      File f = LittleFS.open(irPath(d, b), "r");
      if (!f)
        continue;
      char name[12] = {0};
      if (f.read(reinterpret_cast<uint8_t *>(name), 12) == 12)
      {
        irButtons[d][b].used = true;
        strlcpy(irButtons[d][b].name, name, sizeof(irButtons[d][b].name));
      }
      f.close();
    }
}

bool irSaveButton(int dev, int slot, const char *name,
                  const uint16_t *timings, size_t count)
{
  File f = LittleFS.open(irPath(dev, slot), "w");
  if (!f)
    return false;
  char hdr[12] = {0};
  strlcpy(hdr, name, sizeof(hdr));
  const uint16_t n = count;
  f.write(reinterpret_cast<const uint8_t *>(hdr), 12);
  f.write(reinterpret_cast<const uint8_t *>(&n), 2);
  f.write(reinterpret_cast<const uint8_t *>(timings), count * 2);
  f.close();
  return true;
}

bool irSendSaved(int dev, int slot)
{
  File f = LittleFS.open(irPath(dev, slot), "r");
  if (!f)
    return false;
  char name[12];
  uint16_t n = 0;
  f.read(reinterpret_cast<uint8_t *>(name), 12);
  f.read(reinterpret_cast<uint8_t *>(&n), 2);
  if (n == 0 || n > IR_MAX_TIMINGS)
  {
    f.close();
    return false;
  }
  uint16_t *t = static_cast<uint16_t *>(malloc(n * 2));
  if (!t)
  {
    f.close();
    return false;
  }
  f.read(reinterpret_cast<uint8_t *>(t), n * 2);
  f.close();
  const bool ok = irSend(t, n);
  free(t);
  return ok;
}

bool irSendBuiltin(const BuiltinCode &c)
{
  uint16_t t[48];
  const size_t n = irBuildSony(t, 48, c.value, 12);
  return irSend(t, n, 3, 20); // Sony TVs expect the frame sent three times
}

void remoteBuildItems()
{
  rCount = 0;
  auto add = [](RKind k, int arg, const String &label)
  {
    if (rCount < 32)
      rItems[rCount++] = {k, arg, label};
  };

  if (rLevel == RLevel::Devices)
  {
    for (size_t d = 0; d < DEV_COUNT; ++d)
      add(RKind::Device, d, DEV_NAMES[d]);
    add(RKind::Exit, 0, "< Exit");
  }
  else if (rLevel == RLevel::Buttons)
  {
    if (rDev == 0 && !rDelete)
    {
      for (size_t i = 0; i < SONY_MAIN_COUNT; ++i)
        add(RKind::Builtin, i, SONY[i].label);
      add(RKind::NumbersMenu, 0, "Numbers >");
    }
    for (size_t b = 0; b < MAX_BTN; ++b)
      if (irButtons[rDev][b].used)
        add(RKind::Saved, b,
            String(rDelete ? "x " : "") + irButtons[rDev][b].name);
    if (!rDelete)
      add(RKind::Learn, 0, "+ Learn button");
    add(RKind::DeleteMode, 0, rDelete ? "Done deleting" : "- Delete button");
    add(RKind::Back, 0, "< Back");
  }
  else
  {
    for (size_t i = SONY_MAIN_COUNT; i < SONY_COUNT; ++i)
      add(RKind::Builtin, i, SONY[i].label);
    add(RKind::Back, 0, "< Back");
  }

  if (rSel >= rCount)
    rSel = rCount - 1;
  if (rSel < 0)
    rSel = 0;
}

void remoteDraw()
{
  currentScreen = Screen::Remote;
  remoteBuildItems();

  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextSize(2);

  String title;
  if (millis() - rToastAt < 2500 && !rToast.isEmpty())
    title = rToast;
  else if (rLevel == RLevel::Devices)
    title = "IR remote";
  else if (rLevel == RLevel::Numbers)
    title = "Sony TV numbers";
  else
    title = String(DEV_NAMES[rDev]) + (rDelete ? " DELETE" : "");

  M5.Display.setCursor(0, 0);
  M5.Display.setTextColor(TFT_BLACK, TFT_CYAN);
  M5.Display.printf("%-19.19s", title.c_str());

  const int rows = 6;
  int first = rSel - rows / 2;
  if (first > rCount - rows)
    first = rCount - rows;
  if (first < 0)
    first = 0;

  for (int r = 0; r < rows && first + r < rCount; ++r)
  {
    const bool sel = first + r == rSel;
    M5.Display.setCursor(0, (r + 1) * 16);
    M5.Display.setTextColor(sel ? TFT_BLACK : TFT_WHITE,
                            sel ? TFT_WHITE : TFT_BLACK);
    M5.Display.printf("%-19.19s", rItems[first + r].label.c_str());
  }
  M5.Display.setCursor(0, 7 * 16);
  M5.Display.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  M5.Display.print("A:down B:up hold:go");
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
}

void remoteToast(const String &text)
{
  rToast = text;
  rToastAt = millis();
}

void openRemote()
{
  // The IR LED and IR receiver are powered from the EXT_5V rail, which
  // M5Unified leaves off by default.
  M5.Power.setExtOutput(true, m5::ext_none);
  delay(50);
  Serial.printf("EXT_5V output enabled: %d\n", M5.Power.getExtOutput());
  irLoadIndex();
  rLevel = RLevel::Devices;
  rSel = 0;
  rDelete = false;
  rToast = "";
  remoteDraw();
}

bool learnCancel()
{
  M5.update();
  return M5.BtnA.wasPressed() || M5.BtnB.wasPressed() || shakeDetected();
}

void remoteLearn()
{
  int slot = -1;
  for (size_t b = 0; b < MAX_BTN; ++b)
    if (!irButtons[rDev][b].used)
    {
      slot = b;
      break;
    }
  if (slot < 0)
  {
    remoteToast("Full: delete one");
    return;
  }

  // First default name not already used on this device.
  const char *const *names = rDev == 1 ? AC_BTN_NAMES : BTN_NAMES;
  const size_t nameCount = rDev == 1
                               ? sizeof(AC_BTN_NAMES) / sizeof(AC_BTN_NAMES[0])
                               : sizeof(BTN_NAMES) / sizeof(BTN_NAMES[0]);
  String name;
  for (size_t i = 0; i < nameCount; ++i)
  {
    bool taken = false;
    for (size_t b = 0; b < MAX_BTN; ++b)
      if (irButtons[rDev][b].used &&
          strcmp(irButtons[rDev][b].name, names[i]) == 0)
        taken = true;
    if (!taken)
    {
      name = names[i];
      break;
    }
  }
  if (name.isEmpty())
    name = String("Btn") + (slot + 1);

  showStatus(
      String("Learning ") + name +
      "\nPoint your remote\nat the stick and\npress ONE button.\n"
      "Tap A or B: cancel");

  uint16_t *t = static_cast<uint16_t *>(malloc(IR_MAX_TIMINGS * 2));
  if (!t)
  {
    remoteToast("Out of memory");
    return;
  }

  const size_t n = irLearn(t, IR_MAX_TIMINGS, 15000, learnCancel);

  if (n == 0)
    remoteToast("Nothing received");
  else if (!irSaveButton(rDev, slot, name.c_str(), t, n))
    remoteToast("Save failed");
  else
  {
    irLoadIndex();
    Serial.printf("Learned %s: %u timings\n", name.c_str(),
                  static_cast<unsigned>(n));
    for (size_t i = 0; i < n; ++i)
      Serial.printf("%u%s", t[i], i + 1 < n ? "," : "\n");
    remoteToast(String("Learned ") + name);
  }
  free(t);
}

void remoteSelect()
{
  remoteBuildItems();
  const RItem item = rItems[rSel];

  switch (item.kind)
  {
  case RKind::Device:
    rDev = item.arg;
    rLevel = RLevel::Buttons;
    rSel = 0;
    rDelete = false;
    break;
  case RKind::Exit:
    showHome();
    return;
  case RKind::Saved:
    if (rDelete)
    {
      LittleFS.remove(irPath(rDev, item.arg));
      irLoadIndex();
      remoteToast("Deleted");
    }
    else
      remoteToast(irSendSaved(rDev, item.arg) ? "Sent " + item.label
                                              : "Send failed");
    break;
  case RKind::Builtin:
    remoteToast(irSendBuiltin(SONY[item.arg]) ? "Sent " + item.label
                                              : "Send failed");
    break;
  case RKind::NumbersMenu:
    rLevel = RLevel::Numbers;
    rSel = 0;
    break;
  case RKind::Learn:
    remoteLearn();
    break;
  case RKind::DeleteMode:
    rDelete = !rDelete;
    rSel = 0;
    break;
  case RKind::Back:
    rLevel = rLevel == RLevel::Numbers ? RLevel::Buttons : RLevel::Devices;
    rSel = 0;
    rDelete = false;
    break;
  }
  remoteDraw();
}

void remoteNext()
{
  remoteBuildItems();
  rSel = (rSel + 1) % rCount;
  remoteDraw();
}

void remoteBack()
{
  if (rLevel == RLevel::Devices)
  {
    showHome();
    return;
  }
  rLevel = rLevel == RLevel::Numbers ? RLevel::Buttons : RLevel::Devices;
  rSel = 0;
  rDelete = false;
  remoteDraw();
}

// Button B (optional extra control): tap = previous / shortcut.
//   Home -> IR remote, answer -> previous page (then Home),
//   Battery -> Home, remote menu -> previous item.
// Hold 1 s = Home, hold 3 s = sleep.
void bShortB()
{
  switch (currentScreen)
  {
  case Screen::Home:
    openRemote();
    break;
  case Screen::Battery:
    showHome();
    break;
  case Screen::Text:
    if (pageDepth > 0)
    {
      pageStart = pageStack[--pageDepth];
      showPage();
    }
    else
    {
      showHome();
    }
    break;
  case Screen::Remote:
    remoteBuildItems();
    rSel = (rSel + rCount - 1) % rCount;
    remoteDraw();
    break;
  case Screen::Status:
    break;
  }
}

// ---------- Main loop ----------

void loop()
{
  M5.update();

  if (M5.BtnA.isPressed() || M5.BtnB.isPressed())
    lastActivity = millis();

  // A is the only control needed:
  //   hold          = record (shake while recording cancels)
  //   tap           = next: Home -> Battery -> Home, answer pages -> Home
  //   double tap    = switch chat model
  //   shake (answer screen) = ask the last question again
  if (waitForARelease)
  {
    if (!M5.BtnA.isPressed())
    {
      waitForARelease = false;
    }
  }
  else
  {
    // Status screens (busy) record immediately; elsewhere a quick tap is
    // a navigation tap and holding for A_HOLD_MS starts recording.
    const bool tapMode = currentScreen != Screen::Status;

    if (currentScreen == Screen::Remote)
    {
      // Menu: tap = next, hold = select, shake = back (no double-tap delay).
      if (M5.BtnA.isPressed() && M5.BtnA.pressedFor(A_HOLD_MS))
      {
        remoteSelect();
        resetButtonState();
        return;
      }
      if (M5.BtnA.wasReleased() && !M5.BtnA.wasReleasefor(A_HOLD_MS))
        remoteNext();
      if (shakeDetected())
      {
        remoteBack();
        lastActivity = millis();
      }
    }
    else if (!tapMode)
    {
      if (M5.BtnA.wasPressed())
      {
        recordQuestion();
        resetButtonState();
        return;
      }
    }
    else
    {
      if (M5.BtnA.isPressed() && M5.BtnA.pressedFor(A_HOLD_MS))
      {
        recordQuestion();
        resetButtonState();
        return;
      }

      if (M5.BtnA.wasReleased() && !M5.BtnA.wasReleasefor(A_HOLD_MS))
      {
        ++tapCount;
        lastTapAt = millis();
      }

      if (tapCount > 0 && !M5.BtnA.isPressed() &&
          millis() - lastTapAt >= TAP_WINDOW_MS)
      {
        if (tapCount == 1)
        {
          bShortAction(true);
        }
        else if (tapCount >= 3)
        {
          openRemote();
        }
        else
        {
          modelIndex = (modelIndex + 1) % MODEL_COUNT;
          prefs.putUChar("model", static_cast<uint8_t>(modelIndex));
          showHome();
        }
        tapCount = 0;
        lastActivity = millis();
      }
    }
  }

  // Shake on the answer screen: ask the last question again.
  if (currentScreen == Screen::Text && !lastQuestion.isEmpty() &&
      shakeDetected())
  {
    askQuestion(lastQuestion);
    resetButtonState();
    return;
  }

  // B (optional): tap = previous/shortcut (see bShortB), hold 1 s = home,
  // hold 3 s = sleep.
  if (waitForBRelease)
  {
    if (!M5.BtnB.isPressed())
    {
      waitForBRelease = false;
    }
  }
  else
  {
    if (
        M5.BtnB.isPressed() &&
        M5.BtnB.pressedFor(1000) &&
        !bHoldHandled)
    {
      bHoldHandled = true;
      showHome();
    }

    if (M5.BtnB.isPressed() && M5.BtnB.pressedFor(SLEEP_HOLD_MS))
      sleepPending = true;

    if (M5.BtnB.wasReleased())
    {
      if (sleepPending && !M5.BtnA.isPressed())
      {
        enterSleep();
        return;
      }
      sleepPending = false;
      if (!bHoldHandled)
      {
        bShortB();
        lastActivity = millis();
      }

      bHoldHandled = false;
    }
  }

  // Live home-screen items (battery, sleep countdown, low-battery warning).
  if (currentScreen == Screen::Home && millis() - lastHomeDraw >= 1000)
    drawHomeDynamic();

  // Warn shortly before idle sleep on the other screens.
  if (
      (currentScreen == Screen::Text || currentScreen == Screen::Battery) &&
      millis() - lastHomeDraw >= 1000)
  {
    lastHomeDraw = millis();
    drawSleepWarning();
  }

  // Refresh battery information only on its own page.
  if (
      currentScreen == Screen::Battery &&
      millis() - lastBatteryRefresh >= 2000)
  {
    showBatteryPage();
  }

  // Typed questions remain available over USB.
  while (Serial.available())
  {
    lastActivity = millis();
    const char ch = Serial.read();

    if (ch == '\r')
      continue;

    if (ch == '\n')
    {
      serialQuestion.trim();

      if (!serialQuestion.isEmpty())
      {
        askQuestion(serialQuestion);
        serialQuestion = "";
        resetButtonState();
        return;
      }

      serialQuestion = "";
    }
    else if (serialQuestion.length() < 2000)
    {
      serialQuestion += ch;
    }
  }

  if (!M5.BtnA.isPressed() && !M5.BtnB.isPressed() &&
      serialQuestion.isEmpty() && millis() - lastActivity >= IDLE_SLEEP_MS)
  {
    enterSleep();
    return;
  }

  delay(10);
}
# Pocket AI

A voice-driven AI assistant for the M5Stack StickS3. Hold a button, ask a
question out loud, and get a spoken question transcribed and answered by an
LLM, shown on the built-in screen.

## How it works

1. Hold **Button A** and speak; release to stop recording (max 30 seconds).
   Shake the device while recording to cancel.
2. The recording is uploaded to [OpenRouter](https://openrouter.ai) for
   transcription (`fish-audio/transcribe-2-pro:free`, falling back to
   `openai/whisper-large-v3-turbo`). OpenCode Go has no transcription
   endpoint.
3. The question is sent to the selected chat model and the reply is shown on
   screen. The last three exchanges are sent too, so follow-up questions work;
   the conversation is forgotten after 5 minutes of silence or a reboot.
4. You can also type a question into the Serial Monitor instead of speaking.

Chat uses your OpenCode Go key; speech-to-text uses an OpenRouter key.
There is no spoken (text-to-speech) reply, because OpenCode Go has no audio
output.

### Controls (Button A only)

| Gesture | Action |
| --- | --- |
| Hold A | Record a question |
| Tap A | Home -> Battery -> Home; on an answer, next page, then Home |
| Double-tap A | Switch chat model (saved across sleep) |
| Shake on an answer | Ask the last question again (retry) |
| Shake while recording | Cancel the recording |

Chat models: Haiku 5.5, GPT-6 Luna, Grok 4.7, DeepSeek Flash, GLM Flash. If
the chosen model is rate-limited or unavailable, the next one is tried.

### Screens

- **Home** - controls, selected model, Wi-Fi status, battery level (red when
  20% or lower and not charging, with a LOW BATTERY warning) and a countdown
  to idle sleep.
- **Answer** - shown after a question is answered. Within 15 seconds of idle
  sleep a "Sleep in Ns" bar appears at the bottom.
- **Battery** - battery level and charging status, refreshed every 2 seconds.

The device deep-sleeps after 2 idle minutes; press A to wake it.

## Hardware

- M5Stack StickS3 (ESP32-S3, built-in mic and display)

## Setup

1. Install PlatformIO, either as the [PlatformIO IDE extension for
   VSCode](https://platformio.org/install/ide?install=vscode) or the
   [PlatformIO Core CLI](https://platformio.org/install/cli).
2. Copy `include/secrets.h.example` to `include/secrets.h` and fill in your
   Wi-Fi credentials and OpenCode Go API key.
   This file is gitignored and should never be committed.
3. Build and upload (PlatformIO auto-detects the device's serial port on
   both Windows and macOS):
   - CLI:
     ```
     pio run --target upload
     ```
   - VSCode: open this folder with the PlatformIO extension installed, then
     run the **PlatformIO: Upload** command (or click the arrow icon in the
     PlatformIO toolbar at the bottom of the window).
4. Open the serial monitor:
   - CLI:
     ```
     pio device monitor
     ```
   - VSCode: run **PlatformIO: Serial Monitor**, or click the plug icon in
     the PlatformIO toolbar.

## Notes

- TLS certificate verification is disabled (`setInsecure()`) for
  prototyping. Replace with `setCACert()` and proper clock sync before
  relying on this for anything sensitive.
- Audio is buffered in PSRAM as 16-bit mono PCM at 16 kHz.


## Sleep mode

- After two minutes without button or serial input, the stick enters deep sleep.
- Hold **B for three seconds**, then release, to sleep manually. The existing
  one-second hold still returns home.
- Press **A** to wake. This resets the chip: the stick reruns startup, so wake
  takes a few seconds and always lands on the home screen (no answer or page
  is retained across sleep).
- The display, Wi-Fi, microphone and speaker are stopped before sleeping, and
  power draw during sleep is far lower than a suspend/resume ("light") sleep
  would give, at the cost of losing in-memory state on wake.
- Recording and network requests finish before the idle timer starts again.
  An unfinished Serial Monitor question prevents automatic sleep.
- USB serial is unavailable during sleep; use A to wake and reconnect the
  monitor if needed.
- Change `IDLE_SLEEP_MS` in `src/main.cpp` to adjust the idle timeout.

Hardware validation after uploading: check manual sleep, idle sleep, and A
wake (confirm it boots to home without an accidental recording starting).
Repeat on battery and USB power.


## Chat model

Chat uses the model selected by double-tapping A (default `claude-haiku-5-5`)
through an OpenCode Go subscription; the request sends the required
`x-opencode-session` header. On a rate limit or error, the next model in the
list in `src/main.cpp` (`MODELS`) is tried once. The model that answered is
logged in Serial Monitor for every successful response, including empty ones.

A newer release does not guarantee a newer knowledge cutoff. The stick has
no web-search integration, so current events and other live facts may still
be outdated.

## Speech-to-text model

Pinned to `fish-audio/transcribe-2-pro:free` via OpenRouter, with a fallback
to `openai/whisper-large-v3-turbo` (the cheapest paid model) if the primary is
rate-limited or unavailable. Quiet recordings are boosted before upload. There
is no offline fallback. The model used is logged in Serial Monitor.

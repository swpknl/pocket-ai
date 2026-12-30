# Pocket AI

A voice-driven AI assistant for the M5Stack StickS3. Hold a button, ask a
question out loud, and the spoken question is transcribed and answered by an
LLM, shown on the built-in screen. It also works as a small infrared remote.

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
| Triple-tap A | Open the IR remote menu |

Button B is optional: tap = previous (previous answer page, previous remote
menu item), on Home it opens the IR remote, on Battery it returns Home;
hold 1 s = Home; hold 3 s = sleep.

Chat models: Haiku 5.5, GPT-6 Luna, Grok 4.7, DeepSeek Flash, GLM Flash. If
the chosen model is rate-limited or unavailable, the next one is tried.

### Screens

- **Home** - controls, selected model, Wi-Fi status, battery level (red when
  20% or lower and not charging, with a LOW BATTERY warning) and a countdown
  to idle sleep.
- **Answer** - shown after a question is answered. Within 15 seconds of idle
  sleep a "Sleep in Ns" bar appears at the bottom.
- **Battery** - battery level, charging status, battery voltage and the
  voltage seen on the USB input (useful for diagnosing charging problems),
  refreshed every 2 seconds.

## IR remote

Triple-tap A on Home (or tap B) opens the remote menu: tap A = next item,
hold A = select, shake (or hold B) = back; tap B = previous item.

- **Sony TV** - built-in SIRC codes: Power, Vol+/-, Mute, Ch+/-, Input,
  arrows, OK, Home and 0-9. Verified working on a real Sony TV.
- **AC (learn)**, **Audio/Projector**, **Other** - learning only: pick
  `+ Learn button`, then press the button on your real remote from about
  15 cm away. Signals are stored in flash (LittleFS) and survive sleep.
- The IR LED (GPIO46) and receiver (GPIO42) run from the board's EXT_5V rail,
  which the remote menu switches on; the receiver pin needs the internal
  pull-up (enabled during learning).

**Known limitation:** learning from a Blue Star window AC remote (model
K214LXM020K2806041, AC 3W12LA/2020) captured a signal, but replaying it
(raw, or tidied) did not make the AC react. The Coolix protocol and the
IRremoteESP8266 "Bluestar Heavy" sample frame were also tried without
success. Remotes with simple protocols (such as Sony) learn fine. A proper
38 kHz receiver on the Grove port might capture the AC remote better.

While USB power is connected, sleep keeps the ESP32 awake with the screen off
(the power chip charged reliably only while awake); on battery it deep-sleeps.

## Hardware

- M5Stack StickS3 (ESP32-S3) using its built-in microphone, display, motion
  sensor (shake gestures), battery and infrared LED/receiver.

## Setup

1. Install PlatformIO, either as the [PlatformIO IDE extension for
   VSCode](https://platformio.org/install/ide?install=vscode) or the
   [PlatformIO Core CLI](https://platformio.org/install/cli).
2. Copy `include/secrets.h.example` to `include/secrets.h` and fill in your
   Wi-Fi credentials, your OpenCode Go API key (chat) and your OpenRouter
   API key (speech-to-text).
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


## Sleep and charging

- After two minutes without button or serial input the stick sleeps. A
  countdown shows on the home screen, and a "Sleep in Ns" bar appears on the
  other screens for the last 15 seconds.
- Hold **B for three seconds**, then release, to sleep manually (the
  one-second hold still returns home).
- **On battery** it enters deep sleep. Press **A** to wake: this resets the
  chip, so wake takes a few seconds and always lands on the home screen (no
  answer or page is retained). The display, Wi-Fi, microphone and speaker are
  stopped first, and draw is far lower than a "light" sleep.
- **While USB power is connected** it does not deep-sleep: the screen turns
  off and the ESP32 stays awake, because the power chip only charged reliably
  while awake. Press A or B to wake instantly; if the cable is unplugged it
  switches to deep sleep.
- Battery charging is enabled explicitly at startup. The home screen shows
  the level in red below 20% when not charging.
- Recording and network requests finish before the idle timer starts again.
  An unfinished Serial Monitor question prevents automatic sleep. USB serial
  is unavailable during deep sleep.
- Change `IDLE_SLEEP_MS` in `src/main.cpp` to adjust the idle timeout.

Hardware validation after uploading: check manual sleep, idle sleep and wake
on both battery and USB power, and confirm it does not start an accidental
recording on wake.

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

# Pocket AI

A voice-driven AI assistant for the M5Stack StickS3. Hold a button, ask a
question out loud, and get a spoken question transcribed and answered by an
LLM, shown on the built-in screen.

## How it works

1. Hold **Button A** and speak; release to stop recording (max 30 seconds).
2. The recording is uploaded to [OpenRouter](https://openrouter.ai) for
   transcription by a speech-to-text model (`fish-audio/transcribe-2-pro:free`).
3. The transcribed text is sent to a chat model (`nvidia/nemotron-3.5-super-vl:free`) and the
   reply is shown on screen.
4. You can also type a question into the Serial Monitor instead of speaking;
   the reply is shown the same way.

### Screens

- **Home** - instructions and Wi-Fi status. Shown at boot and when you
  tap **Button A** from the battery screen or past the last answer page.
- **Answer** - shown after a question is answered. Tap **Button A** to page
  through long replies; after the last page it returns home.
- **Battery** - tap **Button A** from the home screen to view battery level
  and charging status; it auto-refreshes every 2 seconds while shown. Tap
  again to return home.

**Button A is the only control needed:** tap (under 0.35 s) to move between
screens, hold to record. Button B still works as before but is optional. The
device deep-sleeps after being idle.

## Hardware

- M5Stack StickS3 (ESP32-S3, built-in mic and display)

## Setup

1. Install PlatformIO, either as the [PlatformIO IDE extension for
   VSCode](https://platformio.org/install/ide?install=vscode) or the
   [PlatformIO Core CLI](https://platformio.org/install/cli).
2. Copy `include/secrets.h.example` to `include/secrets.h` and fill in your
   Wi-Fi credentials and [OpenRouter API key](https://openrouter.ai/keys).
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

If `OPENCODE_API_KEY` is set in `secrets.h`, chat first uses `grok-4.7` via
an OpenCode Go subscription (the request sends the required
`x-opencode-session` header). On a rate limit or error it falls back to
`nvidia/nemotron-3.5-super-vl:free` on OpenRouter, then
`meta/muse-ember-1.1:free`. With no OpenCode key, only the OpenRouter models
are used. Models are pinned, avoiding random selection of specialized models such as
safety classifiers. Free availability and rate limits can change. The model
returned by OpenRouter is logged in Serial Monitor for every successful
chat response, including empty answers.

A newer release does not guarantee a newer knowledge cutoff. The stick has
no web-search integration, so current events and other live facts may still
be outdated. Changing the model does not add internet access.

## Speech-to-text model

Pinned to `fish-audio/transcribe-2-pro:free` via OpenRouter for transcribing
recorded audio before it is sent to the chat model, with a fallback to
`openai/whisper-large-v3-turbo` (the cheapest paid transcription model) if
the primary is rate-limited or unavailable. Accuracy depends on the model used and on microphone input
quality; there is no local/offline fallback if OpenRouter is unreachable.
The model used is logged in Serial Monitor for every successful
transcription.

#pragma once

#include <Arduino.h>

// Infrared send/receive for the M5Stack StickS3 (TX = GPIO46, RX = GPIO42).
// Signals are stored as alternating mark/space durations in microseconds,
// starting with a mark, so any protocol (including AC remotes) can be learned
// and replayed.

constexpr size_t IR_MAX_TIMINGS = 600;

// Sends a signal on a 38 kHz carrier, `repeats` times with `gapMs` between.
bool irSend(const uint16_t *timings, size_t count, uint8_t repeats = 1,
            uint16_t gapMs = 40);

// Waits up to timeoutMs for one IR button press. Returns the number of
// timings stored in `out` (0 on timeout or cancel). `cancel` is polled about
// every 100 ms.
size_t irLearn(uint16_t *out, size_t capacity, uint32_t timeoutMs,
               bool (*cancel)());

// NEC-style frame, value sent MSB first (the form used by published codes
// such as LG 0x20DF10EF and Samsung 0xE0E040BF).
size_t irBuildNec(uint16_t *out, size_t capacity, uint32_t value,
                  uint16_t headerMark, uint16_t headerSpace);

// Sony SIRC frame (12/15/20 bits), value sent MSB first.
size_t irBuildSony(uint16_t *out, size_t capacity, uint32_t value,
                   uint8_t bits);

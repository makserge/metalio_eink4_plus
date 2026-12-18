#pragma once

#include <HalHaptics.h>
#include <Logging.h>

#include <atomic>

#include "CrossPointSettings.h"

// Call only after the application accepts an interactive touch action.
// Sampling a contact or classifying a gesture must remain silent.
namespace haptic_feedback {
// inkbrowser fork: instant touch-down buzz from the touch task (see InputManager::setTouchDownHook). While
// `keyboardTouchBuzz` is set (the keyboard screen is open) every finger-down gives one short pulse at once, even
// when the app thread is still busy repainting the previous key. The late per-key buzzes are skipped then.
inline std::atomic<bool> keyboardTouchBuzz{false};
inline std::atomic<bool> touchDownHookRegistered{false};
inline void touchDownHook() {
#if FREEINK_CAP_HAPTIC && !CROSSPOINT_EMULATED
  static std::atomic<uint32_t> calls{0};
  const uint32_t n = calls.fetch_add(1) + 1;
  if (!keyboardTouchBuzz.load()) {
    if (n <= 5) LOG_INF("HAP", "touchdown hook #%u (keyboard off)", (unsigned)n);
    return;
  }
  auto& motor = HapticManager::getInstance();
  motor.setEnabled(true);
  bool began = motor.begin();
  bool pulsed = false;
  if (began) {
    motor.setIntensity(224);
    pulsed = motor.pulse(150);  // a quick next tap restarts a fresh pulse that is still felt as a new one
  }
  LOG_INF("HAP", "touchdown hook #%u begun=%d pulsed=%d", (unsigned)n, (int)began, (int)pulsed);
#endif
}
// inkbrowser fork: keyboard keys always give a short pulse on touch-down, even when the
// Vibration setting is Off, so every key press is felt at once (not after the slow e-ink repaint).
inline void keyTap() {
  if (touchDownHookRegistered.load() && keyboardTouchBuzz.load()) return;  // already buzzed at touch-down
#if FREEINK_CAP_HAPTIC && !CROSSPOINT_EMULATED
  auto& motor = HapticManager::getInstance();
  motor.setEnabled(true);
  const bool began = motor.begin();
  bool pulsed = false;
  if (began) {
    motor.setIntensity(224);
    pulsed = motor.pulse(200);  // 70 ms was not felt on the Plus; 200 ms (and longer) was, in device tests
  }
  LOG_INF("HAP", "keyTap present=%d begun=%d pulsed=%d", (int)motor.present(), (int)began, (int)pulsed);
#else
  HalHaptics::feedback(true, true, SETTINGS.hapticIntensity);
#endif
}

inline void touchAction(bool longPress = false) {
  const bool enabled = SETTINGS.vibration != CrossPointSettings::VIBRATION_OFF;
  if (longPress) {
    HalHaptics::longPress(enabled, SETTINGS.hapticIntensity);
  } else {
    HalHaptics::feedback(enabled, true, SETTINGS.hapticIntensity);
  }
}
}  // namespace haptic_feedback

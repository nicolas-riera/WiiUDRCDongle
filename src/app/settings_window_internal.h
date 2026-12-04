#pragma once
// Shared by the settings window's files.
#include "app/settings_window.h"

namespace app::sw {

constexpr float kBaseW = 820;        // layout width the window is designed for
constexpr float kMinScale = 0.8f;    // narrower windows scale down to this
constexpr float kHeadH = 64;         // header bar
constexpr float kTabsH = 46;         // category tabs under it
constexpr float kTopH = kHeadH + kTabsH;
constexpr float kMargin = 20, kGap = 16;
constexpr float kTwoColumns = 1440;  // layout width from which the cards go in two columns (each as wide as the base layout less 15 %)
constexpr float kMinW = 640;         // narrowest layout

enum Id {
  kPair = 1, kCancelPair, kEditCombo, kCancelCombo, kResetCombo, kInstall, kUninstall, kAutostart, kSounds, kToggle,
  kPreview, kDiag, kUsbIp, kWake, kWakeOnStart, kPadOff, kCloseAllSpace, kVddInstall, kVddUninstall,
  kTab0 = 100,  // + section
  kCloseSpaceBase = 1000,  // + pad app id
  kForceSpaceBase = 100000,  // + pad app id (it asks a question: ended unanswered)
};

inline const wchar_t* kSections[] = {L"GamePad", L"Second espace", L"Système"};

}  // namespace app::sw

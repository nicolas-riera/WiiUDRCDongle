// Pad sound: menu sounds, chimes, the PC sound route.
#include "app/controller_internal.h"

namespace app {

// Duplication audio (user spec): the PC sound goes to the GamePad and the PC
// device is muted; with the pad's volume at its minimum, the PC keeps its
// sound. Follows the slider live.
void Controller::ApplyPcAudioRoute() {
  if (!pcAudio_ || !duplicating_ || dupExtend_) return;
  bool padSilent = (padVolume_ >= 0 && padVolume_ <= kPadVolumeMuted) || padAsleep_;
  pcAudio_->MutePc(!padSilent);
}

void Controller::StopDuplicate() {
  duplicating_ = false;
  if (pcAudio_) pcAudio_->Stop();
  touch_.Touch(false, {});
  if (screenCap_) screenCap_->Stop();
}

// A soft bell in the spirit of the Wii U menu sounds: sine partials with a
// fast attack and exponential decay, a light echo. Low: two notes going
// down; critical: three, lower.
void Controller::PlayChime(bool critical) {
  const double kRate = 48000;
  const std::vector<std::pair<double, double>> notes =  // (Hz, start s)
      critical ? std::vector<std::pair<double, double>>{{1046.5, 0}, {880.0, 0.15}, {698.5, 0.30}}
               : std::vector<std::pair<double, double>>{{1318.5, 0}, {1046.5, 0.16}};
  const double len = notes.back().second + 0.9;
  std::vector<float> mono((size_t)(len * kRate), 0.f);
  for (auto [f, start] : notes) {
    size_t s0 = (size_t)(start * kRate);
    for (size_t i = 0; s0 + i < mono.size(); ++i) {
      double t = i / kRate;
      double env = (1 - std::exp(-t * 900)) * std::exp(-t * 6.5);
      double v = std::sin(2 * 3.14159265 * f * t) + 0.32 * std::sin(2 * 3.14159265 * 2 * f * t) * std::exp(-t * 9) +
                 0.12 * std::sin(2 * 3.14159265 * 3.01 * f * t) * std::exp(-t * 14);
      mono[s0 + i] += (float)(v * env * 0.22);
    }
  }
  const size_t echo = (size_t)(0.11 * kRate);  // soft echo
  for (size_t i = echo; i < mono.size(); ++i) mono[i] += mono[i - echo] * 0.25f;
  std::vector<int16_t> st(mono.size() * 2);
  for (size_t i = 0; i < mono.size(); ++i) {
    int v = (int)std::clamp(mono[i] * 32767.f, -32767.f, 32767.f);
    st[2 * i] = st[2 * i + 1] = (int16_t)v;
  }
  std::lock_guard l(chimeMutex_);
  chime_ = std::move(st);
  chimePos_ = 0;
}

void Controller::LoadSounds() {
  if (player_ || soundsPath_.empty()) return;
  auto a = std::make_unique<snd::Archive>();
  if (!a->Load(soundsPath_)) {
    Log("Wii U sounds: could not load the sound archive");
    return;
  }
  for (const auto& f : homeSoundPaths_) a->AddDsp(f.stem().string(), f);  // SE_HBM_*, SE_SKB_*
  auto p = std::make_unique<snd::Player>(*a);
  std::lock_guard sl(soundMutex_);
  sounds_ = std::move(a);
  player_ = std::move(p);
  Log("Wii U sounds loaded");
}

void Controller::UnloadSounds() {
  std::unique_ptr<snd::Player> p;
  std::unique_ptr<snd::Archive> a;
  {
    std::lock_guard sl(soundMutex_);
    p = std::move(player_);
    a = std::move(sounds_);
  }
  p.reset();  // (joins its thread, before the archive it reads goes)
  a.reset();
}

bool Controller::MixChime(int16_t* o, size_t n, bool silentSoFar) {
  std::lock_guard l(chimeMutex_);
  if (chimePos_ >= chime_.size()) return false;
  if (silentSoFar) memset(o, 0, n * 4);
  for (size_t i = 0; i < n * 2 && chimePos_ < chime_.size(); ++i, ++chimePos_)
    o[i] = (int16_t)std::clamp((int)o[i] + chime_[chimePos_], -32768, 32767);
  return true;
}

void Controller::SetSounds(bool on) {
  settings_.sounds = on;
  settings_.Save();
}

void Controller::PlaySfx(pad::Sfx s) {
  if (s == pad::Sfx::WaitingEnd) {  // (whatever the settings now: it may be playing)
    if (player_) player_->Stop("SE_CMN_WAITING");
    return;
  }
  if (!settings_.sounds || !player_) return;
  if (!emuPad_ && (!dongle_ || !dongle_->session().active())) return;
  if (padAsleep_) return;
  if (s == pad::Sfx::Waiting) {
    // (its notes are spaced by their wave now: rendered offline, peak 1407,
    // a ninth of a click's, settling lower after four ticks; silent 120 ms
    // after the stop; tools/sndtest "~SE_CMN_WAITING")
    player_->Loop("SE_CMN_WAITING");
    Log("sfx: SE_CMN_WAITING (loop)");
    return;
  }
  if (s == pad::Sfx::BatteryLow || s == pad::Sfx::BatteryCritical) {
    // Melodies of our own on the Wii U "attention" instrument.
    player_->Play(s == pad::Sfx::BatteryCritical ? "@BATTERY_CRITICAL" : "@BATTERY_LOW");
    Log("sfx: battery alert");
    return;
  }
  const char* name = nullptr;
  switch (s) {
    case pad::Sfx::Cursor: name = "SE_CMN_SELECT_CURSOR"; break;
    case pad::Sfx::Touch: name = "SE_CMN_SELECT_TOUCH"; break;
    case pad::Sfx::TouchCancel: name = "SE_CMN_UNSELECT"; break;
    case pad::Sfx::Decide: name = "SE_CMN_DECIDE"; break;
    case pad::Sfx::DecideApp: name = "SE_MEN_DECIDE_APP"; break;
    case pad::Sfx::Cancel: name = "SE_CMN_CANCEL"; break;
    case pad::Sfx::Error: name = "SE_CMN_ERROR"; break;
    case pad::Sfx::ToggleOn: name = "SE_CMN_CHECK_BTN"; break;
    case pad::Sfx::ToggleOff: name = "SE_CMN_CHECKOFF_BTN"; break;
    case pad::Sfx::Slider: name = "SE_MEN_RADIO_BTN"; break;
    case pad::Sfx::Popup: name = "SE_MEN_APPEAR_WINDOW"; break;
    case pad::Sfx::HomeOpen: name = "SE_HBM_APPER"; break;
    case pad::Sfx::HomeClose: name = "SE_HBM_DISAPPEAR"; break;
    case pad::Sfx::Quit: name = "SE_CMN_FINISH"; break;
    case pad::Sfx::FolderOpen: name = "SE_FOLDER_OPEN"; break;
    case pad::Sfx::FolderClose: name = "SE_FOLDER_CLOSE"; break;
    case pad::Sfx::PageScroll: name = "SE_MEN_SCROLL_ICON"; break;
    // The software keyboard's own (swkbd.pack).
    case pad::Sfx::KbOpen: name = "SE_SKB_APPEAR_KEYBOARD"; break;
    case pad::Sfx::KbClose: name = "SE_SKB_BTN_MODE_CLOSE"; break;
    case pad::Sfx::KbKey: name = "SE_SKB_KEY_GLYPH_DOWN"; break;
    case pad::Sfx::KbDelete: name = "SE_SKB_KEY_DELETE_UP"; break;
    case pad::Sfx::KbEnter: name = "SE_SKB_KEY_ENTER_UP"; break;
    case pad::Sfx::KbShiftOn: name = "SE_SKB_KEY_CAPS_ON_UP"; break;
    case pad::Sfx::KbShiftOff: name = "SE_SKB_KEY_CAPS_OFF_UP"; break;
    case pad::Sfx::KbCursor: name = "SE_SKB_SELECT_CURSOR"; break;
    case pad::Sfx::KbChange: name = "SE_SKB_KEY_CHANGE_UP"; break;
    default: break;
  }
  // Activated by touch: the "_OFF" variant (no select click: the touch sound
  // already played when the finger came down).
  std::string full = name ? name : "";
  if (name && shell_ && shell_->touchActivation) {
    static const char* kWithOff[] = {"SE_CMN_DECIDE",  "SE_MEN_DECIDE_APP",   "SE_CMN_CANCEL",   "SE_CMN_CHECK_BTN",
                                     "SE_CMN_CHECKOFF_BTN", "SE_MEN_RADIO_BTN", "SE_CMN_FINISH", "SE_HBM_DISAPPEAR",
                                     "SE_FOLDER_OPEN", "SE_FOLDER_CLOSE"};
    for (const char* n : kWithOff)
      if (full == n) full += "_OFF";
  }
  if (name) player_->Play(full);
  if (name) Log(std::format("sfx: {}", full));  // diagnostics (touch investigation)
}

}  // namespace app

// Pad buttons and touch.
#include "pad/shell_internal.h"

namespace pad {

void Shell::OnButtons(uint32_t pressed, uint32_t held) {
  (void)held;
  if (capture_ || !pressed) return;
  lastActivity_ = NowMs();
  activityWhy_ = "buttons";
  if (WakeScreen()) return;
  bool overlay = powerMenu_ || confirm_;
  if (!overlay && KbButtons(pressed)) return;  // (the on-screen keyboard has them while open)
  if (mode_ == Mode::Controller && !overlay) return;  // everything goes to the virtual controller
  if (ScreenHasInput()) return;  // duplication / an app: the buttons are theirs
  if (touchMode_) {
    // First button press after touching: just bring the cursor back.
    touchMode_ = false;
    if (!(pressed & (drc::BTN_A | drc::BTN_B))) {
      host_.sound(Sfx::Cursor);
      Render();
      return;
    }
    Render();
  }
  if (mode_ == Mode::Space && !overlay && !spaceWaiting_) {  // L / R: previous / next page
    if (pressed & drc::BTN_L) SpaceSetPage(spacePage_ - 1);
    if (pressed & drc::BTN_R) SpaceSetPage(spacePage_ + 1);
  }
  if (pressed & drc::BTN_LEFT) MoveFocus(-1, 0);
  if (pressed & drc::BTN_RIGHT) MoveFocus(1, 0);
  if (pressed & drc::BTN_UP) MoveFocus(0, -1);
  if (pressed & drc::BTN_DOWN) MoveFocus(0, 1);
  if (pressed & drc::BTN_A) {
    // Once: what it starts may move the focus onto another item of the list
    // (a launch puts it on Cancel), which must not go off with the same press.
    const int f = focus_;
    for (auto& it : Items())
      if (it.id == f) {
        Activate(f);
        break;
      }
  }
  if (pressed & drc::BTN_B) Back();
}

void Shell::OnTouch(bool down, float x, float y) {
  if (capture_) return;
  lastActivity_ = NowMs();
  activityWhy_ = "touch";
  if (down && !touchDown_ && WakeScreen()) {
    touchDown_ = true;
    touchIgnored_ = true;  // this contact only wakes the screen
    return;
  }
  if (mode_ == Mode::Controller && !powerMenu_ && !confirm_) return;
  if (!powerMenu_ && !confirm_ && KbTouch(down, x * kW, y * kH)) return;  // (the keyboard, or the screen around it)
  if (ScreenHasInput()) {  // duplication: the finger drives the PC screen
    touchDown_ = down;
    if (host_.touchScreen) host_.touchScreen(down, x, y);
    return;
  }
  float px = x * kW, py = y * kH;
  if (down && !touchDown_ && powerMenu_ && !confirm_ && !In(PowerCard(), px, py)) {
    touchDown_ = true;  // touch outside the menu closes it
    Back();
    return;
  }
  int hit = -1;
  for (auto& it : Items())
    if (In(it.r, px, py)) hit = it.id;
  if (down && !touchDown_ && !graph_ && !stickTest_ && !confirm_ && In(batteryHit_, px, py) && status_.batteryMinutes >= 0 &&
      !status_.charging && !status_.batteryFull) {
    // Battery: time left <-> percentage (3 s), touch only.
    touchDown_ = true;
    pressed_ = -1;
    showPctUntil_ = NowMs() < showPctUntil_ ? 0 : NowMs() + 3000;
    host_.sound(Sfx::Touch);
    Render();
    return;
  }
  // A new contact right after a release is the panel bouncing (pressure
  // dropping and coming back during one tap): ignore it entirely, so a tap
  // never plays the touch sound twice nor activates twice.
  if (down && !touchDown_ && NowMs() - touchUpAt_ < 50) {  // bounces are 10-30 ms; 150 swallowed fast taps
    touchDown_ = touchIgnored_ = true;
    return;
  }
  if (touchIgnored_) {
    if (!down) touchDown_ = touchIgnored_ = false, touchUpAt_ = NowMs();
    return;
  }
  if (!down && touchDown_) touchUpAt_ = NowMs();
  // Battery graph, zoomed: dragging the plot slides the window (fling on release).
  if (graph_ && !confirm_) {
    const float span = std::max(60.f, graphSpan_), plotW = kGraphPlot.right - kGraphPlot.left;
    if (down && !touchDown_ && graphLevel_ > 0 && In(kGraphPlot, px, py)) {
      touchDown_ = touchMode_ = graphDrag_ = true;
      pressed_ = -1;
      graphDragX_ = graphLastX_ = px;
      graphDragBack0_ = graphBack_;
      graphLastT_ = NowMs();
      graphVel_ = 0;
      Render();
      return;
    }
    if (graphDrag_) {
      if (down) {
        float maxBack = std::max(0.f, GraphTotal() - span);
        float raw = graphDragBack0_ + (px - graphDragX_) / plotW * span;
        graphBack_ = graphBackTgt_ = std::clamp(raw, 0.f, maxBack);
        int64_t now = NowMs();
        if (now > graphLastT_) {
          float v = (px - graphLastX_) / plotW * span / ((now - graphLastT_) / 1000.f);
          graphVel_ = 0.6f * v + 0.4f * graphVel_;
          graphLastX_ = px;
          graphLastT_ = now;
        }
      } else {
        graphDrag_ = false;
        touchDown_ = false;
        if (NowMs() - graphLastT_ > 80) graphVel_ = 0;  // finger stopped before lifting
        graphVel_ = std::clamp(graphVel_, -span * 3.f, span * 3.f);
      }
      Render();
      return;
    }
  }
  // Second espace: the running apps' strip, wider than the pad, follows a swipe.
  if (mode_ == Mode::Space && !SpaceShowing() && !Popup() && !spaceWaiting_) {
    const float maxScroll = SpaceChipsMaxScroll(std::min<int>((int)spaceRuns_.size(), kSpaceMaxRuns));
    if (down && !touchDown_) {
      chipDragX_ = px;
      chipDragScroll0_ = chipScroll_;
      chipDragging_ = false;
    } else if (down && touchDown_ && maxScroll > 0 && In(kChipStrip, chipDragX_, py)) {
      if (!chipDragging_ && std::abs(px - chipDragX_) > 16) {
        chipDragging_ = true;
        pressed_ = -1;
      }
      if (chipDragging_) {
        chipScroll_ = chipScrollTo_ = std::clamp(chipDragScroll0_ - (px - chipDragX_), 0.f, maxScroll);
        Render();
        return;
      }
    } else if (!down && chipDragging_) {
      chipDragging_ = false;
      touchDown_ = false;
      Render();
      return;
    }
  }
  // Second espace: a horizontal swipe over the tiles turns the page.
  if (mode_ == Mode::Space && !SpaceShowing() && !Popup() && !spaceWaiting_) {
    if (down && !touchDown_) {
      spaceDragX_ = px;
      spaceDragDx_ = 0;
      spaceDragging_ = false;
    } else if (down && touchDown_) {
      spaceDragDx_ = px - spaceDragX_;
      if (!spaceDragging_ && std::abs(spaceDragDx_) > 24 && In(kSpGrid, spaceDragX_, py) && SpacePages() > 1) {
        spaceDragging_ = true;
        spaceSnapAt_ = 0;  // (caught while springing back)
        pressed_ = -1;
      }
      if (spaceDragging_) {
        Render();
        return;
      }
    } else if (!down && spaceDragging_) {
      spaceDragging_ = false;
      touchDown_ = false;
      int dir = spaceDragDx_ < -60 ? 1 : spaceDragDx_ > 60 ? -1 : 0;
      int before = spacePage_;
      const float shown = SpaceDragShown();
      if (dir) SpaceSetPage(spacePage_ + dir);
      if (spacePage_ != before) {
        // The slide goes on from where the finger left it: the point of its
        // (eased) course that is that far along.
        const float f = std::min(0.9f, std::abs(shown) / kW), t = 1 - std::cbrt(1 - f);
        spacePageAt_ = NowMs() - (int64_t)(kSpPageMs * t);
        spacePageTicks_ = (int)(t * (kSpaceCols - 1));
      } else if (std::abs(shown) > 0.5f) {  // (no page that way, or not far enough: back)
        spaceSnapFrom_ = shown;
        spaceSnapAt_ = NowMs();
      }
      spaceDragDx_ = 0;
      Render();
      return;
    }
  }
  const bool settingsList = mode_ == Mode::Settings && !graph_ && !stickTest_ && !confirm_ && !powerMenu_;
  if (down && !touchDown_) {  // finger down
    dragX_ = px;
    dragY_ = py;
    dragScroll0_ = scroll_;
    lastDragY_ = py;
    lastDragT_ = NowMs();
    dragging_ = false;
    scrollVel_ = 0;  // a touch stops a fling
    scrollTarget_ = scroll_;
    // Scrollbar: the arrows step one row, the track/grip drags.
    if (settingsList && px >= kBarTrack.left - 8 && py >= kListTop && py < kListBottom) {
      touchDown_ = true;
      touchMode_ = true;
      if (py < kBarTrack.top) scrollTarget_ = std::clamp(scrollTarget_ - kRowPitch, 0.f, kMaxScroll);
      else if (py >= kBarTrack.bottom) scrollTarget_ = std::clamp(scrollTarget_ + kRowPitch, 0.f, kMaxScroll);
      else barDrag_ = true;
      host_.sound(Sfx::Touch);
    }
  }
  if (barDrag_) {
    if (!down) {
      barDrag_ = false;
      touchDown_ = false;
      scrollTarget_ = scroll_;
      return;
    }
    float track = kBarTrack.bottom - kBarTrack.top, view = kListBottom - kListTop;
    float grip = std::max(34.f, track * view / (view + kMaxScroll));
    scroll_ = scrollTarget_ =
        std::clamp((py - kBarTrack.top - grip / 2) / std::max(1.f, track - grip) * kMaxScroll, 0.f, kMaxScroll);
    return;
  }
  if (settingsList && down && touchDown_ && px >= kBarTrack.left - 8 && !dragging_ && pressed_ < 0) return;
  if (down && touchDown_ && settingsList) {
    // Vertical drag in the settings list scrolls it (rubber band past the
    // ends, fling on release).
    float ddy = py - dragY_;
    if (!dragging_ && dragY_ >= kListTop && dragY_ < kListBottom && std::abs(ddy) > 10 &&
        std::abs(ddy) > std::abs(px - dragX_))
      dragging_ = true, pressed_ = -1;
    if (dragging_) {
      float raw = dragScroll0_ - ddy;
      if (raw < 0) raw *= 0.35f;
      if (raw > kMaxScroll) raw = kMaxScroll + (raw - kMaxScroll) * 0.35f;
      scroll_ = scrollTarget_ = raw;
      int64_t now = NowMs();
      if (now > lastDragT_) {
        float v = -(py - lastDragY_) / ((now - lastDragT_) / 1000.f);
        scrollVel_ = 0.6f * v + 0.4f * scrollVel_;
        lastDragY_ = py;
        lastDragT_ = now;
      }
      return;
    }
  } else if (!down && dragging_) {
    dragging_ = false;
    touchDown_ = false;
    pressed_ = -1;
    if (NowMs() - lastDragT_ > 80) scrollVel_ = 0;  // finger stopped before lifting
    scrollVel_ = std::clamp(scrollVel_, -3000.f, 3000.f);
    scrollTarget_ = scroll_;
    return;
  }
  if (down && !touchDown_) {  // finger down
    touchDown_ = true;
    touchMode_ = true;
    pressed_ = hit;
    if (hit >= 0) {
      focus_ = hit;
      host_.sound(Sfx::Touch);
    }
    Render();
  } else if (down) {  // moving
    if (hit != pressed_ && pressed_ >= 0) {
      // Slider: dragging across the brightness steps.
      if (mode_ == Mode::Settings && hit >= kBright1 && hit < kBright1 + 5 && pressed_ >= kBright1 && pressed_ < kBright1 + 5) {
        pressed_ = focus_ = hit;
        touchActivation = true;
        Activate(hit);
        touchActivation = false;
        return;
      }
      pressed_ = -1;
      host_.sound(Sfx::TouchCancel);
      Render();
    }
  } else if (touchDown_) {  // finger up: activate what is still under it
    touchDown_ = false;
    int p = pressed_;
    pressed_ = -1;
    if (p >= 0 && p == hit) {
      touchActivation = true;  // (the touch sound already played: the "_OFF" sounds)
      Activate(p);
      touchActivation = false;
    } else {
      Render();
    }
  }
}

}  // namespace pad

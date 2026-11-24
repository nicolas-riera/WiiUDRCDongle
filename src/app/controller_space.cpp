// Second espace: frames, app list, icons.
#include "app/controller_internal.h"

namespace app {

void Controller::SpaceFrame(int id, std::vector<uint8_t>&& f) {
  // As the duplicated screen's: to the pad only while it is what the pad
  // shows; kept for the shell to draw under its popups.
  const bool shown = shell_ && shell_->screenShown;
  {
    std::lock_guard l(frameMutex_);
    if (id != spaceFrameFor_) return;  // (a frame of the app shown before)
    if (!spaceSawPicture_) {
      // A window that has not drawn yet (cloaked, just started, Big
      // Picture's first frames) is captured black: its last picture, the
      // launch screen, stay until it has drawn (2 s at most).
      bool black = f.size() >= (size_t)video::kWidth * video::kHeight;
      for (size_t i = 0; black && i < (size_t)video::kWidth * video::kHeight; i += 97) black = f[i] <= 20;
      if (black && GetTickCount64() - spaceShowAt_ < 2000) return;
      spaceSawPicture_ = true;
    }
    if (shell_ && shell_->privacyDots && shown) DrawPrivacyDot(f);
    lastScreen_ = f;
    ++screenSeq_;
    if (shown) {
      lastFrame_ = f;
      ++frameSeq_;
    }
  }
  if (dongle_ && shown) dongle_->video().PushFrame(std::move(f));
}

std::vector<space::AppView> Controller::SpaceApps() const {
  return space_ ? space_->Apps() : std::vector<space::AppView>{};
}

void Controller::CloseSpaceApp(int id) {
  if (!space_) return;
  Log(std::format("space: app {} closed from the PC", id));
  {
    std::lock_guard l(frameMutex_);
    spaceLastFrame_.erase(id);
  }
  space_->Close(id);
}

void Controller::ForceCloseSpaceApp(int id) {
  if (!space_) return;
  Log(std::format("space: app {} forced closed from the PC", id));
  space_->ForceClose(id);
}

// The app list: the top level (folders first where the Start menu has them,
// then programs, in its order), or a folder's programs.
std::vector<pad::SpaceItem> Controller::SpaceList(const std::wstring& folder) const {
  std::vector<pad::SpaceItem> v;
  std::map<std::wstring, size_t> folders;
  for (size_t i = 0; i < catalog_.size(); ++i) {
    const auto& c = catalog_[i];
    if (!folder.empty()) {
      if (c.folder == folder) v.push_back({c.name, c.link, (int)i, {}});
      continue;
    }
    if (c.folder.empty()) {
      v.push_back({c.name, c.link, (int)i, {}});
      continue;
    }
    auto it = folders.find(c.folder);
    if (it == folders.end()) {
      folders[c.folder] = v.size();
      v.push_back({c.folder, L"", -1, {c.link}});
    } else if (v[it->second].minis.size() < 4) {
      v[it->second].minis.push_back(c.link);
    }
  }
  return v;
}

void Controller::IconLoop() {
  SetThreadDescription(GetCurrentThread(), L"space-icons");
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  for (;;) {
    std::wstring file;
    {
      std::unique_lock l(iconMutex_);
      iconCv_.wait(l, [this] { return iconStop_ || !iconQueue_.empty(); });
      if (iconStop_) break;
      file = iconQueue_.front();
      iconQueue_.pop_front();
    }
    std::vector<uint8_t> px;
    if (!space::ShellIcon(file, 64, px)) px.clear();
    bool more;
    {
      std::lock_guard l(iconMutex_);
      icons_[file] = std::move(px);
      more = !iconQueue_.empty();
    }
    // (one refresh per batch)
    if (!more && !iconPosted_.exchange(true)) Post(kMsgSpaceIcons);
  }
  CoUninitialize();
}

}  // namespace app

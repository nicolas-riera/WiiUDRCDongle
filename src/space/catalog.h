#pragma once
// "Second espace": what can be started on the GamePad, as in the Start menu
// (the user's and all users' Programs folders): programs, and Steam games
// (steam://rungameid). Uninstallers, documentation, web links are left out.
#include <cstdint>
#include <string>
#include <vector>

namespace space {

struct CatalogItem {
  std::wstring name;    // as in the Start menu (the shortcut's name)
  std::wstring folder;  // top-level Start menu folder ("" = none)
  std::wstring link;    // the shortcut file (its icon)
  std::wstring target, args, dir;  // program, arguments, working directory
  std::wstring url;     // steam://rungameid/... (Steam games)
  std::wstring aumid;   // a packaged app (Microsoft Store: Minecraft Launcher...): started by its AppUserModelID
};

// Sorted by folder, then name (folders first, as the Start menu's list).
// With the packaged apps (Microsoft Store) that run as desktop programs (a
// UWP app's window belongs to another process: it could not be shown).
std::vector<CatalogItem> LoadStartMenu();

// Shell icon of a file (the shortcut: its own icon), `size` x `size`
// premultiplied BGRA. COM must be initialized on the calling thread.
bool ShellIcon(const std::wstring& path, int size, std::vector<uint8_t>& bgra);

}  // namespace space

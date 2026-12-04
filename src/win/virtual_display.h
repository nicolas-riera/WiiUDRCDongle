#pragma once
// The pad as a second screen ("Second écran"): a virtual monitor of the pad's
// size, from the Virtual Display Driver (github.com/VirtualDrivers/
// Virtual-Display-Driver, MIT, IddCx, signed by the SignPath Foundation),
// installed from the settings window with the user's consent.
//
// The monitor is on only while the mode runs: Windows' display configuration
// turns its path on (854x480, to the right of the other screens, which never
// move) and off again, saved off, so the PC has no extra screen otherwise.
// That needs no administrator rights; installing the driver does (an
// elevated run of the app, --install-vdd / --uninstall-vdd).
#include <functional>
#include <string>

namespace win::vdd {

constexpr int kWidth = 854, kHeight = 480;

// The driver is installed (its device node present).
bool Installed();

// Downloads the pinned release into `dir` (the app's own folder), checks it
// against its known hashes and unpacks it. Empty on success, else what
// failed (French, for the user). Not elevated; slow (network).
std::wstring Download(std::wstring* dir);

// Elevated runs of the app (UAC): 0 on success.
int InstallElevated(const std::wstring& dir);
int UninstallElevated();

// The virtual monitor on (854x480, right of the others) or off (saved off).
// `gdiName`: its \\.\DISPLAYn once on. Empty on success, else what failed.
std::wstring SetActive(bool on, std::wstring* gdiName = nullptr);
bool Active(std::wstring* gdiName = nullptr);

}  // namespace win::vdd

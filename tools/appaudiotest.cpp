// appaudiotest: the Second espace's program sound, end to end, inaudibly.
// apltest's child plays a -66 dBFS tone; AppAudio turns its session down on
// the PC (-100 dB) and brings its capture back up: the pad mix must get the
// tone (peak ~16 / 32767), never more, and the session's volume must be put
// back when it stops.
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "space/app_audio.h"

// --tree: the pad program given is a silent process, the tone's player its
// child (a program whose sound comes from a process it started: Steam's UI).
int wmain(int argc, wchar_t** argv) {
  const bool tree = argc > 1 && !wcscmp(argv[1], L"--tree"), parent = argc > 1 && !wcscmp(argv[1], L"--parent");
  wchar_t self[MAX_PATH];
  GetModuleFileNameW(nullptr, self, MAX_PATH);
  std::wstring dir = self;
  dir = dir.substr(0, dir.find_last_of(L'\\'));
  std::wstring exe = tree ? std::wstring(self) : dir + L"\\apltest.exe";
  std::wstring cmd = L"\"" + exe + (tree ? L"\" --parent" : L"\" --tone control late");
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (parent) {  // (the silent parent: starts the player, waits for it)
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    return 0;
  }
  {
    space::AppAudio audio([](const std::string& s) { printf("  log: %s\n", s.c_str()); });
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 1;
    audio.SetPrograms({pi.dwProcessId});
    int peak = 0, firstAt = -1;
    std::vector<int16_t> mix(288 * 2);
    for (int i = 0; i < 400; ++i) {  // 2.4 s of 6 ms packets
      std::fill(mix.begin(), mix.end(), 0);
      if (audio.MixInto(mix.data(), 288))
        for (int16_t v : mix) {
          peak = std::max(peak, std::abs((int)v));
          if (v && firstAt < 0) firstAt = i * 6;
        }
      Sleep(6);
    }
    printf("pad mix: peak %d (tone ~6553), first sound at %d ms\n", peak, firstAt);
    audio.Stop();
  }
  WaitForSingleObject(pi.hProcess, 3000);
  return 0;
}

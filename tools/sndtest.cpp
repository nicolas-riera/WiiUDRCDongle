// sndtest DIR NAME[,NAME...] : renders Wii U menu sounds offline to DIR/NAME.wav (nothing is played).
// "~NAME": looped as the app loops it, stopped after 1.5 s (the peak after the stop must be 0).
// "?TEXT": lists the sound names containing TEXT.
// DRC_SEQ_TRACE=file: the sequencer's trace (bytecode, notes, regions).
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "ui/assets.h"
#include "ui/wiisound.h"

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: sndtest DIR NAME[,NAME...]\n");
    return 1;
  }
  const std::wstring dir = argv[1];
  std::string list;
  for (const wchar_t* c = argv[2]; *c; ++c) list += (char)*c;
  snd::Archive a;
  const ui::WiiAssets assets = ui::FindWiiAssets();
  if (!a.Load(assets.menuSounds)) {
    fprintf(stderr, "no menu sounds\n");
    return 2;
  }
  for (const auto& f : assets.homeSounds) a.AddDsp(f.stem().string(), f);
  if (list.size() > 1 && list[0] == '?') {  // "?TEXT": the sound names containing TEXT
    for (const auto& n : a.Names())
      if (n.find(list.substr(1)) != std::string::npos) puts(n.c_str());
    return 0;
  }
  size_t start = 0;
  while (start <= list.size()) {
    size_t end = list.find(',', start);
    if (end == std::string::npos) end = list.size();
    const std::string name = list.substr(start, end - start);
    start = end + 1;
    if (name.empty()) continue;
    const bool looped = name[0] == '~';
    const std::string sound = looped ? name.substr(1) : name;
    std::vector<int16_t> pcm;
    int peak = 0, active = 0, peakAfter = 0, lastActive = -1;
    {
      snd::Player pl(a);
      if (looped) pl.Loop(sound);
      else pl.Play(sound);
      int16_t buf[288 * 2];
      for (int i = 0; i < 500; ++i) {
        if (looped && i == 250) pl.Stop(sound);
        bool on = pl.Pull(buf, 288);
        if (!on) memset(buf, 0, sizeof(buf));
        int pk = 0;
        for (int16_t v : buf) pk = std::max(pk, std::abs((int)v));
        if (on) ++active, lastActive = i;
        peak = std::max(peak, pk);
        if (looped && i >= 260) peakAfter = std::max(peakAfter, pk);
        pcm.insert(pcm.end(), buf, buf + 576);
      }
    }
    printf("%s : %d packets active (last %d, 6 ms each), peak %d%s\n", name.c_str(), active, lastActive, peak,
           looped ? (", after stop " + std::to_string(peakAfter)).c_str() : "");
    std::wstring path = dir + L"\\" + std::wstring(sound.begin(), sound.end()) + (looped ? L"_loop.wav" : L".wav");
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) continue;
    uint32_t bytes = (uint32_t)(pcm.size() * 2), rate = 48000, br = rate * 4, sz = 36 + bytes, fmt = 16;
    uint16_t pcmfmt = 1, ch = 2, align = 4, bits = 16;
    fwrite("RIFF", 1, 4, f), fwrite(&sz, 4, 1, f), fwrite("WAVEfmt ", 1, 8, f), fwrite(&fmt, 4, 1, f);
    fwrite(&pcmfmt, 2, 1, f), fwrite(&ch, 2, 1, f), fwrite(&rate, 4, 1, f), fwrite(&br, 4, 1, f);
    fwrite(&align, 2, 1, f), fwrite(&bits, 2, 1, f), fwrite("data", 1, 4, f), fwrite(&bytes, 4, 1, f);
    fwrite(pcm.data(), 2, pcm.size(), f);
    fclose(f);
  }
  return 0;
}

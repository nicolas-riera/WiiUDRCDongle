#pragma once
// Plays the Wii U menu sound effects from the user's own system files
// (cafe_barista_men.bfsar from a Cemu dump). Nothing is bundled with the app.
//
// The menu effects are *sequence* sounds: a small bytecode (FSEQ) plays notes
// on instruments of a bank (FBNK) whose regions point to DSP-ADPCM waves
// (FWAV inside FWAR archives). This file implements the parts of those
// formats and of the sequencer that sound effects need, and mixes the result
// to 48 kHz stereo for the GamePad's speakers.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

namespace snd {

struct Wave {
  int rate = 32000;
  std::vector<int16_t> pcm;  // mono (first channel)
};

struct Region {
  int wave = -1;  // index in the bank's wave table
  int originalKey = 60;
  int volume = 127;
  int pan = 64;
  float pitch = 1.f;
  bool ignoreNoteOff = false;
  int attack = 127, decay = 127, sustain = 127, hold = 0, release = 127;
};

class Archive {
 public:
  bool Load(const std::filesystem::path& bfsar);
  bool loaded() const { return !data_.empty(); }
  // A standalone .dsp sample (DSP-ADPCM), then played by `name`.
  bool AddDsp(const std::string& name, const std::filesystem::path& path);
  const Wave* FindDsp(const std::string& name);

  struct SoundRef {
    uint32_t seqOffset = 0;     // start offset in the sequence data
    const uint8_t* seq = nullptr;
    size_t seqSize = 0;
    int bank = -1;              // bank index
    int volume = 127;
  };
  bool FindSound(const std::string& name, SoundRef& out);
  std::vector<std::string> Names() const {
    std::vector<std::string> v;
    for (auto& [n, id] : names_) v.push_back(n);
    return v;
  }
  // Region for (bank, program, key); nullptr if none.
  const Region* FindRegion(int bank, int program, int key);
  const Wave* GetWave(int bank, int waveTableIndex);  // decoded on demand, cached

 private:
  struct Bank {
    std::vector<std::pair<uint32_t, uint32_t>> waveTable;  // (wave archive item id, index)
    std::map<int, std::vector<std::pair<int, Region>>> programs;  // program -> (key range top, region)
    std::map<int, std::unique_ptr<Wave>> waves;
  };
  const uint8_t* FileData(uint32_t fileId, size_t* size);
  bool LoadBank(int index);
  std::unique_ptr<Wave> DecodeWave(uint32_t warItemId, uint32_t index);

  std::vector<uint8_t> data_;
  std::map<std::string, uint32_t> names_;      // name -> item id
  std::vector<size_t> soundInfo_, bankInfo_, warInfo_, fileInfo_;
  std::map<uint32_t, std::pair<size_t, size_t>> groupFiles_;  // file id -> (offset, size)
  std::map<int, Bank> banks_;
  std::map<std::string, std::unique_ptr<Wave>> dsps_;
  std::mutex mutex_;
};

class Player {
 public:
  using Push = std::function<void(const int16_t* stereo, size_t frames)>;
  // Push mode: a thread renders 8 ms blocks and pushes them (offline tools).
  Player(Archive& a, Push push, std::function<void(bool active)> setActive);
  // Pull mode: the consumer calls Pull() at its own pace (GamePad stream).
  explicit Player(Archive& a);
  ~Player();
  void Play(const std::string& soundName);
  // A sound whose sequence loops (SE_CMN_WAITING): played until Stop(name).
  void Loop(const std::string& soundName, float gain = 1.f);
  void Stop(const std::string& soundName);
  // Pull mode: renders `frames` frames; false (out untouched) when silent.
  bool Pull(int16_t* stereo, size_t frames);
  void StopAll();

 private:
  struct Voice;
  struct Track;
  void Run();
  void Render(int16_t* out, size_t frames);
  bool StepTrack(Track& t);
  bool TakeRequests();  // starts requested sounds; true if anything plays

  Archive& archive_;
  Push push_;
  std::function<void(bool)> setActive_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  HANDLE wake_ = nullptr;
  std::mutex mutex_;
  std::vector<std::unique_ptr<Track>> tracks_;
  std::vector<std::unique_ptr<Voice>> voices_;
  std::vector<std::string> requests_;
  std::atomic<float> loopGain_{1.f};
};

}  // namespace snd

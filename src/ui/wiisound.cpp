#include "ui/wiisound.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>

namespace snd {

namespace {
constexpr int kRate = 48000;
constexpr size_t kBlock = 384;  // 8 ms at 48 kHz (one GamePad audio packet)

// ---- big-endian readers (Wii U files are big-endian)
uint16_t U16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t U32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
int32_t S32(const uint8_t* p) { return (int32_t)U32(p); }
float F32(const uint8_t* p) {
  uint32_t v = U32(p);
  float f;
  memcpy(&f, &v, 4);
  return f;
}

// Section table of a Nintendo "F???" file: id -> (offset of section, size).
std::map<uint16_t, std::pair<size_t, size_t>> Sections(const uint8_t* base, size_t fileOff) {
  std::map<uint16_t, std::pair<size_t, size_t>> m;
  const uint8_t* f = base + fileOff;
  int n = U16(f + 16);
  for (int i = 0; i < n; ++i) {
    const uint8_t* e = f + 20 + 12 * i;
    m[U16(e)] = {fileOff + U32(e + 4), U32(e + 8)};
  }
  return m;
}

// Reference table: u32 count, then {u16 type, u16 pad, s32 offset} relative
// to the table start. Returns absolute offsets (0 for null refs).
std::vector<size_t> RefTable(const uint8_t* base, size_t off) {
  uint32_t n = U32(base + off);
  std::vector<size_t> v;
  for (uint32_t i = 0; i < n; ++i) {
    const uint8_t* r = base + off + 4 + 8 * i;
    int32_t o = S32(r + 4);
    v.push_back(U16(r) == 0 && o == -1 ? 0 : off + o);
  }
  return v;
}

// Envelope rate (dB per ms) for a decay/release value 0..127 (127 = instant).
double EnvRate(int r) {
  if (r >= 127) return 1e9;
  if (r >= 50) return 12.0 / (126.5 - r);
  return (2.0 * r + 1) / 640.0;
}
}  // namespace

// =================================================================== Archive

// DSP-ADPCM: 8-byte frames of 14 samples; `coefs` 16 big-endian s16, `hist`
// the two history samples.
static void DecodeDspAdpcm(const uint8_t* coefs, const uint8_t* hist, const uint8_t* samples, uint32_t frames,
                           int16_t* out) {
  int16_t coef[16];
  for (int i = 0; i < 16; ++i) coef[i] = (int16_t)U16(coefs + 2 * i);
  int hist1 = (int16_t)U16(hist), hist2 = (int16_t)U16(hist + 2);
  uint32_t n = 0;
  for (const uint8_t* fr = samples; n < frames; fr += 8) {
    int ps = fr[0], scale = 1 << (ps & 15), ci = (ps >> 4) & 7;
    for (int k = 0; k < 14 && n < frames; ++k) {
      int nib = (k & 1) ? (fr[1 + k / 2] & 15) : (fr[1 + k / 2] >> 4);
      if (nib >= 8) nib -= 16;
      int s = ((nib * scale) << 11) + coef[ci * 2] * hist1 + coef[ci * 2 + 1] * hist2;
      s = std::clamp((s + 1024) >> 11, -32768, 32767);
      hist2 = hist1;
      hist1 = s;
      out[n++] = (int16_t)s;
    }
  }
}

// A standalone .dsp file (Nintendo DSP-ADPCM, 96-byte big-endian header,
// mono), played by name like the archive's sounds.
bool Archive::AddDsp(const std::string& name, const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (d.size() < 0x60) return false;
  uint32_t frames = U32(d.data()), nibbles = U32(d.data() + 4), rate = U32(d.data() + 8);
  // (The last 8-byte frame may be cut short: the header's nibble count says
  // what is really there; the rest decodes as silence.)
  if (U16(d.data() + 0xe) != 0 || rate < 8000 || rate > 96000 || frames == 0 || 0x60 + (size_t)(nibbles + 1) / 2 > d.size())
    return false;
  d.resize(std::max(d.size(), 0x60 + (size_t)(frames + 13) / 14 * 8));
  auto w = std::make_unique<Wave>();
  w->rate = (int)rate;
  w->pcm.resize(frames);
  DecodeDspAdpcm(d.data() + 0x1c, d.data() + 0x40, d.data() + 0x60, frames, w->pcm.data());
  std::lock_guard l(mutex_);
  dsps_[name] = std::move(w);
  return true;
}

const Wave* Archive::FindDsp(const std::string& name) {
  std::lock_guard l(mutex_);
  auto it = dsps_.find(name);
  return it == dsps_.end() ? nullptr : it->second.get();
}

bool Archive::Load(const std::filesystem::path& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  data_.assign(std::istreambuf_iterator<char>(f), {});
  const uint8_t* d = data_.data();
  if (data_.size() < 64 || memcmp(d, "FSAR", 4) != 0 || d[4] != 0xfe) {
    data_.clear();
    return false;
  }
  auto secs = Sections(d, 0);
  if (!secs.count(0x2000) || !secs.count(0x2001) || !secs.count(0x2002)) {
    data_.clear();
    return false;
  }
  // STRG: string table + patricia tree (leaves map strings to item ids).
  size_t strg = secs[0x2000].first + 8;
  size_t strTab = strg + S32(d + strg + 4), tree = strg + S32(d + strg + 12);
  uint32_t nStr = U32(d + strTab);
  std::vector<std::string> strs(nStr);
  for (uint32_t i = 0; i < nStr; ++i) {
    const uint8_t* e = d + strTab + 4 + 12 * i;
    strs[i].assign((const char*)d + strTab + S32(e + 4), U32(e + 8) ? U32(e + 8) - 1 : 0);
  }
  uint32_t nNodes = U32(d + tree + 4);
  for (uint32_t i = 0; i < nNodes; ++i) {
    const uint8_t* nd = d + tree + 8 + 20 * i;
    if ((U16(nd) & 1) && U32(nd + 12) < nStr) names_[strs[U32(nd + 12)]] = U32(nd + 16);
  }
  // INFO: sound, bank, wave archive and file tables.
  size_t info = secs[0x2001].first + 8;
  auto ref = [&](int i) { return info + S32(d + info + 8 * i + 4); };
  soundInfo_ = RefTable(d, ref(0));
  bankInfo_ = RefTable(d, ref(2));
  warInfo_ = RefTable(d, ref(3));
  fileInfo_ = RefTable(d, ref(6));
  // Group files (FGRP) embedded in FILE carry most of the data.
  size_t fileBody = secs[0x2002].first + 8;
  for (size_t fi : fileInfo_) {
    if (!fi || U16(d + fi) != 0x220c) continue;
    size_t loc = fi + S32(d + fi + 4);
    int32_t off = S32(d + loc + 4);
    if (off < 0) continue;
    size_t g = fileBody + off;
    if (g + 4 > data_.size() || memcmp(d + g, "FGRP", 4) != 0) continue;
    auto gs = Sections(d, g);
    if (!gs.count(0x7800) || !gs.count(0x7801)) continue;
    size_t gi = gs[0x7800].first + 8, gf = gs[0x7801].first + 8;
    for (size_t e : RefTable(d, gi)) {
      if (!e) continue;
      uint32_t id = U32(d + e);
      int32_t o = S32(d + e + 8);
      if (o >= 0) groupFiles_[id] = {gf + o, U32(d + e + 12)};
    }
  }
  return true;
}

const uint8_t* Archive::FileData(uint32_t id, size_t* size) {
  const uint8_t* d = data_.data();
  if (id < fileInfo_.size() && fileInfo_[id] && U16(d + fileInfo_[id]) == 0x220c) {
    size_t loc = fileInfo_[id] + S32(d + fileInfo_[id] + 4);
    int32_t off = S32(d + loc + 4);
    if (off >= 0) {
      auto secs = Sections(d, 0);
      if (size) *size = U32(d + loc + 8);
      return d + secs[0x2002].first + 8 + off;
    }
  }
  auto it = groupFiles_.find(id);
  if (it == groupFiles_.end()) return nullptr;
  if (size) *size = it->second.second;
  return d + it->second.first;
}

bool Archive::FindSound(const std::string& name, SoundRef& out) {
  auto it = names_.find(name);
  if (it == names_.end() || (it->second >> 24) != 0x01) return false;
  uint32_t idx = it->second & 0xffffff;
  if (idx >= soundInfo_.size() || !soundInfo_[idx]) return false;
  const uint8_t* d = data_.data();
  size_t si = soundInfo_[idx];
  uint32_t fileId = U32(d + si);
  out.volume = d[si + 8];
  if (U16(d + si + 12) != 0x2203) return false;  // only sequence sounds
  size_t det = si + S32(d + si + 16);
  size_t bankTab = det + S32(d + det + 4);
  uint32_t opt = U32(d + det + 12);
  out.seqOffset = (opt & 1) ? U32(d + det + 16) : 0;
  out.bank = U32(d + bankTab) ? (int)(U32(d + bankTab + 4) & 0xffffff) : -1;
  size_t sz = 0;
  const uint8_t* seq = FileData(fileId, &sz);
  if (!seq || memcmp(seq, "FSEQ", 4) != 0) return false;
  auto ss = Sections(seq, 0);
  if (!ss.count(0x5000)) return false;
  out.seq = seq + ss[0x5000].first + 8;
  out.seqSize = ss[0x5000].second - 8;
  std::lock_guard l(mutex_);
  if (out.bank >= 0 && !banks_.count(out.bank)) LoadBank(out.bank);
  return true;
}

bool Archive::LoadBank(int index) {
  Bank& b = banks_[index];
  if (index < 0 || (size_t)index >= bankInfo_.size() || !bankInfo_[index]) return false;
  const uint8_t* d = data_.data();
  size_t sz = 0;
  const uint8_t* f = FileData(U32(d + bankInfo_[index]), &sz);
  if (!f || memcmp(f, "FBNK", 4) != 0) return false;
  auto bs = Sections(f, 0);
  if (!bs.count(0x5800)) return false;
  size_t bi = bs[0x5800].first + 8;
  size_t wt = bi + S32(f + bi + 4);
  for (uint32_t i = 0, n = U32(f + wt); i < n; ++i)
    b.waveTable.push_back({U32(f + wt + 4 + 8 * i), U32(f + wt + 8 + 8 * i)});
  size_t it = bi + S32(f + bi + 12);
  std::vector<size_t> insts = RefTable(f, it);

  // Region choosers: 0x6000 direct, 0x6001 range, 0x6002 index. Each ref is
  // relative to the structure that contains it.
  std::function<void(size_t, int, int, std::vector<std::pair<int, Region>>&)> chooser;
  auto velocityRegion = [&](size_t v, Region& r) {
    r.wave = (int)U32(f + v);
    uint32_t flags = U32(f + v + 4);
    size_t p = v + 8;
    for (int bit = 0; bit < 32; ++bit) {
      if (!(flags & (1u << bit))) continue;
      const uint8_t* q = f + p;
      switch (bit) {
        case 0: r.originalKey = q[3]; break;
        case 1: r.volume = q[3]; break;
        case 2: r.pan = q[0] ? q[0] : q[3]; break;
        case 3: r.pitch = F32(q); break;
        case 4: r.ignoreNoteOff = q[0] != 0; break;
        case 9: {  // ADSHR curve: offset -> ref -> 5 bytes
          size_t a = v + U32(q);
          size_t c = a + S32(f + a + 4);
          r.attack = f[c];
          r.decay = f[c + 1];
          r.sustain = f[c + 2];
          r.hold = f[c + 3];
          r.release = f[c + 4];
          break;
        }
        default: break;
      }
      p += 4;
    }
  };
  chooser = [&](size_t refPos, int lo, int hi, std::vector<std::pair<int, Region>>& out) {
    uint16_t type = U16(f + refPos);
    size_t t = refPos + S32(f + refPos + 4);
    switch (type) {
      case 0x5901:                         // key region -> velocity chooser
      case 0x5900: chooser(t, lo, hi, out); break;  // instrument -> key chooser
      case 0x5902: {
        Region r;
        velocityRegion(t, r);
        out.push_back({hi, r});
        break;
      }
      case 0x6000: chooser(t, lo, hi, out); break;
      case 0x6001: {  // range: u32 count, u8 top keys (padded), refs
        uint32_t n = U32(f + t);
        size_t refs = t + 4 + ((n + 3) & ~3u);
        int prev = lo;
        for (uint32_t i = 0; i < n; ++i) {
          int top = f[t + 4 + i];
          chooser(refs + 8 * i, prev, top, out);
          prev = top + 1;
        }
        break;
      }
      case 0x6002: {  // index: u8 min, u8 max, pad, refs
        int mn = f[t], mx = f[t + 1];
        for (int k = mn; k <= mx; ++k) chooser(t + 4 + 8 * (k - mn), k, k, out);
        break;
      }
      default: break;
    }
  };
  for (size_t i = 0; i < insts.size(); ++i) {
    if (!insts[i]) continue;
    std::vector<std::pair<int, Region>> regions;
    // insts[i] points at the instrument body: its first ref is the chooser.
    chooser(insts[i], 0, 127, regions);
    // Velocity choosers inside key regions add entries; keep one per key range.
    b.programs[(int)i] = std::move(regions);
  }
  return true;
}

const Region* Archive::FindRegion(int bank, int program, int key) {
  std::lock_guard l(mutex_);
  auto b = banks_.find(bank);
  if (b == banks_.end()) return nullptr;
  auto p = b->second.programs.find(program);
  if (p == b->second.programs.end() || p->second.empty()) return nullptr;
  for (auto& [top, r] : p->second)
    if (key <= top) return &r;
  return &p->second.back().second;
}

const Wave* Archive::GetWave(int bank, int idx) {
  std::lock_guard l(mutex_);
  auto b = banks_.find(bank);
  if (b == banks_.end() || idx < 0 || (size_t)idx >= b->second.waveTable.size()) return nullptr;
  auto& cache = b->second.waves[idx];
  if (!cache) {
    auto [war, index] = b->second.waveTable[idx];
    cache = DecodeWave(war, index);
    if (!cache) cache = std::make_unique<Wave>();
  }
  return cache->pcm.empty() ? nullptr : cache.get();
}

std::unique_ptr<Wave> Archive::DecodeWave(uint32_t warItem, uint32_t index) {
  uint32_t wi = warItem & 0xffffff;
  if (wi >= warInfo_.size() || !warInfo_[wi]) return nullptr;
  size_t sz = 0;
  const uint8_t* war = FileData(U32(data_.data() + warInfo_[wi]), &sz);
  if (!war || memcmp(war, "FWAR", 4) != 0) return nullptr;
  auto ws = Sections(war, 0);
  size_t info = ws[0x6800].first + 8, body = ws[0x6801].first + 8;
  if (index >= U32(war + info)) return nullptr;
  const uint8_t* e = war + info + 4 + 12 * index;
  const uint8_t* w = war + body + S32(e + 4);
  if (memcmp(w, "FWAV", 4) != 0) return nullptr;
  auto fs = Sections(w, 0);
  size_t fi = fs[0x7000].first + 8, data = fs[0x7001].first + 8;
  int encoding = w[fi];
  auto out = std::make_unique<Wave>();
  out->rate = (int)U32(w + fi + 4);
  uint32_t frames = U32(w + fi + 12);
  size_t chTab = fi + 0x14;
  if (!U32(w + chTab)) return nullptr;
  size_t ch = chTab + S32(w + chTab + 8);  // first channel info
  const uint8_t* samples = w + data + S32(w + ch + 4);
  out->pcm.resize(frames);
  if (encoding == 1) {  // PCM16 big-endian
    for (uint32_t i = 0; i < frames; ++i) out->pcm[i] = (int16_t)U16(samples + 2 * i);
  } else if (encoding == 0) {  // PCM8
    for (uint32_t i = 0; i < frames; ++i) out->pcm[i] = (int16_t)((int8_t)samples[i] * 256);
  } else if (encoding == 2) {  // DSP-ADPCM
    const uint8_t* adpcm = w + ch + S32(w + ch + 12);
    DecodeDspAdpcm(adpcm, adpcm + 34, samples, frames, out->pcm.data());
  } else {
    return nullptr;
  }
  return out;
}

// =================================================================== Player

// Diagnostics: DRC_SEQ_TRACE=file logs the notes / program changes played.
static FILE* SeqTrace() {
  static FILE* f = [] {
    char v[260] = {};
    return GetEnvironmentVariableA("DRC_SEQ_TRACE", v, sizeof(v)) ? fopen(v, "w") : nullptr;
  }();
  return f;
}

struct Player::Voice {
  const Wave* wave;
  double pos = 0, step = 1;
  float gl = 1, gr = 1;
  // envelope (dB, 0 = full)
  enum { kAttack, kHold, kDecay, kSustain, kRelease, kDone } stage = kAttack;
  double env = -90, attackStep = 0, holdLeft = 0, decayRate = 0, sustainDb = 0, releaseRate = 0;
  int64_t noteOffIn = -1;  // samples until note-off, -1 = none
  std::string tag;         // the sound it belongs to (Stop: faded out)
};

struct Player::Track {
  std::shared_ptr<std::vector<uint8_t>> own;  // our own sequences (custom sounds)
  const uint8_t* seq;
  size_t size;
  size_t pc;
  int bank;
  int soundVolume;
  int64_t wait = 0;  // samples
  std::vector<size_t> stack;
  struct Loop {
    size_t start;
    int count;
  };
  std::vector<Loop> loops;
  int program = 0, volume = 127, volume2 = 127, pan = 64, transpose = 0, bend = 0, bendRange = 2;
  bool noteWait = true, cmp = true, done = false;
  std::string tag;       // the sound it plays (Stop)
  bool endless = false;  // Loop(): its infinite loops are not capped
  float gain = 1.f;      // Loop(): its own level
  bool squaredSoundVolume = false;  // (our own melodies: their level as first tuned)
  int timebase = 48, tempo = 120;
  int16_t vars[16] = {};
  double samplesPerTick() const { return kRate * 60.0 / ((double)tempo * timebase); }
};

Player::Player(Archive& a, Push push, std::function<void(bool)> setActive)
    : archive_(a), push_(std::move(push)), setActive_(std::move(setActive)) {
  wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  thread_ = std::thread([this] { Run(); });
}

Player::Player(Archive& a) : archive_(a) { wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); }

bool Player::Pull(int16_t* out, size_t frames) {
  if (!TakeRequests()) return false;
  Render(out, frames);
  return true;
}

bool Player::TakeRequests() {
  std::vector<std::string> reqs;
  {
    std::lock_guard l(mutex_);
    reqs.swap(requests_);
  }
  for (auto& name : reqs) {
    // Custom sounds: short melodies of our own on the instrument of a menu
    // sound (same timbre). Bytecode: 0x81 program, notes (key, velocity,
    // length in ticks), 0x80 wait, 0xff end; 48 ticks per beat at 120 bpm.
    struct Custom {
      const char* name;
      const char* base;
      std::vector<uint8_t> seq;
    };
    static const std::vector<Custom> kCustom = {
        // Battery low: two soft notes going down a fourth.
        {"@BATTERY_LOW", "SE_SET_ATTENTION_DRC", {0x81, 12, 76, 124, 9, 0x80, 4, 71, 116, 18, 0xff}},
        // Battery critical: three notes going down, twice.
        {"@BATTERY_CRITICAL", "SE_SET_ATTENTION_DRC", {0x81, 12, 79, 127, 6, 0x80, 2, 75, 122, 6, 0x80, 2, 71, 118, 16, 0xff}},
    };
    if (!name.empty() && name[0] == '@') {
      for (auto& c : kCustom) {
        Archive::SoundRef s;
        if (name != c.name || !archive_.FindSound(c.base, s)) continue;
        auto t = std::make_unique<Track>();
        t->own = std::make_shared<std::vector<uint8_t>>(c.seq);
        t->seq = t->own->data();
        t->size = t->own->size();
        t->pc = 0;
        t->bank = s.bank;
        t->soundVolume = s.volume;
        t->squaredSoundVolume = true;
        std::lock_guard l(mutex_);
        tracks_.push_back(std::move(t));
      }
      continue;
    }
    if (const Wave* w = archive_.FindDsp(name)) {  // a standalone sample
      auto v = std::make_unique<Voice>();
      v->wave = w;
      v->step = (double)w->rate / kRate;
      v->gl = v->gr = 0.6f;
      v->env = 0;
      std::lock_guard l(mutex_);
      voices_.push_back(std::move(v));
      continue;
    }
    Archive::SoundRef s;
    if (FILE* tf = SeqTrace()) fprintf(tf, "%s\n", name.c_str());
    const bool endless = !name.empty() && name[0] == '~';
    const std::string sound = endless ? name.substr(1) : name;
    if (!archive_.FindSound(sound, s)) continue;
    if (FILE* tf = SeqTrace()) {  // (the bytecode, from the sound's start)
      fprintf(tf, "  seq offset %u size %zu volume %d bank %d:", s.seqOffset, s.seqSize, s.volume, s.bank);
      for (size_t i = s.seqOffset; i < s.seqSize && i < s.seqOffset + 160; ++i) fprintf(tf, " %02x", s.seq[i]);
      fputc(10, tf);
    }
    auto t = std::make_unique<Track>();
    t->tag = sound;
    t->endless = endless;
    if (endless) t->gain = loopGain_;
    t->seq = s.seq;
    t->size = s.seqSize;
    t->pc = s.seqOffset;
    t->bank = s.bank;
    t->soundVolume = s.volume;
    std::lock_guard l(mutex_);
    tracks_.push_back(std::move(t));
  }
  std::lock_guard l(mutex_);
  return !tracks_.empty() || !voices_.empty();
}

Player::~Player() {
  stop_ = true;
  SetEvent(wake_);
  if (thread_.joinable()) thread_.join();
  CloseHandle(wake_);
}

void Player::Play(const std::string& name) {
  {
    std::lock_guard l(mutex_);
    requests_.push_back(name);
  }
  SetEvent(wake_);
}

void Player::Loop(const std::string& name, float gain) {
  Stop(name);  // (never twice)
  loopGain_ = gain;
  Play("~" + name);
}

void Player::Stop(const std::string& name) {
  std::lock_guard l(mutex_);
  std::erase_if(requests_, [&](const std::string& r) { return r == name || r == "~" + name; });
  std::erase_if(tracks_, [&](const std::unique_ptr<Track>& t) { return t->tag == name; });
  // What still sounds fades out quickly (120 ms), never cut.
  for (auto& v : voices_)
    if (v->tag == name && v->stage < Voice::kRelease) {
      v->stage = Voice::kRelease;
      v->releaseRate = std::max(v->releaseRate, 90.0 / (0.12 * kRate));
    }
}

void Player::StopAll() {
  std::lock_guard l(mutex_);
  tracks_.clear();
  voices_.clear();
}

// Executes commands until the track waits or ends. Returns false when done.
bool Player::StepTrack(Track& t) {
  static std::mt19937 rng{std::random_device{}()};
  auto byte = [&]() -> int { return t.pc < t.size ? t.seq[t.pc++] : 0xff; };
  auto u24 = [&]() {
    int a = byte(), b = byte(), c = byte();
    return (size_t)(a << 16 | b << 8 | c);
  };
  auto s16 = [&]() {
    int a = byte(), b = byte();
    return (int)(int16_t)(a << 8 | b);
  };
  auto varlen = [&]() {
    int v = 0, c;
    do {
      c = byte();
      v = (v << 7) | (c & 0x7f);
    } while ((c & 0x80) && t.pc < t.size);
    return v;
  };
  for (int guard = 0; guard < 4096; ++guard) {
    if (t.pc >= t.size) return false;
    int cmd = byte();
    // Prefixes: random / variable / if.
    enum { kNormal, kRandom, kVariable } argMode = kNormal;
    bool execute = true;
    if (cmd == 0xa2) {  // if: run the next command only if the last compare was true
      execute = t.cmp;
      cmd = byte();
    }
    if (cmd == 0xa0) {
      argMode = kRandom;
      cmd = byte();
    } else if (cmd == 0xa1) {
      argMode = kVariable;
      cmd = byte();
    }
    // Reads the "last" argument with the prefix rules; `kind` 0=u8, 1=s16, 2=varlen.
    auto lastArg = [&](int kind) -> int {
      if (argMode == kRandom) {
        int mn = s16(), mx = s16();
        return mn + (int)(rng() % (uint32_t)std::max(1, mx - mn + 1));
      }
      if (argMode == kVariable) return t.vars[byte() & 15];
      return kind == 0 ? byte() : kind == 1 ? s16() : varlen();
    };
    if (cmd < 0x80) {  // note
      int vel = byte();
      int len = lastArg(2);
      if (!execute) continue;
      int64_t waveLeft = 0;  // (output samples the note's wave lasts)
      int key = std::clamp(cmd + t.transpose, 0, 127);
      if (FILE* tf = SeqTrace())
        fprintf(tf, "  track %p bank %d prg %d key %d vel %d len %d tempo %d tb %d vol %d/%d pan %d\n", (void*)&t, t.bank,
                t.program, key, vel, len, t.tempo, t.timebase, t.volume, t.volume2, t.pan), fflush(tf);
      if (const Region* r = archive_.FindRegion(t.bank, t.program, key)) {
        if (const Wave* w = archive_.GetWave(t.bank, r->wave)) {
          auto v = std::make_unique<Voice>();
          v->wave = w;
          double semis = key - r->originalKey + t.bend / 127.0 * t.bendRange;
          v->step = std::pow(2.0, semis / 12.0) * r->pitch * w->rate / kRate;
          auto sq = [](int x) { return (x / 127.0) * (x / 127.0); };
          // (the sound's own volume is an amplitude ratio, not a MIDI-like
          // level: squared, the menu's page scroll, volume 12, was silent)
          const double soundGain = t.squaredSoundVolume ? sq(t.soundVolume) : t.soundVolume / 127.0;
          double gain = sq(vel) * sq(t.volume) * sq(t.volume2) * sq(r->volume) * soundGain * t.gain;
          double p = std::clamp((r->pan - 64) + (t.pan - 64) + 64, 0, 127) / 127.0;
          v->gl = (float)(gain * std::cos(p * 1.5707963));
          v->gr = (float)(gain * std::sin(p * 1.5707963));
          if (r->attack >= 127) v->env = 0;
          else v->attackStep = 90.0 / std::max(1.0, (127 - r->attack) * (127 - r->attack) * 0.06 * kRate / 1000.0);
          v->holdLeft = r->hold * 4.0 * kRate / 1000.0;
          v->decayRate = EnvRate(r->decay) * 1000.0 / kRate;
          double sus = r->sustain / 127.0;
          v->sustainDb = sus <= 0 ? -90 : 40 * std::log10(sus);
          v->releaseRate = EnvRate(r->release) * 1000.0 / kRate;
          // Length 0: no note-off, the (non-looping) wave plays to its end.
          if (len > 0 && !r->ignoreNoteOff) v->noteOffIn = (int64_t)(len * t.samplesPerTick());
          v->tag = t.tag;
          if (FILE* tf = SeqTrace())
            fprintf(tf, "    region wave %d (%zu samples at %d Hz) key %d vol %d pitch %.3f adsr %d/%d/%d/%d peak %d\n", r->wave,
                    w->pcm.size(), w->rate, r->originalKey, r->volume, r->pitch, r->attack, r->decay, r->sustain,
                    r->release, (int)std::abs(*std::max_element(w->pcm.begin(), w->pcm.end(), [](int16_t x, int16_t y) { return std::abs((int)x) < std::abs((int)y); })));
          if (v->step > 0) waveLeft = (int64_t)(w->pcm.size() / v->step);
          std::lock_guard l(mutex_);
          voices_.push_back(std::move(v));
        }
      }
      if (t.noteWait && len > 0) {
        t.wait = (int64_t)(len * t.samplesPerTick());
        return true;
      }
      // Length 0 with note-wait: the track goes on once the note's wave has
      // played (SE_CMN_WAITING ticks so, one after the other, in an endless
      // loop; read as "no wait", its notes all started at once).
      if (t.noteWait && len == 0 && waveLeft > 0) {
        t.wait = waveLeft;
        return true;
      }
      if (t.endless && len == 0 && waveLeft == 0) return false;  // (never a loop without time)
      continue;
    }
    switch (cmd) {
      case 0x80: {  // wait
        int n = lastArg(2);
        if (FILE* tf = SeqTrace()) fprintf(tf, "  track %p wait %d\n", (void*)&t, n);
        if (execute && n > 0) {
          t.wait = (int64_t)(n * t.samplesPerTick());
          return true;
        }
        break;
      }
      case 0x81: {
        int prg = lastArg(2);
        if (execute) t.program = prg;
        break;
      }
      case 0x88: {  // open track
        int no = byte();
        size_t off = u24();
        if (execute && no > 0) {
          auto nt = std::make_unique<Track>(t);
          nt->pc = off;
          nt->stack.clear();
          nt->loops.clear();
          nt->wait = 0;
          std::lock_guard l(mutex_);
          tracks_.push_back(std::move(nt));
        }
        break;
      }
      case 0x89: {
        size_t off = u24();
        if (execute) t.pc = off;
        break;
      }
      case 0x8a: {
        size_t off = u24();
        if (execute && t.stack.size() < 8) {
          t.stack.push_back(t.pc);
          t.pc = off;
        }
        break;
      }
      case 0xb0: {
        int v = lastArg(0);
        if (execute && v) t.timebase = v;
        break;
      }
      case 0xc0: { int v = lastArg(0); if (execute) t.pan = v; break; }
      case 0xc1: { int v = lastArg(0); if (execute) t.volume = v; break; }
      case 0xc3: { int v = lastArg(0); if (execute) t.transpose = (int8_t)v; break; }
      case 0xc4: { int v = lastArg(0); if (execute) t.bend = (int8_t)v; break; }
      case 0xc5: { int v = lastArg(0); if (execute) t.bendRange = v; break; }
      case 0xc7: { int v = lastArg(0); if (execute) t.noteWait = v != 0; break; }
      case 0xd4: {  // loop start (count, 0 = infinite: capped)
        int n = lastArg(0);
        if (execute) t.loops.push_back({t.pc, n ? n : t.endless ? INT_MAX : 4});
        break;
      }
      case 0xd5: { int v = lastArg(0); if (execute) t.volume2 = v; break; }
      case 0xe1: { int v = lastArg(1); if (execute && v > 0) t.tempo = v; break; }
      case 0xfc:  // loop end
        if (execute && !t.loops.empty()) {
          if (--t.loops.back().count > 0) t.pc = t.loops.back().start;
          else t.loops.pop_back();
        }
        break;
      case 0xfd:  // return
        if (execute) {
          if (t.stack.empty()) return false;
          t.pc = t.stack.back();
          t.stack.pop_back();
        }
        break;
      case 0xfe: byte(); byte(); break;  // allocate tracks
      case 0xff:
        if (execute) return false;
        break;
      case 0xf0: {  // extended: variable ops (u8 var, s16 value) and compares
        int sub = byte();
        int var = byte() & 15;
        int val = lastArg(1);
        if (!execute) break;
        switch (sub) {
          case 0x80: t.vars[var] = (int16_t)val; break;
          case 0x81: t.vars[var] += (int16_t)val; break;
          case 0x82: t.vars[var] -= (int16_t)val; break;
          case 0x83: t.vars[var] *= (int16_t)val; break;
          case 0x85: if (val) t.vars[var] = (int16_t)(t.vars[var] % val); break;
          case 0x87: t.vars[var] = (int16_t)(rng() % (uint32_t)std::max(1, val)); break;
          case 0x90: t.cmp = t.vars[var] == val; break;
          case 0x91: t.cmp = t.vars[var] >= val; break;
          case 0x92: t.cmp = t.vars[var] > val; break;
          case 0x93: t.cmp = t.vars[var] <= val; break;
          case 0x94: t.cmp = t.vars[var] < val; break;
          case 0x95: t.cmp = t.vars[var] != val; break;
          default: break;
        }
        break;
      }
      default:
        if (cmd >= 0xb0 && cmd <= 0xdf) lastArg(0);       // other u8 parameters
        else if (cmd >= 0xe0 && cmd <= 0xe6) lastArg(1);  // other s16 parameters
        else return false;                                // unknown: stop safely
        break;
    }
  }
  return false;
}

void Player::Render(int16_t* out, size_t frames) {
  std::vector<float> mix(frames * 2, 0.f);
  std::lock_guard l(mutex_);
  // Sequencer, in sub-blocks so waits land close to the right sample.
  for (size_t done = 0; done < frames;) {
    size_t chunk = std::min<size_t>(frames - done, 48);
    for (size_t i = 0; i < tracks_.size(); ++i) {
      Track& t = *tracks_[i];
      if (t.done) continue;
      t.wait -= (int64_t)chunk;
      while (!t.done && t.wait <= 0) {
        mutex_.unlock();
        bool more = StepTrack(t);
        mutex_.lock();
        if (!more) t.done = true;
      }
    }
    done += chunk;
  }
  tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(), [](auto& t) { return t->done; }), tracks_.end());

  for (auto& vp : voices_) {
    Voice& v = *vp;
    const auto& pcm = v.wave->pcm;
    for (size_t i = 0; i < frames && v.stage != Voice::kDone; ++i) {
      if (v.noteOffIn >= 0 && v.noteOffIn-- == 0 && v.stage < Voice::kRelease) v.stage = Voice::kRelease;
      switch (v.stage) {
        case Voice::kAttack:
          v.env = v.attackStep > 0 ? v.env + v.attackStep : 0;
          if (v.env >= 0) {
            v.env = 0;
            v.stage = Voice::kHold;
          }
          break;
        case Voice::kHold:
          if (--v.holdLeft <= 0) v.stage = Voice::kDecay;
          break;
        case Voice::kDecay:
          v.env -= v.decayRate;
          if (v.env <= v.sustainDb) {
            v.env = v.sustainDb;
            v.stage = Voice::kSustain;
          }
          break;
        case Voice::kRelease:
          v.env -= v.releaseRate;
          if (v.env <= -90) v.stage = Voice::kDone;
          break;
        default: break;
      }
      size_t ip = (size_t)v.pos;
      if (ip + 1 >= pcm.size()) {
        v.stage = Voice::kDone;
        break;
      }
      double frac = v.pos - ip;
      float s = (float)(pcm[ip] + (pcm[ip + 1] - pcm[ip]) * frac);
      float g = (float)std::pow(10.0, v.env / 20.0);
      mix[2 * i] += s * v.gl * g;
      mix[2 * i + 1] += s * v.gr * g;
      v.pos += v.step;
    }
  }
  voices_.erase(std::remove_if(voices_.begin(), voices_.end(), [](auto& v) { return v->stage == Voice::kDone; }),
                voices_.end());
  for (size_t i = 0; i < frames * 2; ++i) out[i] = (int16_t)std::clamp(mix[i], -32768.f, 32767.f);
}

void Player::Run() {
  SetThreadDescription(GetCurrentThread(), L"wii-sound");
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  std::vector<int16_t> buf(kBlock * 2);
  bool active = false;
  int silentBlocks = 0;
  while (!stop_) {
    bool busy = TakeRequests();
    if (busy && !active) {
      active = true;
      if (setActive_) setActive_(true);
      LARGE_INTEGER due;
      due.QuadPart = -80000;
      SetWaitableTimer(timer, &due, 8, nullptr, nullptr, FALSE);
      // Small lead so the GamePad's audio queue never runs dry.
      Render(buf.data(), kBlock);
      push_(buf.data(), kBlock);
    }
    if (!active) {
      WaitForSingleObject(wake_, INFINITE);
      continue;
    }
    HANDLE h[2] = {timer, wake_};
    WaitForMultipleObjects(2, h, FALSE, 50);
    Render(buf.data(), kBlock);
    push_(buf.data(), kBlock);
    silentBlocks = busy ? 0 : silentBlocks + 1;
    if (silentBlocks > 12) {  // ~100 ms of tail: stop the audio stream
      active = false;
      silentBlocks = 0;
      CancelWaitableTimer(timer);
      if (setActive_) setActive_(false);
    }
  }
  CloseHandle(timer);
}

}  // namespace snd

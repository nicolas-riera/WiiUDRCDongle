// Offscreen D3D11 renderer for the Wii U Menu's floating 3D icons background (see float_icons.h).
// Loads on a worker thread, renders an 854x480 BGRA frame on demand (4x MSAA, resolved + read back).
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <thread>

namespace ui {

class FloatBackground {
public:
    FloatBackground();
    ~FloatBackground();
    FloatBackground(const FloatBackground&) = delete;
    FloatBackground& operator=(const FloatBackground&) = delete;

    // Starts loading on a worker thread (parses the pack, creates the D3D11 device and GPU buffers).
    // Returns immediately. Does nothing while loading or once loaded.
    void Start(const std::filesystem::path& men2Pack);
    bool ready() const { return state_.load() == kReady; }
    bool failed() const { return state_.load() == kFailed; }
    // Releases all GPU/CPU resources; Start() can be called again afterwards.
    void Stop();
    // Renders the scene at `seconds` of animation time into a kWidth x kHeight BGRA buffer (alpha 255).
    // Call from the same thread as Start/Stop. Returns false if not ready.
    bool Render(double seconds, uint8_t* bgra, int stride);

    static constexpr int kWidth = 854, kHeight = 480;

private:
    struct Impl;
    enum State { kIdle, kLoading, kReady, kFailed };
    void LoadThread(std::filesystem::path pack);

    std::unique_ptr<Impl> impl_;
    std::thread thread_;
    std::atomic<int> state_{kIdle};
    std::atomic<bool> stop_{false};
};

}  // namespace ui

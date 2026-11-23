#pragma once
// Shared between the virtual camera DLL (runs in the Windows Camera Frame
// Server) and the app: CLSID, mapping name and the frame transport layout.
#include <cstddef>
#include <cstdint>

namespace vcam {

// {7C1E5A3B-4D92-4F68-9B0A-2E6D8F13C5A7}
inline constexpr wchar_t kClsidString[] = L"{7C1E5A3B-4D92-4F68-9B0A-2E6D8F13C5A7}";
inline constexpr wchar_t kDllName[] = L"WiiUDRCCamera.dll";
inline constexpr wchar_t kCameraName[] = L"Wii U GamePad";
inline constexpr wchar_t kMappingName[] = L"Global\\WiiUDRCDongle.Camera";
// Fallback when Global\ cannot be created (no SeCreateGlobalPrivilege): only
// works if the DLL runs in the app's own session (tests with vcamtest --local).
inline constexpr wchar_t kMappingNameLocal[] = L"Local\\WiiUDRCDongle.Camera";
// SYSTEM, LOCAL SERVICE, Administrators: full; Interactive Users: read/write.
inline constexpr wchar_t kMappingSddl[] =
    L"D:(A;;GA;;;SY)(A;;GA;;;LS)(A;;GA;;;BA)(A;;GRGW;;;IU)";

// Output format of the camera.
inline constexpr int kOutWidth = 640;
inline constexpr int kOutHeight = 480;
inline constexpr int kOutFps = 30;

// Largest NV12 frame the app may push.
inline constexpr int kMaxWidth = 1280;
inline constexpr int kMaxHeight = 720;
inline constexpr size_t kMaxFrameBytes = size_t(kMaxWidth) * kMaxHeight * 3 / 2;

inline constexpr uint32_t kMagic = 0x4D435257;  // "WRCM"
inline constexpr uint32_t kVersion = 1;
inline constexpr int kStaleMs = 500;  // no fresh frame for this long -> placeholder

// Seqlock: the writer makes `seq` odd, copies, makes it even again. Readers
// copy, then retry if `seq` was odd or changed. All header fields are accessed
// with interlocked/volatile semantics.
struct SharedFrame {
  uint32_t magic;            // 0
  uint32_t version;          // 4
  volatile int32_t width;    // 8
  volatile int32_t height;   // 12
  volatile int32_t seq;      // 16
  volatile int32_t consumers;  // 20  set by the DLL while a stream is started
  volatile int64_t lastQpc;  // 24  QueryPerformanceCounter of the last frame
  volatile int64_t lastRequestTick;  // 32  GetTickCount64 of the last sample an app asked for
  volatile int32_t liveSeq;  // 40  counts pictures that are new (not a repeat, not black)
  uint8_t reserved[20];      // 44
  uint8_t data[kMaxFrameBytes];  // 64  NV12: Y plane then interleaved UV
};
static_assert(offsetof(SharedFrame, lastQpc) == 24);
static_assert(offsetof(SharedFrame, lastRequestTick) == 32);
static_assert(offsetof(SharedFrame, data) == 64);

inline constexpr size_t kMappingSize = sizeof(SharedFrame);

}  // namespace vcam

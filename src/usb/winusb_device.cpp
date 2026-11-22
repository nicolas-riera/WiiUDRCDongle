#include "usb/winusb_device.h"

#include <format>

namespace usb {

std::unique_ptr<WinUsbDevice> WinUsbDevice::Open(const std::wstring& path, std::wstring* error) {
  std::unique_ptr<WinUsbDevice> d(new WinUsbDevice());
  d->file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
  if (d->file_ == INVALID_HANDLE_VALUE) {
    if (error) *error = std::format(L"CreateFile: erreur {}", GetLastError());
    return nullptr;
  }
  if (!WinUsb_Initialize(d->file_, &d->wu_)) {
    if (error) *error = std::format(L"WinUsb_Initialize: erreur {}", GetLastError());
    return nullptr;
  }

  ULONG got = 0;
  WinUsb_GetDescriptor(d->wu_, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, (PUCHAR)&d->devDesc_, sizeof(d->devDesc_), &got);
  UCHAR speed = 0;
  ULONG len = sizeof(speed);
  if (WinUsb_QueryDeviceInformation(d->wu_, DEVICE_SPEED, &len, &speed)) d->highSpeed_ = speed >= HighSpeed;

  if (WinUsb_QueryInterfaceSettings(d->wu_, 0, &d->ifDesc_)) {
    for (UCHAR i = 0; i < d->ifDesc_.bNumEndpoints; ++i) {
      WINUSB_PIPE_INFORMATION pi{};
      if (WinUsb_QueryPipe(d->wu_, 0, i, &pi)) d->pipes_.push_back({pi.PipeId, pi.PipeType, pi.MaximumPacketSize});
    }
  }
  return d;
}

WinUsbDevice::~WinUsbDevice() {
  if (wu_) WinUsb_Free(wu_);
  if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
}

std::wstring WinUsbDevice::StringDescriptor(uint8_t index) {
  if (!index) return {};
  BYTE buf[256];
  ULONG got = 0;
  if (!WinUsb_GetDescriptor(wu_, USB_STRING_DESCRIPTOR_TYPE, index, 0x0409, buf, sizeof(buf), &got) || got < 2)
    return {};
  return std::wstring((const wchar_t*)(buf + 2), (got - 2) / 2);
}

uint8_t WinUsbDevice::FindPipe(bool in, USBD_PIPE_TYPE type) const {
  for (const auto& p : pipes_)
    if (((p.address & 0x80) != 0) == in && p.type == type) return p.address;
  return 0;
}

DWORD WinUsbDevice::Transfer(bool in, uint8_t ep, void* data, uint32_t len, uint32_t* transferred,
                             uint32_t timeoutMs) {
  // One event per calling thread: reads and writes may run concurrently.
  struct ThreadEvent {
    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~ThreadEvent() { CloseHandle(h); }
  };
  thread_local ThreadEvent ev;
  OVERLAPPED ov{};
  ov.hEvent = ev.h;
  ResetEvent(ev.h);
  ULONG done = 0;
  BOOL ok = in ? WinUsb_ReadPipe(wu_, ep, (PUCHAR)data, len, nullptr, &ov)
               : WinUsb_WritePipe(wu_, ep, (PUCHAR)data, len, nullptr, &ov);
  DWORD err = ok ? 0 : GetLastError();
  if (!ok && err != ERROR_IO_PENDING) return err;
  if (WaitForSingleObject(ev.h, timeoutMs) == WAIT_TIMEOUT) {
    WinUsb_AbortPipe(wu_, ep);
    WinUsb_GetOverlappedResult(wu_, &ov, &done, TRUE);
    return ERROR_TIMEOUT;
  }
  err = WinUsb_GetOverlappedResult(wu_, &ov, &done, FALSE) ? 0 : GetLastError();
  if (transferred) *transferred = done;
  return err;
}

DWORD WinUsbDevice::Write(uint8_t ep, const void* data, uint32_t len, uint32_t timeoutMs) {
  return Transfer(false, ep, const_cast<void*>(data), len, nullptr, timeoutMs);
}

DWORD WinUsbDevice::Read(uint8_t ep, void* data, uint32_t len, uint32_t* transferred, uint32_t timeoutMs) {
  return Transfer(true, ep, data, len, transferred, timeoutMs);
}

DWORD WinUsbDevice::ReadAsync(uint8_t ep, void* data, uint32_t len, OVERLAPPED* ov) {
  ResetEvent(ov->hEvent);
  if (WinUsb_ReadPipe(wu_, ep, (PUCHAR)data, len, nullptr, ov)) return 0;
  return GetLastError();
}

DWORD WinUsbDevice::WriteAsync(uint8_t ep, const void* data, uint32_t len, OVERLAPPED* ov) {
  ResetEvent(ov->hEvent);
  if (WinUsb_WritePipe(wu_, ep, (PUCHAR)data, len, nullptr, ov)) return 0;
  return GetLastError();
}

DWORD WinUsbDevice::GetResult(OVERLAPPED* ov, uint32_t* transferred, bool wait) {
  ULONG done = 0;
  DWORD err = WinUsb_GetOverlappedResult(wu_, ov, &done, wait ? TRUE : FALSE) ? 0 : GetLastError();
  if (transferred) *transferred = done;
  return err;
}

DWORD WinUsbDevice::SetPipePolicyBool(uint8_t ep, ULONG policy, bool value) {
  UCHAR v = value ? 1 : 0;
  return WinUsb_SetPipePolicy(wu_, ep, policy, sizeof(v), &v) ? 0 : GetLastError();
}

DWORD WinUsbDevice::AbortPipe(uint8_t ep) { return WinUsb_AbortPipe(wu_, ep) ? 0 : GetLastError(); }
DWORD WinUsbDevice::FlushPipe(uint8_t ep) { return WinUsb_FlushPipe(wu_, ep) ? 0 : GetLastError(); }

}  // namespace usb

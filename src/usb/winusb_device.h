#pragma once
// Thin wrapper over the WinUSB API (winusb.dll): opens a device bound to the
// WinUSB driver and does bulk transfers with overlapped I/O.
#include <windows.h>
#include <winusb.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace usb {

class WinUsbDevice {
 public:
  struct Pipe {
    uint8_t address;       // bit 7 = IN
    USBD_PIPE_TYPE type;
    uint16_t maxPacket;
  };

  static std::unique_ptr<WinUsbDevice> Open(const std::wstring& path, std::wstring* error);
  ~WinUsbDevice();
  WinUsbDevice(const WinUsbDevice&) = delete;
  WinUsbDevice& operator=(const WinUsbDevice&) = delete;

  const USB_DEVICE_DESCRIPTOR& deviceDescriptor() const { return devDesc_; }
  const USB_INTERFACE_DESCRIPTOR& interfaceDescriptor() const { return ifDesc_; }
  const std::vector<Pipe>& pipes() const { return pipes_; }
  bool highSpeed() const { return highSpeed_; }
  std::wstring StringDescriptor(uint8_t index);

  // First pipe of the given direction and type, or 0.
  uint8_t FindPipe(bool in, USBD_PIPE_TYPE type) const;

  // Blocking (with timeout) transfers. Return Win32 error code, 0 on success.
  DWORD Write(uint8_t ep, const void* data, uint32_t len, uint32_t timeoutMs);
  DWORD Read(uint8_t ep, void* data, uint32_t len, uint32_t* transferred, uint32_t timeoutMs);
  // Asynchronous read: returns 0 or ERROR_IO_PENDING; completion via ov->hEvent.
  DWORD ReadAsync(uint8_t ep, void* data, uint32_t len, OVERLAPPED* ov);
  // Returns 0 or ERROR_IO_PENDING when the transfer is queued.
  DWORD WriteAsync(uint8_t ep, const void* data, uint32_t len, OVERLAPPED* ov);
  DWORD GetResult(OVERLAPPED* ov, uint32_t* transferred, bool wait);

  DWORD SetPipePolicyBool(uint8_t ep, ULONG policy, bool value);
  DWORD AbortPipe(uint8_t ep);
  DWORD FlushPipe(uint8_t ep);

  HANDLE fileHandle() const { return file_; }
  WINUSB_INTERFACE_HANDLE handle() const { return wu_; }

 private:
  WinUsbDevice() = default;
  DWORD Transfer(bool in, uint8_t ep, void* data, uint32_t len, uint32_t* transferred, uint32_t timeoutMs);

  HANDLE file_ = INVALID_HANDLE_VALUE;
  WINUSB_INTERFACE_HANDLE wu_ = nullptr;
  USB_DEVICE_DESCRIPTOR devDesc_{};
  USB_INTERFACE_DESCRIPTOR ifDesc_{};
  std::vector<Pipe> pipes_;
  bool highSpeed_ = false;
};

}  // namespace usb

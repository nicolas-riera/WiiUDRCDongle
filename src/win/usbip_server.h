#pragma once
// Minimal USB/IP server (protocol v1.1.1, see Linux Documentation/usb/
// usbip_protocol.rst) exporting ONE emulated USB device on localhost, so the
// usbip-win2 client driver (WHLK-signed) can plug it into Windows as if it
// were real hardware. Written from the protocol specification.
#include <winsock2.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace win {

// The emulated device. Called from the server's network thread.
class UsbDevice {
 public:
  virtual ~UsbDevice() = default;
  struct Info {
    uint16_t vid, pid, bcdDevice;
    uint8_t cls, subCls, proto, numInterfaces;
    uint8_t ifClass, ifSubClass, ifProto;  // first interface
  };
  virtual Info info() const = 0;
  // Control transfer on EP0. Return false to stall. For IN, fill `in`.
  virtual bool Control(const uint8_t setup[8], const std::vector<uint8_t>& out, std::vector<uint8_t>& in) = 0;
  // Interrupt/bulk OUT data on endpoint `ep`.
  virtual void Out(uint8_t ep, const uint8_t* data, size_t len) = 0;
};

class UsbIpServer {
 public:
  explicit UsbIpServer(UsbDevice& dev, uint16_t port = 3241, std::string busId = "1-1");
  ~UsbIpServer();

  bool Start();  // listen on 127.0.0.1:port
  void Stop();   // closes everything (the client sees an unplug)
  bool attached() const { return attached_; }
  uint16_t port() const { return port_; }
  const std::string& busId() const { return busId_; }

  // Completes one pending IN transfer on `ep` with `data` (queued if none is
  // pending). Thread-safe.
  void SendIn(uint8_t ep, std::vector<uint8_t> data);
  // Number of IN transfers waiting on `ep` (for pacing).
  size_t PendingIn(uint8_t ep);

  std::function<void(bool attached)> onAttach;

 private:
  struct Urb {
    uint32_t seq;
    uint32_t len;
  };
  void AcceptLoop();
  void Serve(SOCKET s);
  bool RecvAll(SOCKET s, void* buf, size_t n);
  bool SendAll(const void* buf, size_t n);
  void ReplySubmit(uint32_t seq, int32_t status, const uint8_t* data, size_t len);

  UsbDevice& dev_;
  uint16_t port_;
  std::string busId_;
  SOCKET listen_ = INVALID_SOCKET;
  SOCKET conn_ = INVALID_SOCKET;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> attached_{false};
  std::mutex sendMutex_;
  std::mutex inMutex_;
  std::deque<Urb> pendingIn_[16];
  std::deque<std::vector<uint8_t>> queuedIn_[16];
};

}  // namespace win

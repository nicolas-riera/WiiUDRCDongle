#pragma once
// Single-threaded task queue with timers. The thread sleeps on a condition
// variable until the next task or deadline: no polling, no busy wait.
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace core {

class EventLoop {
 public:
  using Clock = std::chrono::steady_clock;
  using Task = std::function<void()>;
  using TimerId = uint64_t;

  EventLoop() = default;
  ~EventLoop() { Stop(); }

  void Start(const wchar_t* name = L"event-loop") {
    std::lock_guard l(m_);
    if (thread_.joinable()) return;
    stop_ = false;
    thread_ = std::thread([this, name] { Run(name); });
  }

  void Stop() {
    {
      std::lock_guard l(m_);
      stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable() && std::this_thread::get_id() != thread_.get_id()) thread_.join();
  }

  void Post(Task t) {
    {
      std::lock_guard l(m_);
      tasks_.push_back(std::move(t));
    }
    cv_.notify_one();
  }

  TimerId After(std::chrono::milliseconds d, Task t) {
    std::lock_guard l(m_);
    TimerId id = ++nextId_;
    timers_.emplace(Clock::now() + d, Timer{id, std::move(t)});
    cv_.notify_one();
    return id;
  }

  void Cancel(TimerId id) {
    if (!id) return;
    std::lock_guard l(m_);
    for (auto it = timers_.begin(); it != timers_.end(); ++it)
      if (it->second.id == id) {
        timers_.erase(it);
        return;
      }
  }

  bool InLoop() const { return std::this_thread::get_id() == thread_.get_id(); }

 private:
  struct Timer {
    TimerId id;
    Task task;
  };

  void Run(const wchar_t* name) {
    SetThreadDescriptionCompat(name);
    std::unique_lock l(m_);
    while (!stop_) {
      if (!tasks_.empty()) {
        auto batch = std::move(tasks_);
        tasks_.clear();
        l.unlock();
        for (auto& t : batch) t();
        l.lock();
        continue;
      }
      if (!timers_.empty() && timers_.begin()->first <= Clock::now()) {
        auto t = std::move(timers_.begin()->second.task);
        timers_.erase(timers_.begin());
        l.unlock();
        t();
        l.lock();
        continue;
      }
      if (timers_.empty())
        cv_.wait(l);
      else
        cv_.wait_until(l, timers_.begin()->first);
    }
  }

  static void SetThreadDescriptionCompat(const wchar_t* name);

  std::mutex m_;
  std::condition_variable cv_;
  std::vector<Task> tasks_;
  std::multimap<Clock::time_point, Timer> timers_;
  TimerId nextId_ = 0;
  bool stop_ = false;
  std::thread thread_;
};

}  // namespace core

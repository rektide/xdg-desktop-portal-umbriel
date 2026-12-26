#include "loop/loop.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <print>
#include <stdexcept>
#include <string>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace xdpu {

  namespace {

    constexpr int kMaxEpollEvents = 32;

    void closeFd(int fd) {
      if (fd >= 0) {
        while (::close(fd) < 0 && errno == EINTR) {
        }
      }
    }

  } // namespace

  struct Loop::Impl {
    struct FdEntry {
      int fd = -1;
      uint32_t events = 0;
      FdCallback callback;
    };

    struct TimerEntry {
      int fd = -1;
      TimerCallback callback;
    };

    int epollFd = -1;
    int deferFd = -1;
    int deferFdId = 0;
    int nextId = 1;
    bool running = false;
    bool destroying = false;
    std::atomic<bool> deferNeedsPoll{false};
    std::mutex deferMutex;
    std::vector<DeferredCallback> deferred;
    std::map<int, FdEntry> fds;
    std::map<int, TimerEntry> timers;

    int allocateId() { return nextId++; }

    bool hasDeferred() {
      std::scoped_lock lock(deferMutex);
      return !deferred.empty();
    }

    void drainDeferred() {
      if (deferFd >= 0) {
        uint64_t value = 0;
        while (::read(deferFd, &value, sizeof(value)) < 0) {
          if (errno == EINTR) {
            continue;
          }
          if (errno != EAGAIN && errno != EWOULDBLOCK) {
            std::println(stderr, "loop: eventfd read failed: {}", std::strerror(errno));
          }
          break;
        }
      }

      std::vector<DeferredCallback> pending;
      {
        std::scoped_lock lock(deferMutex);
        pending.swap(deferred);
        deferNeedsPoll.store(false, std::memory_order_relaxed);
      }

      for (auto& cb : pending) {
        if (cb) {
          cb();
        }
      }
    }
  };

  Loop::Loop() : m_impl(std::make_unique<Impl>()) {
    m_impl->epollFd = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_impl->epollFd < 0) {
      throw std::runtime_error(std::string("epoll_create1 failed: ") + std::strerror(errno));
    }

    m_impl->deferFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (m_impl->deferFd < 0) {
      std::println(stderr, "loop: eventfd failed: {}", std::strerror(errno));
    } else {
      m_impl->deferFdId = addFd(m_impl->deferFd, EPOLLIN, [this](uint32_t) { m_impl->drainDeferred(); });
      if (m_impl->deferFdId == 0) {
        closeFd(m_impl->deferFd);
        m_impl->deferFd = -1;
      }
    }
  }

  Loop::~Loop() {
    while (m_impl->hasDeferred()) {
      m_impl->drainDeferred();
    }
    {
      std::scoped_lock lock(m_impl->deferMutex);
      m_impl->destroying = true;
    }
    auto timers = std::move(m_impl->timers);
    m_impl->timers.clear();
    auto fds = std::move(m_impl->fds);
    m_impl->fds.clear();
    for (const auto& [id, timer] : timers) {
      (void)id;
      closeFd(timer.fd);
    }
    timers.clear();
    fds.clear();
    closeFd(m_impl->deferFd);
    m_impl->deferFd = -1;
    closeFd(m_impl->epollFd);
    m_impl->epollFd = -1;
  }

  int Loop::addFd(int fd, uint32_t events, FdCallback cb) {
    if (fd < 0 || !cb) {
      return 0;
    }

    const int id = m_impl->allocateId();
    epoll_event event{};
    event.events = events;
    event.data.u64 = static_cast<uint64_t>(id);

    if (::epoll_ctl(m_impl->epollFd, EPOLL_CTL_ADD, fd, &event) < 0) {
      std::println(stderr, "loop: epoll_ctl ADD failed for fd {}: {}", fd, std::strerror(errno));
      return 0;
    }

    m_impl->fds.emplace(id, Impl::FdEntry{fd, events, std::move(cb)});
    return id;
  }

  void Loop::updateFd(int id, uint32_t events) {
    auto it = m_impl->fds.find(id);
    if (it == m_impl->fds.end()) {
      return;
    }

    epoll_event event{};
    event.events = events;
    event.data.u64 = static_cast<uint64_t>(id);

    if (::epoll_ctl(m_impl->epollFd, EPOLL_CTL_MOD, it->second.fd, &event) < 0) {
      std::println(stderr, "loop: epoll_ctl MOD failed for fd {}: {}", it->second.fd, std::strerror(errno));
      return;
    }

    it->second.events = events;
  }

  void Loop::removeFd(int id) {
    auto it = m_impl->fds.find(id);
    if (it == m_impl->fds.end()) {
      return;
    }

    if (::epoll_ctl(m_impl->epollFd, EPOLL_CTL_DEL, it->second.fd, nullptr) < 0 && errno != EBADF && errno != ENOENT) {
      std::println(stderr, "loop: epoll_ctl DEL failed for fd {}: {}", it->second.fd, std::strerror(errno));
    }

    m_impl->fds.erase(it);
  }

  int Loop::addTimer(int timeoutMs, TimerCallback cb) {
    if (!cb) {
      return 0;
    }

    const int timerFd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timerFd < 0) {
      std::println(stderr, "loop: timerfd_create failed: {}", std::strerror(errno));
      return 0;
    }

    itimerspec spec{};
    if (timeoutMs <= 0) {
      spec.it_value.tv_nsec = 1;
    } else {
      spec.it_value.tv_sec = timeoutMs / 1000;
      spec.it_value.tv_nsec = static_cast<long>(timeoutMs % 1000) * 1000 * 1000;
    }

    if (::timerfd_settime(timerFd, 0, &spec, nullptr) < 0) {
      std::println(stderr, "loop: timerfd_settime failed: {}", std::strerror(errno));
      closeFd(timerFd);
      return 0;
    }

    const int id = m_impl->allocateId();
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.u64 = static_cast<uint64_t>(id);

    if (::epoll_ctl(m_impl->epollFd, EPOLL_CTL_ADD, timerFd, &event) < 0) {
      std::println(stderr, "loop: epoll_ctl ADD failed for timerfd {}: {}", timerFd, std::strerror(errno));
      closeFd(timerFd);
      return 0;
    }

    m_impl->timers.emplace(id, Impl::TimerEntry{timerFd, std::move(cb)});
    m_impl->fds.emplace(
        id, Impl::FdEntry{timerFd, EPOLLIN, [this, id, timerFd](uint32_t) {
                            uint64_t expirations = 0;
                            while (::read(timerFd, &expirations, sizeof(expirations)) < 0) {
                              if (errno == EINTR) {
                                continue;
                              }
                              if (errno != EAGAIN && errno != EWOULDBLOCK) {
                                std::println(stderr, "loop: timerfd read failed: {}", std::strerror(errno));
                              }
                              break;
                            }

                            auto timerIt = m_impl->timers.find(id);
                            if (timerIt == m_impl->timers.end()) {
                              return;
                            }

                            auto callback = std::move(timerIt->second.callback);
                            if (callback) {
                              callback();
                            }
                            removeTimer(id);
                          }}
    );
    return id;
  }

  void Loop::removeTimer(int id) {
    auto timerIt = m_impl->timers.find(id);
    if (timerIt == m_impl->timers.end()) {
      removeFd(id);
      return;
    }

    const int timerFd = timerIt->second.fd;
    m_impl->timers.erase(timerIt);
    removeFd(id);
    closeFd(timerFd);
  }

  void Loop::defer(DeferredCallback cb) {
    if (!cb) {
      return;
    }

    int wakeFd = -1;
    DeferredCallback inlineCb;
    {
      std::scoped_lock lock(m_impl->deferMutex);
      if (m_impl->destroying) {
        inlineCb = std::move(cb);
      } else {
        m_impl->deferred.push_back(std::move(cb));
        wakeFd = m_impl->deferFd;
      }
    }

    if (inlineCb) {
      inlineCb();
      return;
    }

    if (wakeFd < 0) {
      m_impl->deferNeedsPoll.store(true, std::memory_order_release);
      return;
    }

    const uint64_t one = 1;
    while (::write(wakeFd, &one, sizeof(one)) < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      std::println(stderr, "loop: eventfd write failed: {}", std::strerror(errno));
      m_impl->deferNeedsPoll.store(true, std::memory_order_release);
      break;
    }
  }

  void Loop::run() {
    m_impl->running = true;

    while (m_impl->running) {
      const bool fallbackPending =
          (m_impl->deferFd < 0 || m_impl->deferNeedsPoll.load(std::memory_order_acquire)) && m_impl->hasDeferred();
      epoll_event events[kMaxEpollEvents]{};
      const int count = ::epoll_wait(m_impl->epollFd, events, kMaxEpollEvents, fallbackPending ? 0 : -1);
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        std::println(stderr, "loop: epoll_wait failed: {}", std::strerror(errno));
        break;
      }

      for (int i = 0; i < count && m_impl->running; ++i) {
        const int id = static_cast<int>(events[i].data.u64);
        auto it = m_impl->fds.find(id);
        if (it == m_impl->fds.end()) {
          continue;
        }

        auto callback = it->second.callback;
        if (callback) {
          callback(events[i].events);
        }
      }

      if (fallbackPending && m_impl->running) {
        m_impl->drainDeferred();
      }
    }

    m_impl->running = false;
  }

  void Loop::quit() { m_impl->running = false; }

} // namespace xdpu

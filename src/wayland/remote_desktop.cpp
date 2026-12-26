#include "wayland/remote_desktop.h"

#include <cmath>
#include <map>
#include <optional>
#include <umbriel-remote-desktop-v1-client-protocol.h>
#include <utility>
#include <wayland-client.h>

namespace xdpu {

  namespace {

    constexpr uint32_t kReasonTransport = UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT;
    constexpr double kMaxWlFixed = 8000000.0;

    std::optional<wl_fixed_t> toWlFixed(double value) {
      if (!std::isfinite(value) || std::fabs(value) > kMaxWlFixed) {
        return std::nullopt;
      }
      return wl_fixed_from_double(value);
    }

  } // namespace

  struct WaylandRemoteDesktopBridge::Impl : public std::enable_shared_from_this<Impl> {
    struct SessionState : public std::enable_shared_from_this<SessionState> {
      std::weak_ptr<Impl> owner;
      uint64_t id = 0;
      umbriel_remote_desktop_session_v1* proxy = nullptr;
      RemoteDesktopSessionEvents events;
      bool destroyed = false;

      SessionState(const std::shared_ptr<Impl>& owner, uint64_t id) : owner(owner), id(id) {}

      void destroy() {
        if (destroyed) {
          return;
        }
        const auto keepAlive = shared_from_this();
        destroyed = true;
        events = {};
        auto* doomed = std::exchange(proxy, nullptr);
        if (const auto bridge = owner.lock()) {
          bridge->sessions.erase(id);
          if (doomed != nullptr) {
            umbriel_remote_desktop_session_v1_destroy(doomed);
            bridge->wayland.flush();
          }
        } else if (doomed != nullptr) {
          umbriel_remote_desktop_session_v1_destroy(doomed);
        }
      }

      void closeFromTransport() {
        if (destroyed) {
          return;
        }
        const auto keepAlive = shared_from_this();
        auto onClosed = std::move(events.onClosed);
        destroy();
        if (onClosed) {
          onClosed(kReasonTransport);
        }
      }

      static std::shared_ptr<SessionState> fromData(void* data) {
        return static_cast<SessionState*>(data)->shared_from_this();
      }

      static const umbriel_remote_desktop_session_v1_listener kListener;
    };

    class SessionHandle : public RemoteDesktopBridgeSession {
    public:
      explicit SessionHandle(std::shared_ptr<SessionState> state) : m_state(std::move(state)) {}

      ~SessionHandle() override { m_state->destroy(); }

      void setEvents(RemoteDesktopSessionEvents events) override {
        if (m_state->destroyed) {
          return;
        }
        m_state->events = std::move(events);
      }

      void setPersistence(uint32_t persistMode, std::string_view credential, std::string_view appInstance) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        const std::string credCopy(credential);
        const std::string instCopy(appInstance);
        umbriel_remote_desktop_session_v1_set_persistence(
            m_state->proxy, persistMode, credCopy.c_str(), instCopy.c_str()
        );
        bridge->wayland.flush();
      }

      void addMonitor(const RemoteDesktopMonitor& monitor) override {
        const auto bridge = readyBridge();
        if (!bridge || monitor.output == nullptr) {
          return;
        }
        umbriel_remote_desktop_session_v1_add_monitor(
            m_state->proxy, monitor.output, monitor.mappingId.c_str(), monitor.x, monitor.y, monitor.width,
            monitor.height
        );
        bridge->wayland.flush();
      }

      void prepare(uint32_t serial, std::string_view application, uint32_t devices) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        const std::string appCopy(application);
        umbriel_remote_desktop_session_v1_prepare(m_state->proxy, serial, appCopy.c_str(), devices);
        bridge->wayland.flush();
      }

      void commit(uint32_t serial) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_commit(m_state->proxy, serial);
        bridge->wayland.flush();
      }

      void connectEis(uint32_t serial) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_connect_eis(m_state->proxy, serial);
        bridge->wayland.flush();
      }

      void notifyMotion(double dx, double dy) override {
        const auto bridge = readyBridge();
        const auto fixedDx = toWlFixed(dx);
        const auto fixedDy = toWlFixed(dy);
        if (!bridge || !fixedDx || !fixedDy) {
          return;
        }
        umbriel_remote_desktop_session_v1_motion(m_state->proxy, *fixedDx, *fixedDy);
        bridge->wayland.flush();
      }

      void notifyMotionAbsolute(uint32_t monitorIndex, double x, double y) override {
        const auto bridge = readyBridge();
        const auto fixedX = toWlFixed(x);
        const auto fixedY = toWlFixed(y);
        if (!bridge || !fixedX || !fixedY) {
          return;
        }
        umbriel_remote_desktop_session_v1_motion_absolute(m_state->proxy, monitorIndex, *fixedX, *fixedY);
        bridge->wayland.flush();
      }

      void notifyButton(uint32_t code, uint32_t state) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_button(m_state->proxy, code, state);
        bridge->wayland.flush();
      }

      void notifyAxis(double dx, double dy, bool finish) override {
        const auto bridge = readyBridge();
        const auto fixedDx = toWlFixed(dx);
        const auto fixedDy = toWlFixed(dy);
        if (!bridge || !fixedDx || !fixedDy) {
          return;
        }
        umbriel_remote_desktop_session_v1_axis(m_state->proxy, *fixedDx, *fixedDy, finish ? 1U : 0U);
        bridge->wayland.flush();
      }

      void notifyAxisDiscrete(uint32_t axis, int32_t steps) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_axis_discrete(m_state->proxy, axis, steps);
        bridge->wayland.flush();
      }

      void notifyKeycode(uint32_t code, uint32_t state) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_keycode(m_state->proxy, code, state);
        bridge->wayland.flush();
      }

      void notifyKeysym(uint32_t symbol, uint32_t state) override {
        const auto bridge = readyBridge();
        if (!bridge) {
          return;
        }
        umbriel_remote_desktop_session_v1_keysym(m_state->proxy, symbol, state);
        bridge->wayland.flush();
      }

      void destroy() override { m_state->destroy(); }

    private:
      std::shared_ptr<Impl> readyBridge() const {
        if (m_state->destroyed || m_state->proxy == nullptr) {
          return nullptr;
        }
        auto bridge = m_state->owner.lock();
        if (!bridge || bridge->stopping || !bridge->wayland.connected()) {
          return nullptr;
        }
        return bridge;
      }

      std::shared_ptr<SessionState> m_state;
    };

    WaylandContext& wayland;
    uint64_t nextSessionId = 1;
    bool stopping = false;
    std::map<uint64_t, std::shared_ptr<SessionState>> sessions;

    explicit Impl(WaylandContext& wayland) : wayland(wayland) {}

    void handleUnavailable() {
      const auto snapshot = sessions;
      for (const auto& [id, session] : snapshot) {
        (void)id;
        session->closeFromTransport();
      }
    }

    void shutdown() {
      if (stopping) {
        return;
      }
      stopping = true;
      wayland.setRemoteDesktopUnavailableHandler({});
      const auto snapshot = sessions;
      for (const auto& [id, session] : snapshot) {
        (void)id;
        session->destroy();
      }
      sessions.clear();
    }
  };

  const umbriel_remote_desktop_session_v1_listener WaylandRemoteDesktopBridge::Impl::SessionState::kListener{
      .prepared =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t status, uint32_t devices) {
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onPrepared) {
              callback(serial, status, devices);
            }
          },
      .grant =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t persistMode,
             const char* credential) {
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onGrant) {
              callback(serial, persistMode, credential != nullptr ? std::string{credential} : std::string{});
            }
          },
      .started =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t status, uint32_t devices) {
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onStarted) {
              callback(serial, status, devices);
            }
          },
      .eis_fd =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, int32_t fd) {
            // Immediately adopt FD ownership via RAII so stale/cancelled callbacks never leak.
            sdbus::UnixFd unixFd{fd, sdbus::adopt_fd};
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onEisFd) {
              callback(serial, std::move(unixFd));
            }
          },
      .failed =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t serial, uint32_t reason) {
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onFailed) {
              callback(serial, reason);
            }
          },
      .closed =
          [](void* data, umbriel_remote_desktop_session_v1*, uint32_t reason) {
            const auto self = fromData(data);
            if (self->destroyed) {
              return;
            }
            if (const auto callback = self->events.onClosed) {
              callback(reason);
            }
          },
  };

  WaylandRemoteDesktopBridge::WaylandRemoteDesktopBridge(WaylandContext& wayland)
      : m_impl(std::make_shared<Impl>(wayland)) {
    std::weak_ptr<Impl> weak = m_impl;
    wayland.setRemoteDesktopUnavailableHandler([weak] {
      if (const auto self = weak.lock()) {
        self->handleUnavailable();
      }
    });
  }

  WaylandRemoteDesktopBridge::~WaylandRemoteDesktopBridge() { m_impl->shutdown(); }

  bool WaylandRemoteDesktopBridge::available() const { return !m_impl->stopping && m_impl->wayland.hasRemoteDesktop(); }

  std::shared_ptr<RemoteDesktopBridgeSession> WaylandRemoteDesktopBridge::createSession() {
    if (!available()) {
      return nullptr;
    }
    auto* manager = m_impl->wayland.remoteDesktopManager();
    if (manager == nullptr) {
      return nullptr;
    }

    auto state = std::make_shared<Impl::SessionState>(m_impl, m_impl->nextSessionId++);
    state->proxy = umbriel_remote_desktop_manager_v1_create_session(manager);
    if (state->proxy == nullptr) {
      return nullptr;
    }
    umbriel_remote_desktop_session_v1_add_listener(state->proxy, &Impl::SessionState::kListener, state.get());
    m_impl->sessions.emplace(state->id, state);
    m_impl->wayland.flush();
    if (state->destroyed || !available()) {
      state->destroy();
      return nullptr;
    }
    return std::make_shared<Impl::SessionHandle>(std::move(state));
  }

  void WaylandRemoteDesktopBridge::expireScope(std::string_view appInstance) {
    if (!available() || appInstance.empty()) {
      return;
    }
    auto* manager = m_impl->wayland.remoteDesktopManager();
    if (manager == nullptr) {
      return;
    }
    const std::string instanceCopy(appInstance);
    umbriel_remote_desktop_manager_v1_expire_scope(manager, instanceCopy.c_str());
    m_impl->wayland.flush();
  }

  std::optional<ResolvedOutput> WaylandRemoteDesktopBridge::resolveOutput(std::string_view name) const {
    return m_impl->wayland.resolveOutput(name);
  }

} // namespace xdpu

#pragma once

#include "wayland/wayland.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <string_view>

struct wl_output;

namespace xdpu {

  struct RemoteDesktopMonitor {
    wl_output* output = nullptr;
    uint64_t generation = 0;
    std::string mappingId;
    int32_t x = 0;
    int32_t y = 0;
    uint32_t width = 0;
    uint32_t height = 0;
  };

  struct RemoteDesktopSessionEvents {
    std::function<void(uint32_t serial, uint32_t status, uint32_t devices)> onPrepared;
    std::function<void(uint32_t serial, uint32_t persistMode, std::string credential)> onGrant;
    std::function<void(uint32_t serial, uint32_t status, uint32_t devices)> onStarted;
    std::function<void(uint32_t serial, sdbus::UnixFd fd)> onEisFd;
    std::function<void(uint32_t serial, uint32_t reason)> onFailed;
    std::function<void(uint32_t reason)> onClosed;
  };

  class RemoteDesktopBridgeSession {
  public:
    virtual ~RemoteDesktopBridgeSession() = default;

    virtual void setEvents(RemoteDesktopSessionEvents events) = 0;
    virtual void setPersistence(uint32_t persistMode, std::string_view credential, std::string_view appInstance) = 0;
    virtual void addMonitor(const RemoteDesktopMonitor& monitor) = 0;
    virtual void prepare(uint32_t serial, std::string_view application, uint32_t devices) = 0;
    virtual void commit(uint32_t serial) = 0;
    virtual void connectEis(uint32_t serial) = 0;

    // Notify hooks wired to D-Bus Notify* delivery in Step P3.
    virtual void notifyMotion(double dx, double dy) = 0;
    virtual void notifyMotionAbsolute(uint32_t monitorIndex, double x, double y) = 0;
    virtual void notifyButton(uint32_t code, uint32_t state) = 0;
    virtual void notifyAxis(double dx, double dy, bool finish) = 0;
    virtual void notifyAxisDiscrete(uint32_t axis, int32_t steps) = 0;
    virtual void notifyKeycode(uint32_t code, uint32_t state) = 0;
    virtual void notifyKeysym(uint32_t symbol, uint32_t state) = 0;

    virtual void destroy() = 0;
  };

  class RemoteDesktopBridge {
  public:
    virtual ~RemoteDesktopBridge() = default;

    virtual bool available() const = 0;
    [[nodiscard]] virtual std::shared_ptr<RemoteDesktopBridgeSession> createSession() = 0;
    virtual void expireScope(std::string_view appInstance) = 0;
    virtual std::optional<ResolvedOutput> resolveOutput(std::string_view name) const = 0;
  };

  class WaylandRemoteDesktopBridge : public RemoteDesktopBridge {
  public:
    explicit WaylandRemoteDesktopBridge(WaylandContext& wayland);
    ~WaylandRemoteDesktopBridge() override;

    WaylandRemoteDesktopBridge(const WaylandRemoteDesktopBridge&) = delete;
    WaylandRemoteDesktopBridge& operator=(const WaylandRemoteDesktopBridge&) = delete;
    WaylandRemoteDesktopBridge(WaylandRemoteDesktopBridge&&) = delete;
    WaylandRemoteDesktopBridge& operator=(WaylandRemoteDesktopBridge&&) = delete;

    bool available() const override;
    [[nodiscard]] std::shared_ptr<RemoteDesktopBridgeSession> createSession() override;
    void expireScope(std::string_view appInstance) override;
    std::optional<ResolvedOutput> resolveOutput(std::string_view name) const override;

  private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
  };

} // namespace xdpu

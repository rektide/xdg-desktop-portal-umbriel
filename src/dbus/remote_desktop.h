#pragma once

#include "dbus/screencast.h"
#include "dbus/session.h"
#include "wayland/remote_desktop.h"

#include <functional>
#include <memory>
#include <vector>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class Loop;

  // Optional test/override hooks for video selection, capture preparation, and bridge reply timeouts.
  // Any unset hook delegates directly to ScreenCastPortal / Session.
  struct RemoteDesktopHooks {
    std::function<std::shared_ptr<CancellableOperation>(const ChooserPolicy&, ScreenCastPortal::ChooserCallback)>
        chooseSources;
    std::function<std::shared_ptr<CancellableOperation>(
        const std::shared_ptr<Session>&, std::vector<Session::Selection>, Session::DynamicMode,
        ScreenCastPortal::StreamPrepareCallback
    )>
        prepareStreams;
    std::function<bool(const Session&)> streamsReady;
    std::function<bool(const Session&)> streamsFailed;
    std::function<std::vector<Session::StreamResult>(const Session&)> streamResults;
    std::function<std::vector<ScreenCastPortal::EncodedStream>(const Session&)> encodeStreams;
    int bridgeTimeoutMs = 5000;
  };

  class RemoteDesktopPortal {
  public:
    RemoteDesktopPortal(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions,
        ScreenCastPortal& screencast, RemoteDesktopBridge& bridge, RemoteDesktopHooks hooks = {}
    );
    ~RemoteDesktopPortal();

    RemoteDesktopPortal(const RemoteDesktopPortal&) = delete;
    RemoteDesktopPortal& operator=(const RemoteDesktopPortal&) = delete;
    RemoteDesktopPortal(RemoteDesktopPortal&&) = delete;
    RemoteDesktopPortal& operator=(RemoteDesktopPortal&&) = delete;

  private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
  };

} // namespace xdpu

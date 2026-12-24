#pragma once

#include "dbus/request.h"
#include "dbus/session.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <string>
#include <string_view>
#include <vector>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {

  class Loop;
  class PipeWireContext;
  class WaylandContext;
  struct OutputInfo;
  struct ToplevelInfo;
  struct ScreenCastCommand;
  struct Config;

  class CancellableOperation {
  public:
    virtual ~CancellableOperation() = default;
    virtual void cancel() = 0;
  };

  struct ChooserPolicy {
    uint32_t sourceTypes = 1;
    bool multiple = false;
    bool allowRegion = true;
    bool allowDynamic = true;
    // When true, validate the raw chooser reply as a whole before parsing: reject malformed JSON,
    // mixed/duplicate/unknown/disallowed targets, crops, disallowed dynamic selections, and excess counts.
    bool strictValidation = false;
  };

  enum class ChooserStatus : uint8_t {
    Selected,
    Cancelled,
    Failed,
  };

  struct ChooserOutcome {
    ChooserStatus status = ChooserStatus::Cancelled;
    std::vector<Session::Selection> selections;
    bool dynamic = false;
  };

  enum class StreamPrepareStatus : uint8_t {
    Ready,
    Failed,
  };

  ChooserOutcome parseChooserReply(
      const std::vector<OutputInfo>& outputs, const std::vector<ToplevelInfo>& toplevels, std::string_view output,
      const ChooserPolicy& policy
  );

  class ScreenCastPortal {
  public:
    using ChooserCallback = std::function<void(ChooserOutcome)>;
    using StreamPrepareCallback = std::function<void(StreamPrepareStatus)>;
    using EncodedStream = sdbus::Struct<uint32_t, PortalResults>;

    ScreenCastPortal(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions,
        const Config& config, WaylandContext& wayland, PipeWireContext& pipewire
    );
    ~ScreenCastPortal();

    ScreenCastPortal(const ScreenCastPortal&) = delete;
    ScreenCastPortal& operator=(const ScreenCastPortal&) = delete;
    ScreenCastPortal(ScreenCastPortal&&) = delete;
    ScreenCastPortal& operator=(ScreenCastPortal&&) = delete;

    // Cancellable source chooser invocation without D-Bus Request ownership or portal reply.
    [[nodiscard]] std::shared_ptr<CancellableOperation>
    chooseSources(const ChooserPolicy& policy, ChooserCallback callback);

    // Cancellable capture + PipeWire stream creation, readiness wait (5s setup timeout starting here),
    // and transfer of post-Start stream error supervision onto the live Session.
    [[nodiscard]] std::shared_ptr<CancellableOperation> prepareStreams(
        const std::shared_ptr<Session>& session, std::vector<Session::Selection> selections, Session::DynamicMode mode,
        StreamPrepareCallback callback
    );

    // Serializes the Session's streams into the D-Bus a(ua{sv}) format shared by ScreenCast and RemoteDesktop.
    static std::vector<EncodedStream> encodeStreams(const Session& session);

    void onConfigChanged(const Config& oldCfg, const Config& newCfg);
    void onScreenCastCommand(const ScreenCastCommand& command);
    void onFocusedWindowChanged(const std::optional<std::string>& identifier);
    void onFocusedOutputChanged(const std::optional<std::string>& output);
    void setActiveChangedHandler(std::function<void(bool)> handler);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

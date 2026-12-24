#pragma once

#include "dbus/request.h"
#include "wayland/wayland.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace xdpu {

  class DesktopSessions;
  class Loop;
  class PipeWireStream;

  enum class RestoreDataVersion : uint32_t {
    // Windows stored as app_id, which names an application that may have multiple windows.
    AppIdOnly = 1,
    // Windows stored with the ext-foreign-toplevel identifier.
    Identifier = 2,
  };

  inline constexpr RestoreDataVersion kRestoreDataVersion = RestoreDataVersion::Identifier;

  constexpr std::optional<RestoreDataVersion> restoreDataVersionFromWire(uint32_t wire) {
    switch (static_cast<RestoreDataVersion>(wire)) {
    case RestoreDataVersion::AppIdOnly:
    case RestoreDataVersion::Identifier:
      return static_cast<RestoreDataVersion>(wire);
    }
    return std::nullopt;
  }

  enum class SessionOwnerKind : uint8_t {
    ScreenCast,
    RemoteDesktop,
  };

  // Extracts the D-Bus unique name (":1.42") from a portal session object path
  // ("/org/freedesktop/portal/desktop/session/1_42/token"), or returns empty if the
  // path does not carry a valid unique-name sender component.
  std::string applicationInstance(std::string_view path);

  class Session : public std::enable_shared_from_this<Session> {
  public:
    enum class DynamicMode : uint8_t {
      Static,
      Manual,
      FollowWindow,
      FollowOutput,
    };

    enum class SourceKind : uint32_t {
      Monitor = 1,
      Window = 2,
    };

    struct Selection {
      SourceKind kind = SourceKind::Monitor;
      std::string output;
      std::string identifier;
      std::string appId;
      std::string title;
      int32_t x = 0;
      int32_t y = 0;
      int32_t width = 0;
      int32_t height = 0;
      // A monitor selection limited to this rectangle of its output. x, y, width, and height above then give
      // the rectangle in layout coordinates.
      std::optional<CaptureRegion> region;
    };

    struct StreamResult {
      uint32_t nodeId = 0;
      uint32_t sourceType = 1;
      int32_t x = 0;
      int32_t y = 0;
      int32_t width = 0;
      int32_t height = 0;
      std::string mappingId;
    };

    // Polymorphic attachment owned by a RemoteDesktop-owned Session.
    struct RemoteState {
      virtual ~RemoteState() = default;
      // Always invoked on Session closure (both frontend Session.Close / close() and closeByBackend()),
      // immediately after the session is marked closed and before streams are cleared or Closed() is emitted.
      virtual void onSessionClose(bool backendInitiated) = 0;
    };

    using ClosedHandler = std::function<void()>;
    using TeardownHook = std::function<void(bool backendInitiated)>;

    Session(
        sdbus::IConnection& connection, const Frontend& frontend, SessionOwnerKind ownerKind, uint64_t ownerEpoch,
        std::weak_ptr<uint64_t> currentOwnerEpoch, std::string path, std::string appId, ClosedHandler closedHandler = {}
    );
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    SessionOwnerKind ownerKind() const;
    uint64_t ownerEpoch() const;
    const std::string& path() const;
    const std::string& appId() const;
    const std::string& appInstance() const;
    bool closed() const;

    void setRemoteState(std::shared_ptr<RemoteState> state);
    std::shared_ptr<RemoteState> remoteState() const;
    void addCloseHook(TeardownHook hook);

    void setSelectionOptions(
        uint32_t sourceTypes, bool multiple, uint32_t cursorMode, uint32_t persistMode,
        std::vector<Selection> restoreSelections, bool restoreDynamic
    );
    bool sourcesSelected() const;
    bool selectionsFrozen() const;
    void freezeSelections();
    uint32_t sourceTypes() const;
    bool multiple() const;
    uint32_t cursorMode() const;
    uint32_t persistMode() const;
    const std::vector<Selection>& restoreSelections() const;
    bool restoreDynamic() const;

    void setSelections(std::vector<Selection> selections);
    const std::vector<Selection>& selections() const;

    [[nodiscard]] bool addStream(
        Loop& loop, WaylandContext& wayland, std::unique_ptr<WaylandContext::CaptureSession> capture,
        std::unique_ptr<PipeWireStream> stream, const CaptureConstraints& constraints, const Selection& selection,
        CaptureCursorMode cursorMode, uint32_t maxFps, DynamicMode dynamicMode, ClosedHandler backendClosedHandler
    );
    // Transfers post-Start PipeWire stream error/disconnect supervision onto this live Session.
    void superviseStreams(Loop& loop);
    std::vector<StreamResult> streamResults() const;
    bool streamsReady() const;
    bool streamsFailed() const;
    void setDynamicTarget(const std::optional<Selection>& target);
    void setDynamicMode(DynamicMode mode);
    void setFollowTarget(DynamicMode mode, const std::optional<Selection>& target);
    bool hasDynamicStreams() const;
    std::optional<DynamicMode> dynamicMode() const;

    sdbus::Variant restoreDataVariant(const std::string& token) const;

    void clearStreams();
    void close();
    void closeByBackend();

  private:
    friend class DesktopSessions;

    void setClosedHandler(ClosedHandler closedHandler);
    bool closing() const;
    void releaseObject();

    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

  // Shared session registry owned by DbusPortal::Impl and used by ScreenCastPortal and RemoteDesktopPortal.
  // Owns the single Frontend tracker that outlives every registered Session and tracks frontend owner epochs.
  class DesktopSessions {
  public:
    struct Observer {
      std::function<void(const std::shared_ptr<Session>&)> onSessionClosing;
      std::function<void()> onSessionErased;
      std::function<void(uint64_t newEpoch)> onFrontendChanged;
      std::function<void(const std::string& name)> onBusNameVanished;
    };

    DesktopSessions(Loop& loop, sdbus::IConnection& connection);
    ~DesktopSessions();

    DesktopSessions(const DesktopSessions&) = delete;
    DesktopSessions& operator=(const DesktopSessions&) = delete;
    DesktopSessions(DesktopSessions&&) = delete;
    DesktopSessions& operator=(DesktopSessions&&) = delete;

    const Frontend& frontend() const;
    uint64_t ownerEpoch() const;
    size_t size() const;
    size_t sizeForOwner(SessionOwnerKind ownerKind) const;

    // Creates and registers a new Session at path. Returns nullptr on a live path collision
    // without closing or mutating the existing live Session.
    [[nodiscard]] std::shared_ptr<Session>
    create(SessionOwnerKind ownerKind, const std::string& path, const std::string& appId);

    // Finds a live Session in the current frontend epoch matching path, appId (including empty), and ownerKind.
    std::shared_ptr<Session> find(const std::string& path, const std::string& appId, SessionOwnerKind ownerKind) const;

    // Finds a live Session in the current frontend epoch matching path and ownerKind
    // (for methods such as RemoteDesktop.Notify* whose wire signature carries no app_id).
    std::shared_ptr<Session> findByPath(const std::string& path, SessionOwnerKind ownerKind) const;

    // Finds a live Session in the current frontend epoch matching path and appId regardless of ownerKind.
    std::shared_ptr<Session> findAnyOwner(const std::string& path, const std::string& appId) const;

    void forEach(SessionOwnerKind ownerKind, const std::function<void(const std::shared_ptr<Session>&)>& fn) const;
    bool anyOf(SessionOwnerKind ownerKind, const std::function<bool(const Session&)>& predicate) const;

    uint64_t addObserver(Observer observer);
    void removeObserver(uint64_t id);

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu

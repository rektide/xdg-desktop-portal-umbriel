#include "config/config.h"
#include "dbus/remote_desktop.h"
#include "dbus/request.h"
#include "dbus/screencast.h"
#include "dbus/session.h"
#include "loop/loop.h"
#include "pipewire/pipewire.h"
#include "wayland/remote_desktop.h"
#include "wayland/wayland.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <remote-desktop-server-protocol.h>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <source_location>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <xdg-output-unstable-v1-server-protocol.h>

namespace {

  using Dict = xdpu::PortalResults;
  using RestoreTuple = sdbus::Struct<std::string, uint32_t, sdbus::Variant>;
  using EncodedStream = xdpu::ScreenCastPortal::EncodedStream;

  constexpr auto kBackend = "org.freedesktop.impl.portal.desktop.umbriel";
  constexpr auto kFrontend = "org.freedesktop.portal.Desktop";
  constexpr auto kDesktop = "/org/freedesktop/portal/desktop";
  constexpr auto kRemoteDesktop = "org.freedesktop.impl.portal.RemoteDesktop";
  constexpr auto kScreenCast = "org.freedesktop.impl.portal.ScreenCast";
  constexpr auto kRequest = "org.freedesktop.impl.portal.Request";
  constexpr auto kSession = "org.freedesktop.impl.portal.Session";
  constexpr auto kIntrospectable = "org.freedesktop.DBus.Introspectable";
  constexpr auto kProperties = "org.freedesktop.DBus.Properties";
  constexpr std::string_view kOldCredential = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
  constexpr std::string_view kRotatedCredential = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
  constexpr std::string_view kUnsolicitedCredential =
      "111122223333444455556666777788889999aaaabbbbccccddddeeeeffff0000";
  constexpr std::string_view kTransientCredential = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  constexpr std::string_view kFrontendTransientCredential =
      "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
  constexpr std::string_view kWaylandInCredential = "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
  constexpr std::string_view kWaylandGrantCredential =
      "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
  constexpr std::string_view kMixedHexCredential = "0123456789abcdefABCDEF0123456789abcdefABCDEF0123456789abcdefABCD";

  static_assert(kOldCredential.size() == 64);
  static_assert(kRotatedCredential.size() == 64);
  static_assert(kUnsolicitedCredential.size() == 64);
  static_assert(kTransientCredential.size() == 64);
  static_assert(kFrontendTransientCredential.size() == 64);
  static_assert(kWaylandInCredential.size() == 64);
  static_assert(kWaylandGrantCredential.size() == 64);
  static_assert(kMixedHexCredential.size() == 64);

  void require(bool condition, const char* message, const std::source_location& loc = std::source_location::current()) {
    if (!condition) {
      std::println(stderr, "FAIL ({}:{}): {}", loc.file_name(), loc.line(), message);
      std::exit(EXIT_FAILURE);
    }
  }

  size_t countOpenFds() {
    size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
      (void)entry;
      ++count;
    }
    return count;
  }

  std::pair<int, int> makeSocketPair() {
    std::array<int, 2> fds{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds.data()) == 0, "socketpair failed");
    return {fds[0], fds[1]};
  }

  xdpu::Session::Selection makeMonitorSelection(std::string output) {
    xdpu::Session::Selection sel;
    sel.kind = xdpu::Session::SourceKind::Monitor;
    sel.output = std::move(output);
    return sel;
  }

  // --- Minimal XML parser for D-Bus introspection parity checks ---

  struct XmlArg {
    std::string name;
    std::string type;
    std::string direction;
    bool operator==(const XmlArg&) const = default;
  };

  struct XmlProperty {
    std::string type;
    std::string access;
    bool operator==(const XmlProperty&) const = default;
  };

  struct XmlInterface {
    std::map<std::string, std::vector<XmlArg>> methods;
    std::map<std::string, XmlProperty> properties;
    bool operator==(const XmlInterface&) const = default;
  };

  std::string stripXmlComments(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t pos = 0;
    while (pos < input.size()) {
      const size_t start = input.find("<!--", pos);
      if (start == std::string_view::npos) {
        out.append(input.substr(pos));
        break;
      }
      out.append(input.substr(pos, start - pos));
      const size_t end = input.find("-->", start + 4);
      require(end != std::string_view::npos, "unterminated XML comment");
      pos = end + 3;
    }
    return out;
  }

  std::string xmlAttr(std::string_view tag, std::string_view attr) {
    const std::string needle = std::string(attr) + "=\"";
    const size_t start = tag.find(needle);
    if (start == std::string_view::npos) {
      return {};
    }
    const size_t valStart = start + needle.size();
    const size_t valEnd = tag.find('"', valStart);
    require(valEnd != std::string_view::npos, "unterminated XML attribute");
    return std::string(tag.substr(valStart, valEnd - valStart));
  }

  XmlInterface parseRemoteDesktopInterfaceXml(std::string_view rawXml) {
    const std::string xml = stripXmlComments(rawXml);
    const std::string marker = std::string("<interface name=\"") + kRemoteDesktop + "\">";
    const size_t ifaceStart = xml.find(marker);
    require(ifaceStart != std::string::npos, "RemoteDesktop interface not found in XML");
    const size_t ifaceEnd = xml.find("</interface>", ifaceStart);
    require(ifaceEnd != std::string::npos, "unterminated RemoteDesktop interface in XML");

    const std::string_view body(xml.data() + ifaceStart, ifaceEnd - ifaceStart);
    XmlInterface result;
    std::string currentMethod;

    size_t pos = 0;
    while (pos < body.size()) {
      const size_t lt = body.find('<', pos);
      if (lt == std::string_view::npos) {
        break;
      }
      const size_t gt = body.find('>', lt);
      require(gt != std::string_view::npos, "malformed XML tag");
      const std::string_view tag = body.substr(lt + 1, gt - lt - 1);
      pos = gt + 1;

      if (tag.starts_with("method ")) {
        currentMethod = xmlAttr(tag, "name");
        require(!currentMethod.empty(), "method missing name");
        result.methods.try_emplace(currentMethod);
        if (tag.ends_with('/')) {
          currentMethod.clear();
        }
      } else if (tag == "/method") {
        currentMethod.clear();
      } else if (tag.starts_with("arg ") && !currentMethod.empty()) {
        std::string dir = xmlAttr(tag, "direction");
        if (dir.empty()) {
          dir = "in";
        }
        result.methods[currentMethod].push_back(
            XmlArg{
                .name = xmlAttr(tag, "name"),
                .type = xmlAttr(tag, "type"),
                .direction = std::move(dir),
            }
        );
      } else if (tag.starts_with("property ")) {
        const std::string name = xmlAttr(tag, "name");
        require(!name.empty(), "property missing name");
        result.properties.emplace(
            name,
            XmlProperty{
                .type = xmlAttr(tag, "type"),
                .access = xmlAttr(tag, "access"),
            }
        );
      }
    }
    return result;
  }

  // --- Controllable fake RemoteDesktopBridge & video/chooser operations ---

  struct FakeCancellable : public xdpu::CancellableOperation {
    bool cancelled = false;
    std::function<void()> onCancel;
    void cancel() override {
      if (cancelled) {
        return;
      }
      cancelled = true;
      if (onCancel) {
        onCancel();
      }
    }
  };

  struct FakeBridgeSession : public xdpu::RemoteDesktopBridgeSession {
    xdpu::RemoteDesktopSessionEvents events;
    bool destroyed = false;
    int destroyCount = 0;

    bool persistenceSet = false;
    uint32_t persistMode = 0;
    std::string restoreCredential;
    std::string appInstance;

    std::vector<xdpu::RemoteDesktopMonitor> monitors;

    uint32_t lastPrepareSerial = 0;
    std::string lastPrepareApp;
    uint32_t lastPrepareDevices = 0;
    int prepareCount = 0;

    uint32_t lastCommitSerial = 0;
    int commitCount = 0;

    uint32_t lastConnectSerial = 0;
    int connectCount = 0;

    struct MotionEvent {
      double dx = 0.0;
      double dy = 0.0;
    };
    struct MotionAbsEvent {
      uint32_t monitorIndex = 0;
      double x = 0.0;
      double y = 0.0;
    };
    struct ButtonEvent {
      uint32_t code = 0;
      uint32_t state = 0;
    };
    struct AxisEvent {
      double dx = 0.0;
      double dy = 0.0;
      bool finish = false;
    };
    struct AxisDiscreteEvent {
      uint32_t axis = 0;
      int32_t steps = 0;
    };
    struct KeycodeEvent {
      uint32_t code = 0;
      uint32_t state = 0;
    };
    struct KeysymEvent {
      uint32_t symbol = 0;
      uint32_t state = 0;
    };

    std::vector<MotionEvent> motions;
    std::vector<MotionAbsEvent> absMotions;
    std::vector<ButtonEvent> buttons;
    std::vector<AxisEvent> axes;
    std::vector<AxisDiscreteEvent> discreteAxes;
    std::vector<KeycodeEvent> keycodes;
    std::vector<KeysymEvent> keysyms;

    size_t totalNotifyCount() const {
      return motions.size()
          + absMotions.size()
          + buttons.size()
          + axes.size()
          + discreteAxes.size()
          + keycodes.size()
          + keysyms.size();
    }

    void clearNotifies() {
      motions.clear();
      absMotions.clear();
      buttons.clear();
      axes.clear();
      discreteAxes.clear();
      keycodes.clear();
      keysyms.clear();
    }

    std::function<void(FakeBridgeSession&)> onSetPersistence;
    std::function<void(FakeBridgeSession&)> onAddMonitor;

    void setEvents(xdpu::RemoteDesktopSessionEvents ev) override { events = std::move(ev); }

    void setPersistence(uint32_t mode, std::string_view credential, std::string_view instance) override {
      persistenceSet = true;
      persistMode = mode;
      restoreCredential = std::string(credential);
      appInstance = std::string(instance);
      if (auto hook = onSetPersistence) {
        hook(*this);
      }
    }

    void addMonitor(const xdpu::RemoteDesktopMonitor& monitor) override {
      monitors.push_back(monitor);
      if (auto hook = onAddMonitor) {
        hook(*this);
      }
    }

    void prepare(uint32_t serial, std::string_view application, uint32_t devices) override {
      lastPrepareSerial = serial;
      lastPrepareApp = std::string(application);
      lastPrepareDevices = devices;
      ++prepareCount;
    }

    void commit(uint32_t serial) override {
      lastCommitSerial = serial;
      ++commitCount;
    }

    void connectEis(uint32_t serial) override {
      lastConnectSerial = serial;
      ++connectCount;
    }

    void notifyMotion(double dx, double dy) override { motions.push_back({.dx = dx, .dy = dy}); }
    void notifyMotionAbsolute(uint32_t monitorIndex, double x, double y) override {
      absMotions.push_back({.monitorIndex = monitorIndex, .x = x, .y = y});
    }
    void notifyButton(uint32_t code, uint32_t state) override { buttons.push_back({.code = code, .state = state}); }
    void notifyAxis(double dx, double dy, bool finish) override {
      axes.push_back({.dx = dx, .dy = dy, .finish = finish});
    }
    void notifyAxisDiscrete(uint32_t axis, int32_t steps) override {
      discreteAxes.push_back({.axis = axis, .steps = steps});
    }
    void notifyKeycode(uint32_t code, uint32_t state) override { keycodes.push_back({.code = code, .state = state}); }
    void notifyKeysym(uint32_t symbol, uint32_t state) override {
      keysyms.push_back({.symbol = symbol, .state = state});
    }

    void destroy() override {
      destroyed = true;
      ++destroyCount;
      events = {};
    }
  };

  struct FakeBridge : public xdpu::RemoteDesktopBridge {
    bool isAvailable = true;
    std::vector<std::shared_ptr<FakeBridgeSession>> sessions;
    std::vector<std::string> expiredScopes;
    std::map<std::string, xdpu::ResolvedOutput> outputs;
    std::function<void(FakeBridgeSession&)> onCreateSession;

    bool available() const override { return isAvailable; }

    std::shared_ptr<xdpu::RemoteDesktopBridgeSession> createSession() override {
      if (!isAvailable) {
        return nullptr;
      }
      auto session = std::make_shared<FakeBridgeSession>();
      if (auto hook = onCreateSession) {
        hook(*session);
      }
      sessions.push_back(session);
      return session;
    }

    void expireScope(std::string_view appInstance) override { expiredScopes.emplace_back(appInstance); }

    std::optional<xdpu::ResolvedOutput> resolveOutput(std::string_view name) const override {
      const auto it = outputs.find(std::string(name));
      if (it == outputs.end()) {
        return std::nullopt;
      }
      return it->second;
    }

    std::shared_ptr<FakeBridgeSession> latestSession() const {
      require(!sessions.empty(), "expected at least one FakeBridgeSession");
      return sessions.back();
    }
  };

  struct Reply {
    bool done = false;
    int count = 0;
    std::string error;
    uint32_t status = 99;
    Dict results;
  };

  struct FdReply {
    bool done = false;
    std::string error;
    sdbus::UnixFd fd;
  };

  struct VoidReply {
    bool done = false;
    std::string error;
  };

  struct PortalFixture {
    xdpu::Loop loop;
    xdpu::WaylandContext wayland;
    xdpu::PipeWireContext pipewire;
    FakeBridge bridge;
    std::unique_ptr<sdbus::IConnection> frontend;
    std::unique_ptr<sdbus::IConnection> backend;
    std::unique_ptr<sdbus::IConnection> other;
    std::unique_ptr<sdbus::IObject> desktop;
    std::unique_ptr<xdpu::DesktopSessions> sessions;
    std::unique_ptr<xdpu::ScreenCastPortal> screencast;
    std::unique_ptr<xdpu::RemoteDesktopPortal> remoteDesktop;
    std::unique_ptr<sdbus::IProxy> proxy;
    std::unique_ptr<sdbus::IProxy> otherProxy;

    // Controllable fake chooser & video stream setup state
    struct PendingChooser {
      xdpu::ChooserPolicy policy;
      xdpu::ScreenCastPortal::ChooserCallback callback;
      std::shared_ptr<FakeCancellable> handle;
    };

    struct PendingVideo {
      std::shared_ptr<xdpu::Session> session;
      std::vector<xdpu::Session::Selection> selections;
      xdpu::ScreenCastPortal::StreamPrepareCallback callback;
      std::shared_ptr<FakeCancellable> handle;
    };

    std::optional<PendingChooser> pendingChooser;
    std::optional<PendingVideo> pendingVideo;
    std::map<std::string, std::vector<EncodedStream>> mockStreams;
    std::map<std::string, std::vector<xdpu::Session::StreamResult>> mockStreamResults;
    std::set<std::string> failedStreamSessions;
    uint32_t nextNodeId = 70;
    uint32_t nextHandle = 0;
    int chooserStarts = 0;
    int videoStarts = 0;
    int videoClears = 0;

    explicit PortalFixture(int bridgeTimeoutMs = 200) : wayland(loop), pipewire(loop) {
      xdpu::Config config;
      frontend = sdbus::createSessionBusConnection(sdbus::ServiceName{kFrontend});
      backend = sdbus::createSessionBusConnection(sdbus::ServiceName{kBackend});
      other = sdbus::createSessionBusConnection();
      desktop = sdbus::createObject(*backend, sdbus::ObjectPath{kDesktop});
      sessions = std::make_unique<xdpu::DesktopSessions>(loop, *backend);
      screencast =
          std::make_unique<xdpu::ScreenCastPortal>(loop, *backend, *desktop, *sessions, config, wayland, pipewire);

      xdpu::RemoteDesktopHooks hooks;
      hooks.bridgeTimeoutMs = bridgeTimeoutMs;
      hooks.chooseSources = [this](const xdpu::ChooserPolicy& policy, xdpu::ScreenCastPortal::ChooserCallback cb) {
        ++chooserStarts;
        auto cancel = std::make_shared<FakeCancellable>();
        cancel->onCancel = [this] { pendingChooser.reset(); };
        pendingChooser = PendingChooser{.policy = policy, .callback = std::move(cb), .handle = cancel};
        return cancel;
      };
      hooks.prepareStreams = [this](
                                 const std::shared_ptr<xdpu::Session>& session,
                                 std::vector<xdpu::Session::Selection> selections, xdpu::Session::DynamicMode,
                                 xdpu::ScreenCastPortal::StreamPrepareCallback cb
                             ) {
        ++videoStarts;
        const std::string path = session->path();
        session->addCloseHook([this, path](bool) {
          mockStreamResults.erase(path);
          if (mockStreams.erase(path) > 0) {
            ++videoClears;
          }
        });
        auto cancel = std::make_shared<FakeCancellable>();
        cancel->onCancel = [this, path] {
          pendingVideo.reset();
          mockStreamResults.erase(path);
          if (mockStreams.erase(path) > 0) {
            ++videoClears;
          }
        };
        pendingVideo = PendingVideo{
            .session = session,
            .selections = std::move(selections),
            .callback = std::move(cb),
            .handle = cancel,
        };
        return cancel;
      };
      hooks.streamsReady = [this](const xdpu::Session& session) {
        const auto it = mockStreams.find(session.path());
        return !session.closed() && it != mockStreams.end() && !it->second.empty();
      };
      hooks.streamsFailed = [this](const xdpu::Session& session) {
        return session.closed() || failedStreamSessions.contains(session.path());
      };
      hooks.streamResults = [this](const xdpu::Session& session) {
        const auto it = mockStreamResults.find(session.path());
        return it == mockStreamResults.end() ? std::vector<xdpu::Session::StreamResult>{} : it->second;
      };
      hooks.encodeStreams = [this](const xdpu::Session& session) {
        const auto it = mockStreams.find(session.path());
        return it == mockStreams.end() ? std::vector<EncodedStream>{} : it->second;
      };

      remoteDesktop = std::make_unique<xdpu::RemoteDesktopPortal>(
          loop, *backend, *desktop, *sessions, *screencast, bridge, std::move(hooks)
      );
      proxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});
      otherProxy = sdbus::createProxy(*other, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});
    }

    ~PortalFixture() {
      remoteDesktop.reset();
      screencast.reset();
      sessions.reset();
      desktop.reset();
    }

    void completeVideoReady() {
      require(pendingVideo.has_value(), "no pending video setup");
      auto pv = std::move(*pendingVideo);
      pendingVideo.reset();
      std::vector<EncodedStream> encoded;
      std::vector<xdpu::Session::StreamResult> results;
      for (const auto& sel : pv.selections) {
        const uint32_t nodeId = ++nextNodeId;
        Dict props;
        props.emplace("size", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{sel.width, sel.height}});
        props.emplace("source_type", sdbus::Variant{uint32_t{1}});
        props.emplace("position", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{sel.x, sel.y}});
        props.emplace("mapping_id", sdbus::Variant{sel.output});
        encoded.emplace_back(nodeId, std::move(props));
        results.push_back(
            xdpu::Session::StreamResult{
                .nodeId = nodeId,
                .sourceType = 1U,
                .x = sel.x,
                .y = sel.y,
                .width = sel.width,
                .height = sel.height,
                .mappingId = sel.output,
            }
        );
      }
      mockStreams[pv.session->path()] = std::move(encoded);
      mockStreamResults[pv.session->path()] = std::move(results);
      pv.callback(xdpu::StreamPrepareStatus::Ready);
    }

    void completeVideoFailed() {
      require(pendingVideo.has_value(), "no pending video setup");
      auto pv = std::move(*pendingVideo);
      pendingVideo.reset();
      mockStreams.erase(pv.session->path());
      mockStreamResults.erase(pv.session->path());
      pv.callback(xdpu::StreamPrepareStatus::Failed);
    }

    void pump(int delayMs = 0) {
      for (auto* conn : {backend.get(), frontend.get(), other.get()}) {
        if (conn != nullptr) {
          while (conn->processPendingEvent()) {
          }
        }
      }
      require(loop.addTimer(delayMs, [this] { loop.quit(); }) != 0, "failed to arm loop timer");
      loop.run();
      for (auto* conn : {backend.get(), frontend.get(), other.get()}) {
        if (conn != nullptr) {
          while (conn->processPendingEvent()) {
          }
        }
      }
    }

    void until(const std::function<bool()>& ready, int timeoutSec = 5) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeoutSec);
      while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for async condition");
        pump(2);
      }
    }

    std::string handle() { return "/org/freedesktop/portal/desktop/request/1_1/r" + std::to_string(++nextHandle); }

    template <typename... Args>
    std::shared_ptr<Reply> callAsync(sdbus::IProxy& target, const char* iface, const char* method, Args&&... args) {
      auto reply = std::make_shared<Reply>();
      target.callMethodAsync(method)
          .onInterface(iface)
          .withArguments(std::forward<Args>(args)...)
          .uponReplyInvoke([reply](std::optional<sdbus::Error> error, uint32_t status, Dict results) {
            reply->error = error ? std::string(error->getName()) : std::string{};
            reply->status = status;
            reply->results = std::move(results);
            ++reply->count;
            reply->done = true;
          });
      return reply;
    }

    template <typename... Args>
    std::shared_ptr<Reply> call(sdbus::IProxy& target, const char* iface, const char* method, Args&&... args) {
      auto reply = callAsync(target, iface, method, std::forward<Args>(args)...);
      until([&] { return reply->done; });
      return reply;
    }

    std::shared_ptr<FdReply> connectEisAsync(
        sdbus::IProxy& target, const std::string& sessionPath, const std::string& appId, const Dict& opts = {}
    ) {
      auto reply = std::make_shared<FdReply>();
      target.callMethodAsync("ConnectToEIS")
          .onInterface(kRemoteDesktop)
          .withArguments(sdbus::ObjectPath{sessionPath}, appId, opts)
          .uponReplyInvoke([reply](std::optional<sdbus::Error> error, sdbus::UnixFd fd) {
            reply->error = error ? std::string(error->getName()) : std::string{};
            reply->fd = std::move(fd);
            reply->done = true;
          });
      return reply;
    }

    template <typename... Args>
    std::shared_ptr<VoidReply> callVoid(sdbus::IProxy& target, const char* iface, const char* method, Args&&... args) {
      auto reply = std::make_shared<VoidReply>();
      target.callMethodAsync(method)
          .onInterface(iface)
          .withArguments(std::forward<Args>(args)...)
          .uponReplyInvoke([reply](std::optional<sdbus::Error> error) {
            reply->error = error ? std::string(error->getName()) : std::string{};
            reply->done = true;
          });
      until([&] { return reply->done; });
      return reply;
    }

    uint32_t readUintProperty(const char* propName) {
      std::optional<uint32_t> value;
      proxy->callMethodAsync("Get")
          .onInterface(kProperties)
          .withArguments(std::string(kRemoteDesktop), std::string(propName))
          .uponReplyInvoke([&](const std::optional<sdbus::Error>& err, const sdbus::Variant& var) {
            require(!err.has_value(), "Get property failed");
            value = var.get<uint32_t>();
          });
      until([&] { return value.has_value(); });
      return *value;
    }

    void closeRequest(const std::string& reqPath) {
      auto reqProxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{reqPath});
      const auto reply = callVoid(*reqProxy, kRequest, "Close");
      require(reply->error.empty(), "Request.Close should succeed");
    }

    void closeSession(const std::string& sessPath) {
      auto sessProxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{sessPath});
      const auto reply = callVoid(*sessProxy, kSession, "Close");
      require(reply->error.empty(), "Session.Close should succeed");
    }
  };

  void testIntrospectionAndProperties(const std::string& xmlPath) {
    std::ifstream file(xmlPath);
    require(file.is_open(), "unable to open vendored RemoteDesktop XML");
    std::ostringstream buffer;
    buffer << file.rdbuf();
    const XmlInterface expected = parseRemoteDesktopInterfaceXml(buffer.str());
    require(expected.methods.size() == 14, "expected 14 methods in vendored XML");
    require(expected.properties.size() == 2, "expected 2 properties in vendored XML");

    PortalFixture fx;

    std::optional<std::string> liveXml;
    fx.proxy->callMethodAsync("Introspect")
        .onInterface(kIntrospectable)
        .uponReplyInvoke([&](const std::optional<sdbus::Error>& err, std::string xml) {
          require(!err.has_value(), "Introspect failed");
          liveXml = std::move(xml);
        });
    fx.until([&] { return liveXml.has_value(); });

    const XmlInterface actual = parseRemoteDesktopInterfaceXml(*liveXml);
    require(actual == expected, "D-Bus introspection must match vendored RemoteDesktop XML exactly");

    require(fx.readUintProperty("version") == 2U, "version property must be 2");
    require(fx.readUintProperty("AvailableDeviceTypes") == 3U, "AvailableDeviceTypes must be 3 when available");

    fx.bridge.isAvailable = false;
    require(fx.readUintProperty("AvailableDeviceTypes") == 0U, "AvailableDeviceTypes must be 0 when unavailable");

    // Reject CreateSession when bridge is unavailable.
    const auto failCreate = fx.call(
        *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()},
        sdbus::ObjectPath{"/org/freedesktop/portal/desktop/session/1_1/unavail"}, std::string("app.a"), Dict{}
    );
    require(failCreate->error.empty() && failCreate->status == 2, "CreateSession must fail when bridge unavailable");
  }

  void testAuthAndNotifyMethods() {
    PortalFixture fx;
    const sdbus::ObjectPath sPath{"/org/freedesktop/portal/desktop/session/1_1/auth"};

    // Non-frontend rejected with NotAllowed on all methods.
    require(
        fx.call(
              *fx.otherProxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sPath, std::string("a"),
              Dict{}
        )
                ->error
            == "org.freedesktop.portal.Error.NotAllowed",
        "non-frontend CreateSession must fail with NotAllowed"
    );
    require(
        fx.call(
              *fx.otherProxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sPath, std::string("a"),
              Dict{}
        )
                ->error
            == "org.freedesktop.portal.Error.NotAllowed",
        "non-frontend SelectDevices must fail with NotAllowed"
    );
    require(
        fx.call(
              *fx.otherProxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sPath, std::string("a"),
              std::string{}, Dict{}
        )
                ->error
            == "org.freedesktop.portal.Error.NotAllowed",
        "non-frontend Start must fail with NotAllowed"
    );
    {
      auto r = fx.connectEisAsync(*fx.otherProxy, std::string(sPath), "a");
      fx.until([&] { return r->done; });
      require(
          r->error == "org.freedesktop.portal.Error.NotAllowed", "non-frontend ConnectToEIS must fail with NotAllowed"
      );
    }

    // All 10 Notify* methods reject non-frontend with NotAllowed; on a missing session the 7
    // keyboard/pointer Notify* methods fail with Failed while the 3 NotifyTouch* fail with NotSupported.
    const auto checkNotify = [&](const char* method, const char* expectedFrontendErr, auto&&... args) {
      require(
          fx.callVoid(*fx.otherProxy, kRemoteDesktop, method, sPath, Dict{}, args...)->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "non-frontend Notify* must fail with NotAllowed"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, method, sPath, Dict{}, args...)->error == expectedFrontendErr,
          "frontend Notify* returned unexpected error"
      );
    };
    checkNotify("NotifyPointerMotion", "org.freedesktop.portal.Error.Failed", 1.0, 2.0);
    checkNotify("NotifyPointerMotionAbsolute", "org.freedesktop.portal.Error.Failed", uint32_t{1}, 10.0, 20.0);
    checkNotify("NotifyPointerButton", "org.freedesktop.portal.Error.Failed", int32_t{272}, uint32_t{1});
    checkNotify("NotifyPointerAxis", "org.freedesktop.portal.Error.Failed", 0.0, 1.5);
    checkNotify("NotifyPointerAxisDiscrete", "org.freedesktop.portal.Error.Failed", uint32_t{0}, int32_t{1});
    checkNotify("NotifyKeyboardKeycode", "org.freedesktop.portal.Error.Failed", int32_t{30}, uint32_t{1});
    checkNotify("NotifyKeyboardKeysym", "org.freedesktop.portal.Error.Failed", int32_t{0x61}, uint32_t{1});
    checkNotify("NotifyTouchDown", "org.freedesktop.portal.Error.NotSupported", uint32_t{1}, uint32_t{0}, 1.0, 2.0);
    checkNotify("NotifyTouchMotion", "org.freedesktop.portal.Error.NotSupported", uint32_t{1}, uint32_t{0}, 1.0, 2.0);
    checkNotify("NotifyTouchUp", "org.freedesktop.portal.Error.NotSupported", uint32_t{0});
  }

  void testCreateCollisionOwnershipAndSelectionValidation() {
    PortalFixture fx;

    // 1. CreateSession returns {"session": S} and rejects collision without closing live session.
    const std::string rdPath = "/org/freedesktop/portal/desktop/session/1_1/rd_val";
    {
      const auto r = fx.call(
          *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
          std::string("app.rd"), Dict{}
      );
      require(r->error.empty() && r->status == 0, "CreateSession should succeed");
      require(r->results.contains("session"), "CreateSession must return session key");
      require(r->results.at("session").get<std::string>() == rdPath, "session result must equal S");

      const auto live = fx.sessions->find(rdPath, "app.rd", xdpu::SessionOwnerKind::RemoteDesktop);
      require(live != nullptr && !live->closed(), "RD session must exist in DesktopSessions");

      const auto collide = fx.call(
          *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
          std::string("app.rd"), Dict{}
      );
      require(collide->error.empty() && collide->status == 2, "colliding RD CreateSession must fail");
      require(!live->closed(), "collision must not close existing live RD session");
    }

    // 2. Cross-owner isolation: ScreenCast session cannot be used by RD methods, RD session cannot be used by SC.Start.
    const std::string scPath = "/org/freedesktop/portal/desktop/session/1_1/sc_own";
    {
      const auto sc = fx.call(
          *fx.proxy, kScreenCast, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{scPath},
          std::string("app.sc"), Dict{}
      );
      require(sc->status == 0, "ScreenCast.CreateSession should succeed");
      const auto scLive = fx.sessions->find(scPath, "app.sc", xdpu::SessionOwnerKind::ScreenCast);
      require(scLive != nullptr, "ScreenCast session should exist");

      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{scPath},
                std::string("app.sc"), Dict{}
          )
                  ->status
              == 2,
          "RD.SelectDevices must reject ScreenCast session"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{scPath},
                std::string("app.sc"), std::string{}, Dict{}
          )
                  ->status
              == 2,
          "RD.Start must reject ScreenCast session"
      );
      {
        auto r = fx.connectEisAsync(*fx.proxy, scPath, "app.sc");
        fx.until([&] { return r->done; });
        require(r->error == "org.freedesktop.portal.Error.Failed", "RD.ConnectToEIS must reject ScreenCast session");
      }
      require(!scLive->closed(), "rejected RD calls must not close ScreenCast session");

      require(
          fx.call(
                *fx.proxy, kScreenCast, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
                std::string("app.rd"), std::string{}, Dict{}
          )
                  ->status
              == 2,
          "ScreenCast.Start must reject RD session"
      );
      require(
          !fx.sessions->find(rdPath, "app.rd", xdpu::SessionOwnerKind::RemoteDesktop)->closed(),
          "ScreenCast.Start must not close RD session"
      );
    }

    // 3. SelectDevices validation: wrong app_id, masks 0..7, unknown bits, wrong types, bad persist_mode.
    const auto expectSelectFail = [&](const std::string& appId, const Dict& opts, const char* why) {
      const auto r = fx.call(
          *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath}, appId,
          opts
      );
      require(r->error.empty() && r->status == 2, why);
    };
    expectSelectFail("wrong.app", Dict{}, "wrong app_id must fail");
    expectSelectFail("", Dict{}, "empty app_id against non-empty session must fail");
    expectSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{0}}}}, "types=0 must fail");
    expectSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{4}}}}, "touch-only (4) must fail");
    expectSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{8}}}}, "unknown bit 8 must fail");
    expectSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{9}}}}, "unknown bit 9 must fail");
    expectSelectFail("app.rd", Dict{{"types", sdbus::Variant{std::string{"all"}}}}, "wrong types type must fail");
    expectSelectFail("app.rd", Dict{{"persist_mode", sdbus::Variant{uint32_t{3}}}}, "persist_mode=3 must fail");
    expectSelectFail("app.rd", Dict{{"persist_mode", sdbus::Variant{true}}}, "wrong persist_mode type must fail");

    // Start without SelectDevices (even if SelectSources was called) must fail!
    require(
        fx.call(
              *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
              std::string("app.rd"), Dict{}
        )
                ->status
            == 0,
        "SelectSources before SelectDevices should succeed"
    );
    require(
        fx.call(
              *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
              std::string("app.rd"), std::string{}, Dict{}
        )
                ->status
            == 2,
        "Start without SelectDevices must fail (no implicit input)"
    );

    // Mask 7 intersects to 3; foreign restore_data is a cache miss (not an error); duplicate SelectDevices fails.
    {
      const auto ok = fx.call(
          *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
          std::string("app.rd"),
          Dict{
              {"types", sdbus::Variant{uint32_t{7}}},
              {"persist_mode", sdbus::Variant{uint32_t{2}}},
              {"restore_data", sdbus::Variant{RestoreTuple{"GNOME", 1U, sdbus::Variant{std::string("foreign")}}}},
              {"ignored_extension", sdbus::Variant{uint32_t{42}}},
          }
      );
      require(ok->status == 0, "SelectDevices with mask=7 and foreign restore_data should succeed");

      const auto dup = fx.call(
          *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
          std::string("app.rd"), Dict{}
      );
      require(dup->status == 2, "duplicate SelectDevices must fail");
    }

    // Start before Starting validates bad persist_mode type, then valid Start caps persist_mode (2 -> 1).
    require(
        fx.call(
              *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath},
              std::string("app.rd"), std::string{}, Dict{{"persist_mode", sdbus::Variant{std::string{"bad"}}}}
        )->status
            == 2,
        "Start with invalid persist_mode type must fail"
    );

    fx.closeSession(rdPath);
    fx.closeSession(scPath);
    fx.pump();

    // Test every valid device mask 1, 2, 3, 5 (->1), 6 (->2), 7 (->3), and absent (->3) forwarded to bridge.prepare().
    const std::vector<std::pair<std::optional<uint32_t>, uint32_t>> maskCases{
        {std::nullopt, 3U}, {1U, 1U}, {2U, 2U}, {3U, 3U}, {5U, 1U}, {6U, 2U}, {7U, 3U},
    };
    for (size_t i = 0; i < maskCases.size(); ++i) {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/mask_" + std::to_string(i);
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string(""), Dict{}
          )
                  ->status
              == 0,
          "empty app_id CreateSession should succeed"
      );
      Dict opts;
      if (maskCases[i].first.has_value()) {
        opts.emplace("types", sdbus::Variant{*maskCases[i].first});
      }
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string(""), opts
          )
                  ->status
              == 0,
          "mask SelectDevices should succeed"
      );
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p}, std::string(""),
          std::string{}, Dict{}
      );
      fx.until([&] { return fx.bridge.sessions.size() == i + 1 && fx.bridge.latestSession()->prepareCount == 1; });
      const auto bs = fx.bridge.latestSession();
      require(bs->lastPrepareDevices == maskCases[i].second, "bridge.prepare must receive intersected device mask");
      require(bs->lastPrepareApp.empty(), "empty app_id must be preserved");
      require(!bs->persistenceSet, "mode 0 without restore_data should not call setPersistence");

      // Deny input -> response 1 and session closes cleanly.
      bs->events.onPrepared(bs->lastPrepareSerial, 1U, 0U);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 1, "denied prepare must return status 1");
      require(bs->destroyed, "denied prepare must destroy bridge session");
    }
  }

  void testInputOnlyAndCombinedStartAndOrders() {
    PortalFixture fx;
    auto* dp1Ptr = reinterpret_cast<wl_output*>(uintptr_t{0x1001});
    auto* hdmiPtr = reinterpret_cast<wl_output*>(uintptr_t{0x1002});
    fx.bridge.outputs["DP-1"] = xdpu::ResolvedOutput{
        .output = dp1Ptr,
        .generation = 10,
        .name = "DP-1",
        .x = -1280,
        .y = 0,
        .width = 1280,
        .height = 720,
        .logicalSettled = true,
    };
    fx.bridge.outputs["HDMI-A-1"] = xdpu::ResolvedOutput{
        .output = hdmiPtr,
        .generation = 11,
        .name = "HDMI-A-1",
        .x = 0,
        .y = 0,
        .width = 1920,
        .height = 1080,
        .logicalSettled = true,
    };

    // 1. Input-only Start (no SelectSources -> no chooser, no video setup, no streams key).
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/input_only";
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.io"), Dict{}
          )
                  ->status
              == 0,
          "input-only CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.io"), Dict{{"types", sdbus::Variant{uint32_t{1}}}}
          )->status
              == 0,
          "input-only SelectDevices should succeed"
      );

      // ConnectToEIS before Start must fail with Error.Failed and keep session live.
      {
        auto earlyConnect = fx.connectEisAsync(*fx.proxy, p, "app.io");
        fx.until([&] { return earlyConnect->done; });
        require(earlyConnect->error == "org.freedesktop.portal.Error.Failed", "ConnectToEIS before Start must fail");
      }

      const size_t prevSessions = fx.bridge.sessions.size();
      const int prevChooser = fx.chooserStarts;
      const int prevVideo = fx.videoStarts;
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.io"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      require(
          fx.chooserStarts == prevChooser && fx.videoStarts == prevVideo, "input-only Start must skip chooser/video"
      );

      // Selections after Starting must fail.
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.io"), Dict{}
          )
                  ->status
              == 2,
          "SelectDevices during Starting must fail"
      );
      require(
          fx.call(
                *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.io"), Dict{}
          )
                  ->status
              == 2,
          "SelectSources during Starting must fail"
      );

      const auto bs = fx.bridge.latestSession();
      require(bs->monitors.empty(), "input-only must send zero monitors");
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 1U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 1U);
      fx.until([&] { return startReply->done; });

      require(startReply->error.empty() && startReply->status == 0, "input-only Start should succeed");
      require(startReply->results.at("devices").get<uint32_t>() == 1U, "devices mask should be 1");
      require(!startReply->results.at("clipboard_enabled").get<bool>(), "clipboard_enabled must be false");
      require(!startReply->results.contains("streams"), "input-only Start must omit streams");
      require(!startReply->results.contains("persist_mode"), "one-time Start must omit persist_mode");
      require(!startReply->results.contains("restore_data"), "one-time Start must omit restore_data");

      // Duplicate Start after Started must fail without closing live session.
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.io"), std::string{}, Dict{}
          )
                  ->status
              == 2,
          "duplicate Start after Started must fail"
      );
      require(!bs->destroyed, "duplicate Start must not destroy live session");

      // Frontend Session.Close destroys bridge without emitting Closed().
      auto sessProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{p});
      int closedSignals = 0;
      sessProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });
      fx.pump();
      fx.closeSession(p);
      fx.pump();
      require(bs->destroyed, "Session.Close must destroy bridge session");
      require(closedSignals == 0, "Session.Close must not emit Closed()");
    }

    // 2. Combined Start: SelectDevices BEFORE SelectSources, multiple monitors, restore_data in & out.
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/combined_a";
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.voxl"), Dict{}
          )
                  ->status
              == 0,
          "combined_a CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.voxl"),
                Dict{
                    {"types", sdbus::Variant{uint32_t{3}}},
                    {"persist_mode", sdbus::Variant{uint32_t{2}}},
                    {"restore_data",
                     sdbus::Variant{
                         RestoreTuple{"umbriel-remote-desktop", 1U, sdbus::Variant{std::string(kOldCredential)}}
                     }},
                }
          )
                  ->status
              == 0,
          "combined_a SelectDevices should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.voxl"),
                Dict{
                    {"types", sdbus::Variant{uint32_t{3}}},
                    {"multiple", sdbus::Variant{true}},
                    {"cursor_mode", sdbus::Variant{uint32_t{2}}}
                }
          )->status
              == 0,
          "combined_a SelectSources should succeed"
      );

      const int videoBefore = fx.videoStarts;
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.voxl"), std::string{}, Dict{}
      );
      fx.until([&] { return fx.pendingChooser.has_value(); });
      require(
          fx.pendingChooser->policy.sourceTypes == 1U
              && fx.pendingChooser->policy.multiple
              && !fx.pendingChooser->policy.allowRegion
              && !fx.pendingChooser->policy.allowDynamic
              && fx.pendingChooser->policy.strictValidation,
          "combined Start must enforce strict monitor-only chooser policy"
      );
      require(fx.videoStarts == videoBefore, "video must not start during choose");

      // Choose both monitors in order.
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb(xdpu::ChooserOutcome{
          .status = xdpu::ChooserStatus::Selected,
          .selections = {makeMonitorSelection("DP-1"), makeMonitorSelection("HDMI-A-1")},
          .dynamic = false,
      });

      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      require(fx.videoStarts == videoBefore, "video must not start before bridge prepared");
      require(
          bs->persistenceSet
              && bs->persistMode == 2U
              && bs->restoreCredential == kOldCredential
              && bs->appInstance == ":1.1",
          "setPersistence must forward mode, credential, and appInstance"
      );
      require(bs->monitors.size() == 2, "addMonitor must be sent for both monitors");
      require(
          bs->monitors[0].output == dp1Ptr
              && bs->monitors[0].mappingId == "DP-1"
              && bs->monitors[0].x == -1280
              && bs->monitors[0].width == 1280
              && bs->monitors[0].height == 720,
          "first monitor snapshot must preserve signed logical geometry"
      );
      require(
          bs->monitors[1].output == hdmiPtr
              && bs->monitors[1].mappingId == "HDMI-A-1"
              && bs->monitors[1].x == 0
              && bs->monitors[1].width == 1920
              && bs->monitors[1].height == 1080,
          "second monitor snapshot must preserve logical geometry"
      );

      // Approve input -> now video setup begins!
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      require(bs->commitCount == 0, "commit must wait until video streams are ready");
      fx.completeVideoReady();

      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onGrant(bs->lastCommitSerial, 2U, std::string(kRotatedCredential));
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return startReply->done; });

      require(startReply->error.empty() && startReply->status == 0, "combined Start should succeed");
      require(startReply->results.at("devices").get<uint32_t>() == 3U, "approved devices should be 3");
      require(!startReply->results.at("clipboard_enabled").get<bool>(), "clipboard_enabled must be false");
      require(startReply->results.at("persist_mode").get<uint32_t>() == 2U, "persist_mode should be 2");
      const auto rd = startReply->results.at("restore_data").get<RestoreTuple>();
      require(
          std::get<0>(rd) == "umbriel-remote-desktop"
              && std::get<1>(rd) == 1U
              && std::get<2>(rd).get<std::string>() == kRotatedCredential,
          "restore_data must encode vendor/version/credential"
      );
      const auto streams = startReply->results.at("streams").get<std::vector<EncodedStream>>();
      require(streams.size() == 2, "combined Start must return 2 streams");
      require(
          std::get<1>(streams[0]).at("mapping_id").get<std::string>() == "DP-1", "stream 0 mapping_id must be DP-1"
      );
      require(
          std::get<1>(streams[1]).at("mapping_id").get<std::string>() == "HDMI-A-1",
          "stream 1 mapping_id must be HDMI-A-1"
      );

      fx.closeSession(p);
      fx.pump();
      require(fx.mockStreams.empty(), "closing combined session must clear streams");
    }

    // 3. Reverse selection order: SelectSources BEFORE SelectDevices + Start persist_mode cap (2 -> 1).
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/combined_b";
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.rev"), Dict{}
          )
                  ->status
              == 0,
          "combined_b CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.rev"), Dict{}
          )
                  ->status
              == 0,
          "SelectSources first should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.rev"), Dict{{"persist_mode", sdbus::Variant{uint32_t{2}}}}
          )->status
              == 0,
          "SelectDevices second should succeed"
      );

      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.rev"), std::string{}, Dict{{"persist_mode", sdbus::Variant{uint32_t{1}}}}
      );
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb(xdpu::ChooserOutcome{
          .status = xdpu::ChooserStatus::Selected,
          .selections = {makeMonitorSelection("DP-1")},
          .dynamic = false,
      });

      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      require(
          bs->persistenceSet && bs->persistMode == 1U, "Start persist_mode=1 must cap SelectDevices mode 2 down to 1"
      );
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "reverse selection order Start should succeed");
      fx.closeSession(p);
      fx.pump();
    }
  }

  void testRequestCloseAndFailureModes() {
    PortalFixture fx(120);
    auto* dp1Ptr = reinterpret_cast<wl_output*>(uintptr_t{0x2001});
    fx.bridge.outputs["DP-1"] = xdpu::ResolvedOutput{
        .output = dp1Ptr,
        .generation = 1,
        .name = "DP-1",
        .x = 0,
        .y = 0,
        .width = 1920,
        .height = 1080,
        .logicalSettled = true,
    };

    const auto startCombined = [&](const std::string& path, const std::string& reqHandle, uint32_t persistMode = 0) {
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                std::string("app.c"), Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                std::string("app.c"), Dict{{"persist_mode", sdbus::Variant{persistMode}}}
          )->status
              == 0,
          "SelectDevices should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                std::string("app.c"), Dict{}
          )
                  ->status
              == 0,
          "SelectSources should succeed"
      );
      return fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{reqHandle}, sdbus::ObjectPath{path},
          std::string("app.c"), std::string{}, Dict{}
      );
    };

    // 1. Request.Close during Choose stage.
    {
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/rc_choose", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      auto chooserHandle = fx.pendingChooser->handle;
      fx.closeRequest(req);
      fx.until([&] { return reply->done; });
      require(reply->status == 1, "Request.Close during Choose must return 1");
      require(chooserHandle->cancelled, "chooser must be cancelled");
    }

    // 2. Request.Close during Prepare stage.
    {
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/rc_prep", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      fx.closeRequest(req);
      fx.until([&] { return reply->done; });
      require(reply->status == 1, "Request.Close during Prepare must return 1");
      require(bs->destroyed, "bridge session must be destroyed on Request.Close");
    }

    // 3. Request.Close during Video-setup stage.
    {
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/rc_video", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      auto videoHandle = fx.pendingVideo->handle;
      fx.closeRequest(req);
      fx.until([&] { return reply->done; });
      require(reply->status == 1, "Request.Close during Video must return 1");
      require(videoHandle->cancelled, "video setup must be cancelled");
      require(bs->destroyed, "bridge session must be destroyed");
    }

    // 4. Request.Close during Commit stage.
    {
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/rc_commit", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      fx.closeRequest(req);
      fx.until([&] { return reply->done; });
      require(reply->status == 1, "Request.Close during Commit must return 1");
      require(bs->destroyed, "bridge session must be destroyed");
      require(fx.mockStreams.empty(), "no orphan streams after Commit cancel");
    }

    // 5. Output generation change (unplug/replug same connector name) between Snapshot and Commit must fail!
    {
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/gen_change", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      // Simulate unplug/replug: same name, new generation!
      fx.bridge.outputs["DP-1"].generation = 2;
      fx.completeVideoReady();
      fx.until([&] { return reply->done; });
      require(reply->status == 2, "changed output generation before Commit must fail with 2");
      require(bs->commitCount == 0, "must not send commit after output generation mismatch");
      require(bs->destroyed, "bridge must be destroyed on revalidation failure");
      require(fx.mockStreams.empty(), "no orphan streams after revalidation failure");
    }

    // 6. Unsettled logical output at Snapshot fails with 2.
    {
      fx.bridge.outputs["DP-1"].logicalSettled = false;
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/unsettled", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] { return reply->done; });
      require(reply->status == 2, "unsettled logical metadata at Snapshot must fail with 2");
      fx.bridge.outputs["DP-1"].logicalSettled = true;
    }

    // 7. Mismatched started mask & unexpected grant & commit timeout all fail with 2.
    {
      // Mismatched mask
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/bad_mask", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 1U); // prepared 3, started 1!
      fx.until([&] { return reply->done; });
      require(reply->status == 2 && bs->destroyed && fx.mockStreams.empty(), "mismatched mask must fail and clean up");
    }
    {
      // Unexpected grant when persistMode == 0
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/bad_grant", req, 0U);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onGrant(bs->lastCommitSerial, 2U, std::string(kUnsolicitedCredential));
      fx.until([&] { return reply->done; });
      require(reply->status == 2 && bs->destroyed && fx.mockStreams.empty(), "unexpected grant must fail and clean up");
    }
    {
      // Commit timeout (bridgeTimeoutMs = 120ms)
      const std::string req = fx.handle();
      auto reply = startCombined("/org/freedesktop/portal/desktop/session/1_1/commit_to", req);
      fx.until([&] { return fx.pendingChooser.has_value(); });
      const size_t prevSessions = fx.bridge.sessions.size();
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1")}, false});
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      // Do not reply to commit -> timeout fires.
      fx.until([&] { return reply->done; });
      require(reply->status == 2 && bs->destroyed && fx.mockStreams.empty(), "commit timeout must fail and clean up");
    }

    // 8. Synchronous bridge disconnect during beginPrepareInput (inside setPersistence and inside 1st of 2 addMonitor).
    {
      auto* hdmiPtr = reinterpret_cast<wl_output*>(uintptr_t{0x2002});
      fx.bridge.outputs["HDMI-A-1"] = xdpu::ResolvedOutput{
          .output = hdmiPtr,
          .generation = 2,
          .name = "HDMI-A-1",
          .x = 1920,
          .y = 0,
          .width = 1920,
          .height = 1080,
          .logicalSettled = true,
      };

      const auto startTwoMonitorCombined = [&](const std::string& path, uint32_t persistMode) {
        require(
            fx.call(
                  *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                  std::string("app.sync"), Dict{}
            )
                    ->status
                == 0,
            "CreateSession should succeed"
        );
        require(
            fx.call(
                  *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                  std::string("app.sync"), Dict{{"persist_mode", sdbus::Variant{persistMode}}}
            )->status
                == 0,
            "SelectDevices should succeed"
        );
        require(
            fx.call(
                  *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                  std::string("app.sync"), Dict{{"multiple", sdbus::Variant{true}}}
            )->status
                == 0,
            "SelectSources should succeed"
        );
        return fx.callAsync(
            *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
            std::string("app.sync"), std::string{}, Dict{}
        );
      };

      // 8a. Synchronous onClosed inside setPersistence().
      {
        const std::string path = "/org/freedesktop/portal/desktop/session/1_1/sync_close_persist";
        const int videoBefore = fx.videoStarts;
        const size_t prevSessions = fx.bridge.sessions.size();
        fx.bridge.onCreateSession = [](FakeBridgeSession& session) {
          session.onSetPersistence = [](FakeBridgeSession& bs) {
            if (auto cb = bs.events.onClosed) {
              cb(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT);
            }
          };
        };

        auto reply = startTwoMonitorCombined(path, 2U);
        fx.until([&] { return fx.pendingChooser.has_value(); });
        auto cb = std::move(fx.pendingChooser->callback);
        fx.pendingChooser.reset();
        cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1"), makeMonitorSelection("HDMI-A-1")}, false});

        fx.until([&] { return reply->done; });
        fx.pump();
        fx.bridge.onCreateSession = {};

        require(
            reply->count == 1 && reply->error.empty() && reply->status == 2,
            "sync close in setPersistence must fail once with status 2"
        );
        require(fx.bridge.sessions.size() == prevSessions + 1, "expected one bridge session");
        const auto bs = fx.bridge.latestSession();
        require(bs->persistenceSet, "setPersistence must have been invoked");
        require(bs->monitors.empty(), "zero addMonitor calls after synchronous close in setPersistence");
        require(bs->prepareCount == 0, "zero prepare calls after synchronous close in setPersistence");
        require(bs->destroyed, "bridge session must be destroyed");
        require(fx.videoStarts == videoBefore && fx.mockStreams.empty(), "zero streams created on sync close");
        require(
            fx.sessions->find(path, "app.sync", xdpu::SessionOwnerKind::RemoteDesktop) == nullptr,
            "session must be closed after sync close in setPersistence"
        );
      }

      // 8b. Synchronous onClosed inside 1st of 2 addMonitor() calls.
      {
        const std::string path = "/org/freedesktop/portal/desktop/session/1_1/sync_close_monitor";
        const int videoBefore = fx.videoStarts;
        const size_t prevSessions = fx.bridge.sessions.size();
        fx.bridge.onCreateSession = [](FakeBridgeSession& session) {
          session.onAddMonitor = [](FakeBridgeSession& bs) {
            if (bs.monitors.size() == 1) {
              if (auto cb = bs.events.onClosed) {
                cb(UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT);
              }
            }
          };
        };

        auto reply = startTwoMonitorCombined(path, 0U);
        fx.until([&] { return fx.pendingChooser.has_value(); });
        auto cb = std::move(fx.pendingChooser->callback);
        fx.pendingChooser.reset();
        cb({xdpu::ChooserStatus::Selected, {makeMonitorSelection("DP-1"), makeMonitorSelection("HDMI-A-1")}, false});

        fx.until([&] { return reply->done; });
        fx.pump();
        fx.bridge.onCreateSession = {};

        require(
            reply->count == 1 && reply->error.empty() && reply->status == 2,
            "sync close in addMonitor must fail once with status 2"
        );
        require(fx.bridge.sessions.size() == prevSessions + 1, "expected one bridge session");
        const auto bs = fx.bridge.latestSession();
        require(bs->monitors.size() == 1, "must abort before 2nd addMonitor after synchronous close in 1st addMonitor");
        require(bs->prepareCount == 0, "zero prepare calls after synchronous close in addMonitor");
        require(bs->destroyed, "bridge session must be destroyed");
        require(fx.videoStarts == videoBefore && fx.mockStreams.empty(), "zero streams created on sync close");
        require(
            fx.sessions->find(path, "app.sync", xdpu::SessionOwnerKind::RemoteDesktop) == nullptr,
            "session must be closed after sync close in addMonitor"
        );
      }
    }
  }

  void testConnectToEisAndFdOwnership() {
    PortalFixture fx(120);

    const auto startInputOnly = [&](const std::string& path, const std::string& appId) {
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{}
          )
                  ->status
              == 0,
          "SelectDevices should succeed"
      );
      const size_t prevSessions = fx.bridge.sessions.size();
      auto r = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path}, appId,
          std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return r->done; });
      require(r->status == 0, "Start should succeed");
      return bs;
    };

    // 1. ConnectToEIS success + duplicate during Connecting + duplicate after EisIssued + late FD closed without leak!
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/eis_ok";
      const auto bs = startInputOnly(p, "app.eis");
      const size_t baselineFds = countOpenFds();

      auto connect1 = fx.connectEisAsync(*fx.proxy, p, "app.eis");
      fx.until([&] { return bs->connectCount == 1; });

      // Duplicate ConnectToEIS while Connecting must fail without cancelling connect1.
      auto dupConnecting = fx.connectEisAsync(*fx.proxy, p, "app.eis");
      fx.until([&] { return dupConnecting->done; });
      require(
          dupConnecting->error == "org.freedesktop.portal.Error.Failed",
          "duplicate ConnectToEIS during Connecting must fail"
      );
      require(!connect1->done && !bs->destroyed, "duplicate ConnectToEIS must not disturb pending ConnectToEIS");

      // Mint a real socketpair and send one end over onEisFd.
      auto [peerFd, clientFd] = makeSocketPair();
      bs->events.onEisFd(bs->lastConnectSerial, sdbus::UnixFd{clientFd, sdbus::adopt_fd});
      fx.until([&] { return connect1->done; });
      require(connect1->error.empty() && connect1->fd.get() >= 0, "ConnectToEIS must return valid UnixFd");

      // Verify FD actually reaches the same socketpair peer!
      const char msg = 'X';
      require(::write(peerFd, &msg, 1) == 1, "write to peerFd failed");
      char received = 0;
      require(::read(connect1->fd.get(), &received, 1) == 1 && received == 'X', "transferred EIS FD must match peer");
      ::close(peerFd);
      connect1->fd.reset();

      // Duplicate ConnectToEIS after EisIssued must fail.
      auto dupIssued = fx.connectEisAsync(*fx.proxy, p, "app.eis");
      fx.until([&] { return dupIssued->done; });
      require(
          dupIssued->error == "org.freedesktop.portal.Error.Failed", "duplicate ConnectToEIS after EisIssued must fail"
      );

      // Late/stale FD delivered after EisIssued must be closed immediately without leaking!
      const size_t beforeStale = countOpenFds();
      auto [staleA, staleB] = makeSocketPair();
      bs->events.onEisFd(bs->lastConnectSerial + 99, sdbus::UnixFd{staleB, sdbus::adopt_fd});
      ::close(staleA);
      fx.pump();
      require(countOpenFds() == beforeStale, "stale FD delivered after EisIssued must not leak");
      require(countOpenFds() == baselineFds, "open FD count must return to baseline");

      fx.closeSession(p);
      fx.pump();
    }

    // 2. ConnectToEIS timeout closes session and emits Closed() once.
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/eis_timeout";
      const auto bs = startInputOnly(p, "app.to");
      auto sessProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{p});
      int closedSignals = 0;
      sessProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });
      fx.pump();

      auto connect = fx.connectEisAsync(*fx.proxy, p, "app.to");
      fx.until([&] { return connect->done; });
      require(connect->error == "org.freedesktop.portal.Error.Failed", "ConnectToEIS timeout must return Failed");
      fx.until([&] { return closedSignals == 1; });
      require(bs->destroyed, "ConnectToEIS timeout must destroy bridge session");
      require(
          fx.sessions->find(p, "app.to", xdpu::SessionOwnerKind::RemoteDesktop) == nullptr,
          "timed-out session must be closed"
      );
    }

    // 3. Unsolicited bridge closed() while Started closes session and emits Closed() once.
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/eis_closed";
      const auto bs = startInputOnly(p, "app.cl");
      auto sessProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{p});
      int closedSignals = 0;
      sessProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });
      fx.pump();

      bs->events.onClosed(8U /* emergency_stop */);
      fx.until([&] { return closedSignals == 1; });
      fx.pump();
      require(closedSignals == 1, "bridge closed must emit Closed() exactly once");
      require(bs->destroyed, "bridge closed must destroy bridge handle");
    }
  }

  void testTransientScopesAndFrontendReplacement() {
    PortalFixture fx;

    // 1. Mode-1 grant tracked even after session closes; app exit triggers bridge.expireScope(uniqueName)!
    {
      auto appConn = sdbus::createSessionBusConnection();
      const std::string uniqueName = std::string(appConn->getUniqueName());
      std::string component = uniqueName.substr(1);
      std::ranges::replace(component, '.', '_');
      const std::string p = "/org/freedesktop/portal/desktop/session/" + component + "/mode1";

      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.m1"), Dict{}
          )
                  ->status
              == 0,
          "mode1 CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.m1"), Dict{{"persist_mode", sdbus::Variant{uint32_t{1}}}}
          )->status
              == 0,
          "mode1 SelectDevices should succeed"
      );
      const size_t prevSessions = fx.bridge.sessions.size();
      auto r = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.m1"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onGrant(bs->lastCommitSerial, 1U, std::string(kTransientCredential));
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return r->done; });
      require(r->status == 0 && r->results.at("persist_mode").get<uint32_t>() == 1U, "mode1 Start should succeed");

      // Close session BEFORE app exits — scope must remain tracked!
      fx.closeSession(p);
      fx.pump();
      require(fx.bridge.expiredScopes.empty(), "closing session alone must not expire mode-1 scope");

      // Now disconnect app peer -> expireScope must fire!
      appConn.reset();
      fx.until([&] { return std::ranges::find(fx.bridge.expiredScopes, uniqueName) != fx.bridge.expiredScopes.end(); });
    }

    // 2. Frontend replacement closes live RD sessions (no Closed() signal) AND expires all tracked transient scopes.
    {
      fx.bridge.expiredScopes.clear();
      const std::string p = "/org/freedesktop/portal/desktop/session/1_99/fe_replace";
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.fe"), Dict{}
          )
                  ->status
              == 0,
          "fe_replace CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.fe"), Dict{{"persist_mode", sdbus::Variant{uint32_t{1}}}}
          )->status
              == 0,
          "fe_replace SelectDevices should succeed"
      );
      const size_t prevSessions = fx.bridge.sessions.size();
      auto r = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.fe"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onGrant(bs->lastCommitSerial, 1U, std::string(kFrontendTransientCredential));
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return r->done; });
      require(r->status == 0, "fe_replace Start should succeed");

      // Drop frontend connection -> NameOwnerChanged fires.
      fx.proxy.reset();
      fx.frontend.reset();
      fx.until([&] {
        return bs->destroyed && std::ranges::find(fx.bridge.expiredScopes, ":1.99") != fx.bridge.expiredScopes.end();
      });
    }
  }

  void testNotifyForwardingValidationAndHandoff() {
    PortalFixture fx;
    auto* dp1Ptr = reinterpret_cast<wl_output*>(uintptr_t{0x3001});
    auto* hdmiPtr = reinterpret_cast<wl_output*>(uintptr_t{0x3002});
    fx.bridge.outputs["DP-1"] = xdpu::ResolvedOutput{
        .output = dp1Ptr,
        .generation = 20,
        .name = "DP-1",
        .x = -1280,
        .y = 0,
        .width = 1280,
        .height = 720,
        .logicalSettled = true,
    };
    fx.bridge.outputs["HDMI-A-1"] = xdpu::ResolvedOutput{
        .output = hdmiPtr,
        .generation = 21,
        .name = "HDMI-A-1",
        .x = 0,
        .y = 0,
        .width = 1920,
        .height = 1080,
        .logicalSettled = true,
    };

    const auto startCombined = [&](const std::string& path, const std::string& appId, uint32_t deviceMask,
                                   const std::vector<std::string>& monitors) {
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{{"types", sdbus::Variant{deviceMask}}}
          )->status
              == 0,
          "SelectDevices should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kScreenCast, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path}, appId,
                Dict{{"multiple", sdbus::Variant{monitors.size() > 1}}}
          )->status
              == 0,
          "SelectSources should succeed"
      );

      // Phase::Configuring must reject Notify*.
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", sdbus::ObjectPath{path}, Dict{}, 1.0, 2.0)
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          "Notify during Configuring must fail"
      );

      const size_t prevSessions = fx.bridge.sessions.size();
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path}, appId,
          std::string{}, Dict{}
      );
      fx.until([&] { return fx.pendingChooser.has_value(); });

      // Phase::Starting must reject Notify*.
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", sdbus::ObjectPath{path}, Dict{}, 1.0, 2.0)
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          "Notify during Starting must fail"
      );

      std::vector<xdpu::Session::Selection> selections;
      selections.reserve(monitors.size());
      for (const auto& name : monitors) {
        selections.push_back(makeMonitorSelection(name));
      }
      auto cb = std::move(fx.pendingChooser->callback);
      fx.pendingChooser.reset();
      cb({xdpu::ChooserStatus::Selected, std::move(selections), false});

      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, deviceMask);
      fx.until([&] { return fx.pendingVideo.has_value(); });
      fx.completeVideoReady();
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, deviceMask);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "combined Start should succeed");

      std::vector<uint32_t> nodeIds;
      const auto streams = startReply->results.at("streams").get<std::vector<EncodedStream>>();
      nodeIds.reserve(streams.size());
      for (const auto& stream : streams) {
        nodeIds.push_back(std::get<0>(stream));
      }
      return std::pair{bs, nodeIds};
    };

    const auto startInputOnly = [&](const std::string& path, const std::string& appId, uint32_t deviceMask) {
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{}
          )
                  ->status
              == 0,
          "input-only CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path},
                appId, Dict{{"types", sdbus::Variant{deviceMask}}}
          )->status
              == 0,
          "input-only SelectDevices should succeed"
      );
      const size_t prevSessions = fx.bridge.sessions.size();
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{path}, appId,
          std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      auto bs = fx.bridge.latestSession();
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, deviceMask);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, deviceMask);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "input-only Start should succeed");
      return bs;
    };

    // 1. Multi-monitor combined session: all 7 Notify* methods forward exact values.
    const std::string pA = "/org/freedesktop/portal/desktop/session/1_1/notify_a";
    auto [bsA, streamsA] = startCombined(pA, "app.notifyA", 3U, {"DP-1", "HDMI-A-1"});
    require(streamsA.size() == 2, "expected 2 stream node IDs");
    const uint32_t dp1Node = streamsA[0];
    const uint32_t hdmiNode = streamsA[1];
    const sdbus::ObjectPath pathA{pA};

    // Start a second combined session to test foreign stream node ID rejection.
    const std::string pB = "/org/freedesktop/portal/desktop/session/1_1/notify_b";
    auto [bsB, streamsB] = startCombined(pB, "app.notifyB", 3U, {"DP-1"});
    require(streamsB.size() == 1 && streamsB[0] != dp1Node && streamsB[0] != hdmiNode, "foreign stream must differ");
    const uint32_t foreignNode = streamsB[0];

    // Forward all 7 Notify* methods on pA.
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", pathA, Dict{}, -12.5, 42.25)->error.empty(),
        "NotifyPointerMotion should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", pathA, Dict{}, 0.0, 0.0)->error.empty(),
        "NotifyPointerMotion zero should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", pathA, Dict{}, dp1Node, 0.0, 0.0)
            ->error.empty(),
        "NotifyPointerMotionAbsolute origin on monitor 0 should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", pathA, Dict{}, dp1Node, 640.5, 360.25)
            ->error.empty(),
        "NotifyPointerMotionAbsolute center on monitor 0 should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", pathA, Dict{}, hdmiNode, 1500.0, 900.0)
            ->error.empty(),
        "NotifyPointerMotionAbsolute on monitor 1 should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", pathA, Dict{}, int32_t{272}, uint32_t{1})
            ->error.empty(),
        "NotifyPointerButton press should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", pathA, Dict{}, int32_t{272}, uint32_t{0})
            ->error.empty(),
        "NotifyPointerButton release should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", pathA, Dict{}, int32_t{0}, uint32_t{1})
            ->error.empty(),
        "NotifyPointerButton code 0 should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxis", pathA, Dict{}, 1.5, -2.25)->error.empty(),
        "NotifyPointerAxis default finish should succeed"
    );
    require(
        fx.callVoid(
              *fx.proxy, kRemoteDesktop, "NotifyPointerAxis", pathA, Dict{{"finish", sdbus::Variant{false}}}, 0.25, 0.5
        )
            ->error.empty(),
        "NotifyPointerAxis finish=false should succeed"
    );
    require(
        fx.callVoid(
              *fx.proxy, kRemoteDesktop, "NotifyPointerAxis", pathA, Dict{{"finish", sdbus::Variant{true}}}, 0.0, 0.0
        )
            ->error.empty(),
        "NotifyPointerAxis finish=true should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", pathA, Dict{}, uint32_t{0}, int32_t{-3})
            ->error.empty(),
        "NotifyPointerAxisDiscrete vertical should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", pathA, Dict{}, uint32_t{1}, int32_t{2})
            ->error.empty(),
        "NotifyPointerAxisDiscrete horizontal should succeed"
    );
    require(
        fx.callVoid(
              *fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", pathA, Dict{}, uint32_t{0},
              std::numeric_limits<int32_t>::min() + 1
        )
            ->error.empty(),
        "NotifyPointerAxisDiscrete INT32_MIN+1 should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", pathA, Dict{}, int32_t{30}, uint32_t{1})
            ->error.empty(),
        "NotifyKeyboardKeycode press should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", pathA, Dict{}, int32_t{30}, uint32_t{0})
            ->error.empty(),
        "NotifyKeyboardKeycode release should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", pathA, Dict{}, int32_t{0}, uint32_t{1})
            ->error.empty(),
        "NotifyKeyboardKeycode 0 should succeed"
    );

    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeysym", pathA, Dict{}, int32_t{0x0061}, uint32_t{1})
            ->error.empty(),
        "NotifyKeyboardKeysym press should succeed"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeysym", pathA, Dict{}, int32_t{0x0061}, uint32_t{0})
            ->error.empty(),
        "NotifyKeyboardKeysym release should succeed"
    );

    require(
        bsA->motions.size() == 2 && bsA->motions[0].dx == -12.5 && bsA->motions[0].dy == 42.25,
        "forwarded relative motion mismatch"
    );
    require(
        bsA->absMotions.size() == 3
            && bsA->absMotions[0].monitorIndex == 0U
            && bsA->absMotions[0].x == 0.0
            && bsA->absMotions[0].y == 0.0
            && bsA->absMotions[1].monitorIndex == 0U
            && bsA->absMotions[1].x == 640.5
            && bsA->absMotions[1].y == 360.25
            && bsA->absMotions[2].monitorIndex == 1U
            && bsA->absMotions[2].x == 1500.0
            && bsA->absMotions[2].y == 900.0,
        "forwarded absolute motion monitorIndex/coords mismatch"
    );
    require(
        bsA->buttons.size() == 3
            && bsA->buttons[0].code == 272U
            && bsA->buttons[0].state == 1U
            && bsA->buttons[1].code == 272U
            && bsA->buttons[1].state == 0U
            && bsA->buttons[2].code == 0U
            && bsA->buttons[2].state == 1U,
        "forwarded button mismatch"
    );
    require(
        bsA->axes.size() == 3
            && bsA->axes[0].dx == 1.5
            && bsA->axes[0].dy == -2.25
            && !bsA->axes[0].finish
            && !bsA->axes[1].finish
            && bsA->axes[2].finish,
        "forwarded axis mismatch"
    );
    require(
        bsA->discreteAxes.size() == 3
            && bsA->discreteAxes[0].axis == 0U
            && bsA->discreteAxes[0].steps == -3
            && bsA->discreteAxes[1].axis == 1U
            && bsA->discreteAxes[1].steps == 2
            && bsA->discreteAxes[2].steps == std::numeric_limits<int32_t>::min() + 1,
        "forwarded discrete axis mismatch"
    );
    require(
        bsA->keycodes.size() == 3
            && bsA->keycodes[0].code == 30U
            && bsA->keycodes[0].state == 1U
            && bsA->keycodes[1].code == 30U
            && bsA->keycodes[1].state == 0U
            && bsA->keycodes[2].code == 0U,
        "forwarded keycode mismatch (must not add XKB +8)"
    );
    require(
        bsA->keysyms.size() == 2
            && bsA->keysyms[0].symbol == 0x0061U
            && bsA->keysyms[0].state == 1U
            && bsA->keysyms[1].symbol == 0x0061U
            && bsA->keysyms[1].state == 0U,
        "forwarded keysym mismatch"
    );
    require(bsB->totalNotifyCount() == 0, "unrelated session B must receive no events from A");

    // Touch remains rejected even on a Started combined session with valid stream.
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyTouchDown", pathA, Dict{}, dp1Node, uint32_t{0}, 10.0, 20.0)
                ->error
            == "org.freedesktop.portal.Error.NotSupported",
        "NotifyTouchDown must be rejected on Started session"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyTouchMotion", pathA, Dict{}, dp1Node, uint32_t{0}, 10.0, 20.0)
                ->error
            == "org.freedesktop.portal.Error.NotSupported",
        "NotifyTouchMotion must be rejected on Started session"
    );
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyTouchUp", pathA, Dict{}, uint32_t{0})->error
            == "org.freedesktop.portal.Error.NotSupported",
        "NotifyTouchUp must be rejected on Started session"
    );

    // 2. Strict validation failures must reject without forwarding or closing session A.
    bsA->clearNotifies();
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    const double infVal = std::numeric_limits<double>::infinity();
    const int32_t i32Min = std::numeric_limits<int32_t>::min();

    const auto expectInvalid = [&](const char* method, const Dict& opts, const char* why, auto&&... args) {
      const auto r = fx.callVoid(*fx.proxy, kRemoteDesktop, method, pathA, opts, args...);
      require(r->error == "org.freedesktop.portal.Error.InvalidArgument", why);
    };

    // Motion bounds
    expectInvalid("NotifyPointerMotion", Dict{}, "NaN dx must fail", nanVal, 0.0);
    expectInvalid("NotifyPointerMotion", Dict{}, "NaN dy must fail", 0.0, nanVal);
    expectInvalid("NotifyPointerMotion", Dict{}, "+Inf dx must fail", infVal, 0.0);
    expectInvalid("NotifyPointerMotion", Dict{}, "-Inf dy must fail", 0.0, -infVal);
    expectInvalid("NotifyPointerMotion", Dict{}, "wl_fixed overflow +dx must fail", 8000001.0, 0.0);
    expectInvalid("NotifyPointerMotion", Dict{}, "wl_fixed overflow -dy must fail", 0.0, -8000001.0);

    // MotionAbsolute stream & bounds
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "stream 0 must fail", uint32_t{0}, 10.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "unknown stream must fail", uint32_t{99999}, 10.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "foreign session stream must fail", foreignNode, 10.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "NaN abs x must fail", dp1Node, nanVal, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "Inf abs y must fail", dp1Node, 10.0, infVal);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "huge abs x must fail", dp1Node, 8000001.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "negative abs x must fail", dp1Node, -0.001, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "negative abs y must fail", dp1Node, 10.0, -1.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "x == width must fail (half-open)", dp1Node, 1280.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "y == height must fail (half-open)", dp1Node, 10.0, 720.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "HDMI coord on DP-1 must fail", dp1Node, 1500.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "x == width on HDMI must fail", hdmiNode, 1920.0, 10.0);
    expectInvalid("NotifyPointerMotionAbsolute", Dict{}, "y == height on HDMI must fail", hdmiNode, 10.0, 1080.0);

    // Button bounds
    expectInvalid("NotifyPointerButton", Dict{}, "negative button must fail", int32_t{-1}, uint32_t{1});
    expectInvalid("NotifyPointerButton", Dict{}, "INT32_MIN button must fail", i32Min, uint32_t{0});
    expectInvalid("NotifyPointerButton", Dict{}, "button state=2 must fail", int32_t{272}, uint32_t{2});

    // Axis bounds & finish type
    expectInvalid("NotifyPointerAxis", Dict{}, "NaN axis dx must fail", nanVal, 0.0);
    expectInvalid("NotifyPointerAxis", Dict{}, "Inf axis dy must fail", 0.0, infVal);
    expectInvalid("NotifyPointerAxis", Dict{}, "overflow axis dx must fail", 8000001.0, 0.0);
    expectInvalid(
        "NotifyPointerAxis", Dict{{"finish", sdbus::Variant{uint32_t{1}}}}, "non-bool finish (uint) must fail", 0.0, 1.0
    );
    expectInvalid(
        "NotifyPointerAxis", Dict{{"finish", sdbus::Variant{std::string{"true"}}}}, "non-bool finish (str) must fail",
        0.0, 1.0
    );

    // AxisDiscrete bounds
    expectInvalid("NotifyPointerAxisDiscrete", Dict{}, "axis=2 must fail", uint32_t{2}, int32_t{1});
    expectInvalid("NotifyPointerAxisDiscrete", Dict{}, "axis=99 must fail", uint32_t{99}, int32_t{1});
    expectInvalid("NotifyPointerAxisDiscrete", Dict{}, "steps=INT32_MIN must fail", uint32_t{0}, i32Min);

    // Keycode bounds
    expectInvalid("NotifyKeyboardKeycode", Dict{}, "negative keycode must fail", int32_t{-1}, uint32_t{1});
    expectInvalid("NotifyKeyboardKeycode", Dict{}, "INT32_MIN keycode must fail", i32Min, uint32_t{0});
    expectInvalid("NotifyKeyboardKeycode", Dict{}, "keycode state=2 must fail", int32_t{30}, uint32_t{2});

    // Keysym bounds
    expectInvalid("NotifyKeyboardKeysym", Dict{}, "keysym=0 (NoSymbol) must fail", int32_t{0}, uint32_t{1});
    expectInvalid("NotifyKeyboardKeysym", Dict{}, "negative keysym must fail", int32_t{-1}, uint32_t{1});
    expectInvalid("NotifyKeyboardKeysym", Dict{}, "INT32_MIN keysym must fail", i32Min, uint32_t{0});
    expectInvalid("NotifyKeyboardKeysym", Dict{}, "keysym state=2 must fail", int32_t{0x61}, uint32_t{2});

    require(bsA->totalNotifyCount() == 0, "invalid Notify* calls must forward nothing to bridge");
    require(!bsA->destroyed, "invalid Notify* calls must not destroy healthy session");

    // Still healthy: valid Notify still forwards.
    require(
        fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", pathA, Dict{}, 3.0, 4.0)->error.empty(),
        "session A must remain usable after validation rejections"
    );
    require(bsA->motions.size() == 1, "valid Notify after rejections must forward");

    // 3. Atomic handoff: ConnectToEIS -> Connecting immediately freezes all 7 Notify*, and EisIssued keeps them
    // rejected.
    bsA->clearNotifies();
    auto connectReply = fx.connectEisAsync(*fx.proxy, pA, "app.notifyA");
    fx.until([&] { return bsA->connectCount == 1; });

    const auto expectAllSevenFailed = [&](const char* phaseLabel) {
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", pathA, Dict{}, 1.0, 1.0)->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", pathA, Dict{}, dp1Node, 10.0, 10.0)
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", pathA, Dict{}, int32_t{272}, uint32_t{1})->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxis", pathA, Dict{}, 1.0, 0.0)->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", pathA, Dict{}, uint32_t{0}, int32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", pathA, Dict{}, int32_t{30}, uint32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeysym", pathA, Dict{}, int32_t{0x61}, uint32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          phaseLabel
      );
    };

    // During Connecting (before eis_fd arrives):
    expectAllSevenFailed("Notify* must fail atomically in Phase::Connecting");
    require(bsA->totalNotifyCount() == 0, "no Notify* may forward during Connecting");

    auto [peerFd, clientFd] = makeSocketPair();
    bsA->events.onEisFd(bsA->lastConnectSerial, sdbus::UnixFd{clientFd, sdbus::adopt_fd});
    fx.until([&] { return connectReply->done; });
    require(connectReply->error.empty() && connectReply->fd.get() >= 0, "ConnectToEIS should succeed");
    ::close(peerFd);
    connectReply->fd.reset();

    // After EisIssued:
    expectAllSevenFailed("Notify* must fail in Phase::EisIssued");
    require(bsA->totalNotifyCount() == 0, "no Notify* may forward after EisIssued");

    // 4. Device-mask enforcement & input-only absolute rejection.
    {
      // Keyboard-only (mask 1)
      const std::string pKbd = "/org/freedesktop/portal/desktop/session/1_1/notify_kbd";
      const auto bsKbd = startInputOnly(pKbd, "app.kbd", 1U);
      const sdbus::ObjectPath kbdPath{pKbd};

      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", kbdPath, Dict{}, int32_t{30}, uint32_t{1})
              ->error.empty(),
          "keyboard-only must allow NotifyKeyboardKeycode"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeysym", kbdPath, Dict{}, int32_t{0x61}, uint32_t{1})
              ->error.empty(),
          "keyboard-only must allow NotifyKeyboardKeysym"
      );
      require(bsKbd->keycodes.size() == 1 && bsKbd->keysyms.size() == 1, "keyboard events must forward");

      bsKbd->clearNotifies();
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", kbdPath, Dict{}, 1.0, 2.0)->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "keyboard-only must reject NotifyPointerMotion"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", kbdPath, Dict{}, dp1Node, 10.0, 10.0)
                  ->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "keyboard-only must reject NotifyPointerMotionAbsolute"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", kbdPath, Dict{}, int32_t{272}, uint32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "keyboard-only must reject NotifyPointerButton"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxis", kbdPath, Dict{}, 0.0, 1.0)->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "keyboard-only must reject NotifyPointerAxis"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", kbdPath, Dict{}, uint32_t{0}, int32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "keyboard-only must reject NotifyPointerAxisDiscrete"
      );
      require(bsKbd->totalNotifyCount() == 0, "rejected pointer Notify* on keyboard-only must not forward");
      fx.closeSession(pKbd);
    }

    {
      // Pointer-only (mask 2, input-only)
      const std::string pPtr = "/org/freedesktop/portal/desktop/session/1_1/notify_ptr";
      const auto bsPtr = startInputOnly(pPtr, "app.ptr", 2U);
      const sdbus::ObjectPath ptrPath{pPtr};

      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", ptrPath, Dict{}, 5.0, -5.0)->error.empty(),
          "pointer-only must allow NotifyPointerMotion"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerButton", ptrPath, Dict{}, int32_t{273}, uint32_t{1})
              ->error.empty(),
          "pointer-only must allow NotifyPointerButton"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxis", ptrPath, Dict{}, 0.0, 2.0)->error.empty(),
          "pointer-only must allow NotifyPointerAxis"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerAxisDiscrete", ptrPath, Dict{}, uint32_t{1}, int32_t{1})
              ->error.empty(),
          "pointer-only must allow NotifyPointerAxisDiscrete"
      );
      require(bsPtr->totalNotifyCount() == 4, "pointer events must forward");

      bsPtr->clearNotifies();
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotionAbsolute", ptrPath, Dict{}, dp1Node, 10.0, 10.0)
                  ->error
              == "org.freedesktop.portal.Error.Failed",
          "input-only pointer session must reject NotifyPointerMotionAbsolute"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeycode", ptrPath, Dict{}, int32_t{30}, uint32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "pointer-only must reject NotifyKeyboardKeycode"
      );
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyKeyboardKeysym", ptrPath, Dict{}, int32_t{0x61}, uint32_t{1})
                  ->error
              == "org.freedesktop.portal.Error.NotAllowed",
          "pointer-only must reject NotifyKeyboardKeysym"
      );
      require(bsPtr->totalNotifyCount() == 0, "rejected Notify* on pointer-only must not forward");

      // Closed session must reject Notify*.
      fx.closeSession(pPtr);
      fx.pump();
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", ptrPath, Dict{}, 1.0, 1.0)->error
              == "org.freedesktop.portal.Error.Failed",
          "closed session must reject Notify*"
      );
    }

    // 5. ScreenCast-owned session must reject Notify* without closing it.
    {
      const std::string pSc = "/org/freedesktop/portal/desktop/session/1_1/notify_sc";
      require(
          fx.call(
                *fx.proxy, kScreenCast, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{pSc},
                std::string("app.sc"), Dict{}
          )
                  ->status
              == 0,
          "ScreenCast CreateSession should succeed"
      );
      const auto scSession = fx.sessions->find(pSc, "app.sc", xdpu::SessionOwnerKind::ScreenCast);
      require(scSession != nullptr, "ScreenCast session must exist");
      require(
          fx.callVoid(*fx.proxy, kRemoteDesktop, "NotifyPointerMotion", sdbus::ObjectPath{pSc}, Dict{}, 1.0, 1.0)->error
              == "org.freedesktop.portal.Error.Failed",
          "Notify* must reject ScreenCast-owned session"
      );
      require(!scSession->closed(), "rejected Notify* must not close ScreenCast session");
      fx.closeSession(pSc);
    }

    fx.closeSession(pA);
    fx.closeSession(pB);
    fx.pump();
  }

  // --- Real Wayland server test for WaylandContext + WaylandRemoteDesktopBridge ---

  struct FakeWaylandServer {
    struct OutputObj {
      std::string name;
      int32_t logicalX = 0;
      int32_t logicalY = 0;
      int32_t logicalW = 0;
      int32_t logicalH = 0;
      bool sendLogical = true;
      wl_global* global = nullptr;
      std::vector<wl_resource*> resources;
    };

    struct RdSessionObj {
      struct WireMotion {
        double dx = 0.0;
        double dy = 0.0;
      };
      struct WireMotionAbs {
        uint32_t monitorIndex = 0;
        double x = 0.0;
        double y = 0.0;
      };
      struct WireButton {
        uint32_t code = 0;
        uint32_t state = 0;
      };
      struct WireAxis {
        double dx = 0.0;
        double dy = 0.0;
        uint32_t finish = 0;
      };
      struct WireAxisDiscrete {
        uint32_t axis = 0;
        int32_t steps = 0;
      };
      struct WireKeycode {
        uint32_t code = 0;
        uint32_t state = 0;
      };
      struct WireKeysym {
        uint32_t symbol = 0;
        uint32_t state = 0;
      };

      wl_resource* resource = nullptr;
      bool destroyed = false;
      uint32_t persistMode = 0;
      std::string credential;
      std::string appInstance;
      std::vector<std::string> monitorIds;
      uint32_t prepareSerial = 0;
      uint32_t commitSerial = 0;
      uint32_t connectSerial = 0;
      std::vector<WireMotion> motions;
      std::vector<WireMotionAbs> absMotions;
      std::vector<WireButton> buttons;
      std::vector<WireAxis> axes;
      std::vector<WireAxisDiscrete> discreteAxes;
      std::vector<WireKeycode> keycodes;
      std::vector<WireKeysym> keysyms;
    };

    std::filesystem::path runtimeDir;
    std::string socketName;
    wl_display* display = nullptr;
    wl_global* xdgOutMgrGlobal = nullptr;
    wl_global* rdMgrGlobal = nullptr;
    std::vector<std::unique_ptr<OutputObj>> outputs;
    std::vector<std::unique_ptr<RdSessionObj>> sessions;
    std::vector<std::string> expiredScopes;

    FakeWaylandServer() {
      std::array<char, 64> tmpl{};
      std::string_view("/tmp/xdpu-rd-wl-XXXXXX").copy(tmpl.data(), tmpl.size());
      const char* created = ::mkdtemp(tmpl.data());
      require(created != nullptr, "mkdtemp for Wayland runtime dir failed");
      runtimeDir = created;
      ::setenv("XDG_RUNTIME_DIR", runtimeDir.c_str(), 1);

      display = wl_display_create();
      require(display != nullptr, "wl_display_create failed");
      const char* sock = wl_display_add_socket_auto(display);
      require(sock != nullptr, "wl_display_add_socket_auto failed");
      socketName = sock;
      ::setenv("WAYLAND_DISPLAY", socketName.c_str(), 1);

      xdgOutMgrGlobal = wl_global_create(display, &zxdg_output_manager_v1_interface, 3, this, bindXdgOutputMgr);
      rdMgrGlobal = wl_global_create(display, &umbriel_remote_desktop_manager_v1_interface, 1, this, bindRdMgr);
    }

    ~FakeWaylandServer() {
      for (auto& out : outputs) {
        if (out->global != nullptr) {
          wl_global_destroy(out->global);
        }
      }
      if (rdMgrGlobal != nullptr) {
        wl_global_destroy(rdMgrGlobal);
      }
      if (xdgOutMgrGlobal != nullptr) {
        wl_global_destroy(xdgOutMgrGlobal);
      }
      if (display != nullptr) {
        wl_display_destroy(display);
      }
      ::unsetenv("WAYLAND_DISPLAY");
      std::error_code ec;
      std::filesystem::remove_all(runtimeDir, ec);
    }

    OutputObj* addOutput(std::string name, int32_t lx, int32_t ly, int32_t lw, int32_t lh, bool sendLogical = true) {
      auto out = std::make_unique<OutputObj>();
      out->name = std::move(name);
      out->logicalX = lx;
      out->logicalY = ly;
      out->logicalW = lw;
      out->logicalH = lh;
      out->sendLogical = sendLogical;
      out->global = wl_global_create(display, &wl_output_interface, 4, out.get(), bindOutput);
      auto* ptr = out.get();
      outputs.push_back(std::move(out));
      return ptr;
    }

    void removeOutput(OutputObj* out) {
      if (out->global != nullptr) {
        wl_global_destroy(out->global);
        out->global = nullptr;
      }
    }

    void dispatch() {
      wl_event_loop* evLoop = wl_display_get_event_loop(display);
      wl_event_loop_dispatch(evLoop, 0);
      wl_display_flush_clients(display);
    }

    static void bindOutput(wl_client* client, void* data, uint32_t version, uint32_t id) {
      auto* out = static_cast<OutputObj*>(data);
      wl_resource* res = wl_resource_create(client, &wl_output_interface, static_cast<int>(std::min(version, 4U)), id);
      wl_resource_set_implementation(res, nullptr, out, nullptr);
      out->resources.push_back(res);
      wl_output_send_name(res, out->name.c_str());
      wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT, 1920, 1080, 60000);
      wl_output_send_done(res);
    }

    static void xdgOutputDestroy(wl_client*, wl_resource* res) { wl_resource_destroy(res); }
    static constexpr struct zxdg_output_v1_interface kXdgOutImpl = {.destroy = xdgOutputDestroy};

    static void xdgMgrDestroy(wl_client*, wl_resource* res) { wl_resource_destroy(res); }
    static void xdgMgrGetOutput(wl_client* client, wl_resource* res, uint32_t id, wl_resource* outputRes) {
      auto* out = static_cast<OutputObj*>(wl_resource_get_user_data(outputRes));
      wl_resource* xdgRes = wl_resource_create(client, &zxdg_output_v1_interface, wl_resource_get_version(res), id);
      wl_resource_set_implementation(xdgRes, &kXdgOutImpl, out, nullptr);
      if (out != nullptr && out->sendLogical) {
        zxdg_output_v1_send_logical_position(xdgRes, out->logicalX, out->logicalY);
        zxdg_output_v1_send_logical_size(xdgRes, out->logicalW, out->logicalH);
        wl_output_send_done(outputRes);
      }
    }
    static constexpr struct zxdg_output_manager_v1_interface kXdgMgrImpl = {
        .destroy = xdgMgrDestroy,
        .get_xdg_output = xdgMgrGetOutput,
    };
    static void bindXdgOutputMgr(wl_client* client, void* data, uint32_t version, uint32_t id) {
      wl_resource* res =
          wl_resource_create(client, &zxdg_output_manager_v1_interface, static_cast<int>(std::min(version, 3U)), id);
      wl_resource_set_implementation(res, &kXdgMgrImpl, data, nullptr);
    }

    static void rdSessDestroy(wl_client*, wl_resource* res) {
      if (auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res))) {
        s->destroyed = true;
        s->resource = nullptr;
      }
      wl_resource_destroy(res);
    }
    static void rdSessSetPersistence(wl_client*, wl_resource* res, uint32_t mode, const char* cred, const char* inst) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->persistMode = mode;
      s->credential = cred != nullptr ? cred : "";
      s->appInstance = inst != nullptr ? inst : "";
    }
    static void rdSessAddMonitor(
        wl_client*, wl_resource* res, wl_resource*, const char* mappingId, int32_t, int32_t, uint32_t, uint32_t
    ) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->monitorIds.emplace_back(mappingId != nullptr ? mappingId : "");
    }
    static void rdSessPrepare(wl_client*, wl_resource* res, uint32_t serial, const char*, uint32_t) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->prepareSerial = serial;
    }
    static void rdSessCommit(wl_client*, wl_resource* res, uint32_t serial) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->commitSerial = serial;
    }
    static void rdSessConnectEis(wl_client*, wl_resource* res, uint32_t serial) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->connectSerial = serial;
    }
    static void rdSessMotion(wl_client*, wl_resource* res, wl_fixed_t dx, wl_fixed_t dy) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->motions.push_back({.dx = wl_fixed_to_double(dx), .dy = wl_fixed_to_double(dy)});
    }
    static void rdSessMotionAbs(wl_client*, wl_resource* res, uint32_t monitorIndex, wl_fixed_t x, wl_fixed_t y) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->absMotions.push_back({.monitorIndex = monitorIndex, .x = wl_fixed_to_double(x), .y = wl_fixed_to_double(y)});
    }
    static void rdSessButton(wl_client*, wl_resource* res, uint32_t code, uint32_t state) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->buttons.push_back({.code = code, .state = state});
    }
    static void rdSessAxis(wl_client*, wl_resource* res, wl_fixed_t dx, wl_fixed_t dy, uint32_t finish) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->axes.push_back({.dx = wl_fixed_to_double(dx), .dy = wl_fixed_to_double(dy), .finish = finish});
    }
    static void rdSessAxisDiscrete(wl_client*, wl_resource* res, uint32_t axis, int32_t steps) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->discreteAxes.push_back({.axis = axis, .steps = steps});
    }
    static void rdSessKeycode(wl_client*, wl_resource* res, uint32_t code, uint32_t state) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->keycodes.push_back({.code = code, .state = state});
    }
    static void rdSessKeysym(wl_client*, wl_resource* res, uint32_t symbol, uint32_t state) {
      auto* s = static_cast<RdSessionObj*>(wl_resource_get_user_data(res));
      s->keysyms.push_back({.symbol = symbol, .state = state});
    }

    static constexpr struct umbriel_remote_desktop_session_v1_interface kRdSessImpl = {
        .destroy = rdSessDestroy,
        .set_persistence = rdSessSetPersistence,
        .add_monitor = rdSessAddMonitor,
        .prepare = rdSessPrepare,
        .commit = rdSessCommit,
        .connect_eis = rdSessConnectEis,
        .motion = rdSessMotion,
        .motion_absolute = rdSessMotionAbs,
        .button = rdSessButton,
        .axis = rdSessAxis,
        .axis_discrete = rdSessAxisDiscrete,
        .keycode = rdSessKeycode,
        .keysym = rdSessKeysym,
    };

    static void rdMgrDestroy(wl_client*, wl_resource* res) { wl_resource_destroy(res); }
    static void rdMgrCreateSession(wl_client* client, wl_resource* res, uint32_t id) {
      auto* srv = static_cast<FakeWaylandServer*>(wl_resource_get_user_data(res));
      auto s = std::make_unique<RdSessionObj>();
      s->resource = wl_resource_create(client, &umbriel_remote_desktop_session_v1_interface, 1, id);
      wl_resource_set_implementation(s->resource, &kRdSessImpl, s.get(), nullptr);
      srv->sessions.push_back(std::move(s));
    }
    static void rdMgrExpireScope(wl_client*, wl_resource* res, const char* inst) {
      auto* srv = static_cast<FakeWaylandServer*>(wl_resource_get_user_data(res));
      srv->expiredScopes.emplace_back(inst != nullptr ? inst : "");
    }

    static constexpr struct umbriel_remote_desktop_manager_v1_interface kRdMgrImpl = {
        .destroy = rdMgrDestroy,
        .create_session = rdMgrCreateSession,
        .expire_scope = rdMgrExpireScope,
    };

    static void bindRdMgr(wl_client* client, void* data, uint32_t version, uint32_t id) {
      wl_resource* res = wl_resource_create(
          client, &umbriel_remote_desktop_manager_v1_interface, static_cast<int>(std::min(version, 1U)), id
      );
      wl_resource_set_implementation(res, &kRdMgrImpl, data, nullptr);
    }
  };

  void testWaylandBridgeAndOutputGenerations() {
    FakeWaylandServer srv;
    auto* dp1 = srv.addOutput("DP-1", -1280, 0, 1280, 720, true);
    srv.addOutput("DP-UNSETTLED", 0, 0, 0, 0, false);

    xdpu::Loop loop;
    wl_event_loop* srvEvLoop = wl_display_get_event_loop(srv.display);
    const int srvFd = wl_event_loop_get_fd(srvEvLoop);
    const int srvWatch = loop.addFd(srvFd, EPOLLIN, [&](uint32_t) { srv.dispatch(); });
    require(srvWatch != 0, "failed to watch fake Wayland server fd");

    // WaylandContext constructor performs two roundtrips; drive server on a short helper thread during construction.
    // Wait: instead of threads, WaylandContext::roundtrip() blocks until server replies, so run a quick helper thread
    // ONLY during WaylandContext construction, then join immediately before single-threaded loop driving.
    std::atomic<bool> stopSrvThread{false};
    std::unique_ptr<xdpu::WaylandContext> wayland;
    {
      std::thread srvThread([&] {
        while (!stopSrvThread.load()) {
          wl_event_loop_dispatch(srvEvLoop, 5);
          wl_display_flush_clients(srv.display);
        }
      });
      wayland = std::make_unique<xdpu::WaylandContext>(loop);
      stopSrvThread.store(true);
      srvThread.join();
    }

    auto pumpBoth = [&] {
      srv.dispatch();
      require(loop.addTimer(2, [&] { loop.quit(); }) != 0, "timer failed");
      loop.run();
      srv.dispatch();
    };

    require(wayland->connected(), "WaylandContext should connect to fake Wayland server");
    require(wayland->hasRemoteDesktop(), "WaylandContext should bind umbriel_remote_desktop_manager_v1");

    // 1. Check settled vs unsettled outputs and generation increment on unplug/replug.
    const auto resolvedDp1 = wayland->resolveOutput("DP-1");
    require(resolvedDp1.has_value() && resolvedDp1->logicalSettled, "DP-1 must be logically settled");
    require(
        resolvedDp1->output != nullptr
            && resolvedDp1->x == -1280
            && resolvedDp1->y == 0
            && resolvedDp1->width == 1280
            && resolvedDp1->height == 720
            && resolvedDp1->generation > 0,
        "DP-1 resolved logical geometry must match"
    );

    const auto unsettled = wayland->resolveOutput("DP-UNSETTLED");
    require(unsettled.has_value() && !unsettled->logicalSettled, "DP-UNSETTLED must report logicalSettled=false");
    require(unsettled->width == 0 && unsettled->height == 0, "unsettled output must not substitute raw mode pixels");

    // Unplug & replug DP-1 -> new generation!
    const uint64_t gen1 = resolvedDp1->generation;
    srv.removeOutput(dp1);
    for (int i = 0; i < 10 && wayland->resolveOutput("DP-1").has_value(); ++i) {
      pumpBoth();
    }
    require(!wayland->resolveOutput("DP-1").has_value(), "unplugged DP-1 should disappear");

    srv.addOutput("DP-1", -1280, 0, 1280, 720, true);
    for (int i = 0; i < 20; ++i) {
      pumpBoth();
      if (const auto r = wayland->resolveOutput("DP-1"); r && r->logicalSettled) {
        break;
      }
    }
    const auto resolvedDp1Again = wayland->resolveOutput("DP-1");
    require(
        resolvedDp1Again.has_value() && resolvedDp1Again->logicalSettled && resolvedDp1Again->generation > gen1,
        "replugged DP-1 must have a strictly newer generation"
    );

    // 2. Test WaylandRemoteDesktopBridge roundtrip events + eis_fd ownership & zero FD leaks!
    xdpu::WaylandRemoteDesktopBridge bridge(*wayland);
    require(bridge.available(), "WaylandRemoteDesktopBridge must be available");

    const size_t baselineFds = countOpenFds();
    auto session = bridge.createSession();
    require(session != nullptr, "bridge.createSession should succeed");

    bool gotPrepared = false;
    bool gotGrant = false;
    bool gotStarted = false;
    sdbus::UnixFd gotFd;
    session->setEvents({
        .onPrepared =
            [&](uint32_t serial, uint32_t status, uint32_t dev) {
              require(serial == 1U && status == 0U && dev == 3U, "unexpected prepared event");
              gotPrepared = true;
            },
        .onGrant =
            [&](uint32_t serial, uint32_t mode, const std::string& cred) {
              require(serial == 2U && mode == 1U && cred == kWaylandGrantCredential, "unexpected grant event");
              gotGrant = true;
            },
        .onStarted =
            [&](uint32_t serial, uint32_t status, uint32_t dev) {
              require(serial == 2U && status == 0U && dev == 3U, "unexpected started event");
              gotStarted = true;
            },
        .onEisFd =
            [&](uint32_t serial, sdbus::UnixFd fd) {
              require(serial == 3U && fd.get() >= 0, "unexpected eis_fd event");
              gotFd = std::move(fd);
            },
        .onFailed = {},
        .onClosed = {},
    });

    session->setPersistence(1U, kWaylandInCredential, ":1.55");
    session->addMonitor({
        .output = resolvedDp1Again->output,
        .generation = resolvedDp1Again->generation,
        .mappingId = "DP-1",
        .x = -1280,
        .y = 0,
        .width = 1280,
        .height = 720,
    });
    session->prepare(1U, "app.wl", 3U);
    for (int i = 0; i < 20 && (srv.sessions.empty() || srv.sessions[0]->prepareSerial == 0); ++i) {
      pumpBoth();
    }
    require(!srv.sessions.empty() && srv.sessions[0]->prepareSerial == 1U, "server should receive prepare");
    require(
        srv.sessions[0]->persistMode == 1U
            && srv.sessions[0]->credential == kWaylandInCredential
            && srv.sessions[0]->appInstance == ":1.55",
        "server should receive set_persistence"
    );
    require(
        srv.sessions[0]->monitorIds.size() == 1 && srv.sessions[0]->monitorIds[0] == "DP-1",
        "server should receive add_monitor"
    );

    umbriel_remote_desktop_session_v1_send_prepared(srv.sessions[0]->resource, 1U, 0U, 3U);
    for (int i = 0; i < 20 && !gotPrepared; ++i) {
      pumpBoth();
    }
    require(gotPrepared, "client should receive prepared event");

    session->commit(2U);
    for (int i = 0; i < 20 && srv.sessions[0]->commitSerial == 0; ++i) {
      pumpBoth();
    }
    umbriel_remote_desktop_session_v1_send_grant(
        srv.sessions[0]->resource, 2U, 1U, std::string(kWaylandGrantCredential).c_str()
    );
    umbriel_remote_desktop_session_v1_send_started(srv.sessions[0]->resource, 2U, 0U, 3U);
    for (int i = 0; i < 20 && !(gotGrant && gotStarted); ++i) {
      pumpBoth();
    }
    require(gotGrant && gotStarted, "client should receive grant and started events");

    // Verify all 7 notify* wire requests arrive intact at the real Wayland server!
    session->notifyMotion(-12.5, 42.25);
    session->notifyMotion(std::numeric_limits<double>::quiet_NaN(), 1.0); // safely dropped before wl_fixed
    session->notifyMotionAbsolute(0U, 640.25, 360.5);
    session->notifyButton(272U, 1U);
    session->notifyAxis(1.5, -2.25, false);
    session->notifyAxis(0.0, 0.0, true);
    session->notifyAxisDiscrete(1U, -3);
    session->notifyKeycode(30U, 1U);
    session->notifyKeysym(0x0061U, 1U);
    for (int i = 0; i < 20 && srv.sessions[0]->keysyms.empty(); ++i) {
      pumpBoth();
    }
    require(
        srv.sessions[0]->motions.size() == 1
            && srv.sessions[0]->motions[0].dx == -12.5
            && srv.sessions[0]->motions[0].dy == 42.25,
        "Wayland server should receive exact motion request"
    );
    require(
        srv.sessions[0]->absMotions.size() == 1
            && srv.sessions[0]->absMotions[0].monitorIndex == 0U
            && srv.sessions[0]->absMotions[0].x == 640.25
            && srv.sessions[0]->absMotions[0].y == 360.5,
        "Wayland server should receive exact motion_absolute request"
    );
    require(
        srv.sessions[0]->buttons.size() == 1
            && srv.sessions[0]->buttons[0].code == 272U
            && srv.sessions[0]->buttons[0].state == 1U,
        "Wayland server should receive exact button request"
    );
    require(
        srv.sessions[0]->axes.size() == 2
            && srv.sessions[0]->axes[0].dx == 1.5
            && srv.sessions[0]->axes[0].dy == -2.25
            && srv.sessions[0]->axes[0].finish == 0U
            && srv.sessions[0]->axes[1].dx == 0.0
            && srv.sessions[0]->axes[1].dy == 0.0
            && srv.sessions[0]->axes[1].finish == 1U,
        "Wayland server should receive exact axis requests"
    );
    require(
        srv.sessions[0]->discreteAxes.size() == 1
            && srv.sessions[0]->discreteAxes[0].axis == 1U
            && srv.sessions[0]->discreteAxes[0].steps == -3,
        "Wayland server should receive exact axis_discrete request"
    );
    require(
        srv.sessions[0]->keycodes.size() == 1
            && srv.sessions[0]->keycodes[0].code == 30U
            && srv.sessions[0]->keycodes[0].state == 1U,
        "Wayland server should receive exact keycode request"
    );
    require(
        srv.sessions[0]->keysyms.size() == 1
            && srv.sessions[0]->keysyms[0].symbol == 0x0061U
            && srv.sessions[0]->keysyms[0].state == 1U,
        "Wayland server should receive exact keysym request"
    );

    session->connectEis(3U);
    for (int i = 0; i < 20 && srv.sessions[0]->connectSerial == 0; ++i) {
      pumpBoth();
    }
    auto [peerFd, sendFd] = makeSocketPair();
    umbriel_remote_desktop_session_v1_send_eis_fd(srv.sessions[0]->resource, 3U, sendFd);
    ::close(sendFd); // Compositor closes its local copy right after marshalling.
    for (int i = 0; i < 20 && gotFd.get() < 0; ++i) {
      pumpBoth();
    }
    require(gotFd.get() >= 0, "client should receive and adopt eis_fd");
    const char ping = 'Z';
    require(::write(peerFd, &ping, 1) == 1, "write to peerFd failed");
    char pong = 0;
    require(::read(gotFd.get(), &pong, 1) == 1 && pong == 'Z', "received eis_fd must talk to server peer");
    ::close(peerFd);
    gotFd.reset();

    // Send an extra stale eis_fd with no callback installed -> must still be adopted and closed without leaking!
    session->setEvents({});
    auto [stalePeer, staleSend] = makeSocketPair();
    umbriel_remote_desktop_session_v1_send_eis_fd(srv.sessions[0]->resource, 99U, staleSend);
    ::close(staleSend);
    for (int i = 0; i < 10; ++i) {
      pumpBoth();
    }
    ::close(stalePeer);
    require(countOpenFds() == baselineFds, "Wayland listener must close unhandled eis_fd without leaking");

    bridge.expireScope(":1.55");
    session->destroy();
    for (int i = 0; i < 20 && (srv.expiredScopes.empty() || !srv.sessions[0]->destroyed); ++i) {
      pumpBoth();
    }
    require(srv.expiredScopes.size() == 1 && srv.expiredScopes[0] == ":1.55", "server should receive expire_scope");
    require(srv.sessions[0]->destroyed, "server should receive session destroy");

    // 3. Verify WaylandRemoteDesktopBridge unavailable / flush-disconnect notifies onClosed once and stays safe.
    {
      auto sess2 = bridge.createSession();
      require(sess2 != nullptr, "second bridge session should succeed");
      int closedCount = 0;
      uint32_t closedReason = 0;
      sess2->setEvents({
          .onPrepared = {},
          .onGrant = {},
          .onStarted = {},
          .onEisFd = {},
          .onFailed = {},
          .onClosed = [&](uint32_t reason) {
            ++closedCount;
            closedReason = reason;
            sess2->destroy();
          },
      });
      wl_global_destroy(srv.rdMgrGlobal);
      srv.rdMgrGlobal = nullptr;
      for (int i = 0; i < 20 && closedCount == 0; ++i) {
        pumpBoth();
      }
      require(
          closedCount == 1 && closedReason == UMBRIEL_REMOTE_DESKTOP_SESSION_V1_REASON_TRANSPORT,
          "global removal must fire onClosed once with transport reason"
      );
      require(!bridge.available(), "bridge must become unavailable after global removal");
      // Post-destroy / post-unavailable writes and destroy must be safe no-ops without double-notify.
      sess2->addMonitor({
          .output = resolvedDp1Again->output,
          .generation = resolvedDp1Again->generation,
          .mappingId = "DP-1",
          .x = -1280,
          .y = 0,
          .width = 1280,
          .height = 720,
      });
      sess2->prepare(9U, "app.wl", 3U);
      sess2->destroy();
      require(closedCount == 1, "post-destroy operations must not double-notify onClosed");
    }

    loop.removeFd(srvWatch);
  }

  void testLoopDefer() {
    const size_t baselineFds = countOpenFds();
    bool teardownCleanupRan = false;
    bool nestedTeardownCleanupRan = false;

    {
      xdpu::Loop loop;
      const size_t loopFds = countOpenFds();
      require(loopFds == baselineFds + 2, "Loop should allocate only epollfd and one persistent eventfd");

      std::vector<int> order;
      loop.defer({}); // empty callback must be a safe no-op
      for (int i = 0; i < 16; ++i) {
        loop.defer([&order, i] { order.push_back(i); });
      }
      loop.defer([&] {
        order.push_back(100);
        loop.defer([&] {
          order.push_back(200);
          loop.defer([&] {
            order.push_back(300);
            loop.quit();
          });
        });
      });

      // Queuing many deferred callbacks must not allocate any extra file descriptors.
      require(countOpenFds() == loopFds, "Loop::defer must not allocate per-call file descriptors");

      loop.run();

      require(order.size() == 19, "all queued and nested deferred callbacks must run");
      for (int i = 0; i < 16; ++i) {
        require(order[static_cast<size_t>(i)] == i, "initial deferred batch must run in FIFO order");
      }
      require(order[16] == 100 && order[17] == 200 && order[18] == 300, "nested defer callbacks must run cleanly");
      require(countOpenFds() == loopFds, "FD count must remain constant after draining deferred callbacks");

      // Cross-thread defer wakes epoll_wait safely without allocating FDs.
      bool fromWorker = false;
      std::thread worker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        loop.defer([&] {
          fromWorker = true;
          loop.quit();
        });
      });
      loop.run();
      worker.join();
      require(fromWorker, "cross-thread Loop::defer must wake epoll_wait and execute callback");
      require(countOpenFds() == loopFds, "cross-thread Loop::defer must not allocate extra FDs");

      // Callbacks queued after loop stops must still drain cleanly on Loop::~Loop().
      loop.defer([&] {
        teardownCleanupRan = true;
        loop.defer([&] { nestedTeardownCleanupRan = true; });
      });
    }

    require(teardownCleanupRan && nestedTeardownCleanupRan, "Loop::~Loop must drain remaining deferred cleanups");
    require(countOpenFds() == baselineFds, "Loop::~Loop must close epollfd and eventfd without leaking FDs");
  }

  void testRestoreCredentialValidation() {
    PortalFixture fx;

    const std::vector<std::pair<std::string, std::string>> malformedCases{
        {"65byte_hex", std::string(65, 'a')},          {"63byte_hex", std::string(63, 'a')},
        {"64byte_nonhex", std::string(63, 'a') + 'g'}, {"empty", ""},
        {"4096byte_hex", std::string(4096, 'b')},
    };

    // Malformed v1 restore_data with persist_mode=0 degrades to cache miss (no setPersistence call) and Starts cleanly.
    for (const auto& [label, badCred] : malformedCases) {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/bad_v1_m0_" + label;
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.cred"), Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed for malformed restore_data case"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.cred"),
                Dict{
                    {"persist_mode", sdbus::Variant{uint32_t{0}}},
                    {"restore_data",
                     sdbus::Variant{RestoreTuple{"umbriel-remote-desktop", 1U, sdbus::Variant{badCred}}}}
                }
          )->status
              == 0,
          "malformed v1 restore_data must be accepted as cache miss in SelectDevices"
      );

      const size_t prevSessions = fx.bridge.sessions.size();
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.cred"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      require(!bs->persistenceSet, "malformed v1 restore_data with mode 0 must not call setPersistence");

      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "Start must succeed normally after malformed v1 restore_data cache miss");
      fx.closeSession(p);
      fx.pump();
    }

    // Malformed 65-byte and non-hex v1 restore_data with persist_mode=2 forward empty credential (prompting normally).
    for (const auto& [label, badCred] : std::vector<std::pair<std::string, std::string>>{
             {"65byte", std::string(65, 'f')}, {"nonhex", std::string(63, '0') + 'Z'}
         }) {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/bad_v1_m2_" + label;
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.cred2"), Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed for mode-2 cache-miss case"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.cred2"),
                Dict{
                    {"persist_mode", sdbus::Variant{uint32_t{2}}},
                    {"restore_data",
                     sdbus::Variant{RestoreTuple{"umbriel-remote-desktop", 1U, sdbus::Variant{badCred}}}}
                }
          )->status
              == 0,
          "malformed v1 restore_data with mode 2 must succeed as cache miss"
      );

      const size_t prevSessions = fx.bridge.sessions.size();
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.cred2"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      require(
          bs->persistenceSet && bs->persistMode == 2U && bs->restoreCredential.empty(),
          "malformed v1 restore_data with mode 2 must forward empty credential"
      );

      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onGrant(bs->lastCommitSerial, 2U, std::string(kRotatedCredential));
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "mode-2 Start must succeed normally after cache miss");
      fx.closeSession(p);
      fx.pump();
    }

    // Valid mixed-case 64-hex v1 restore_data is forwarded verbatim.
    {
      const std::string p = "/org/freedesktop/portal/desktop/session/1_1/good_v1_mixed";
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.good"), Dict{}
          )
                  ->status
              == 0,
          "CreateSession should succeed"
      );
      require(
          fx.call(
                *fx.proxy, kRemoteDesktop, "SelectDevices", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
                std::string("app.good"),
                Dict{
                    {"persist_mode", sdbus::Variant{uint32_t{2}}},
                    {"restore_data",
                     sdbus::Variant{
                         RestoreTuple{"umbriel-remote-desktop", 1U, sdbus::Variant{std::string(kMixedHexCredential)}}
                     }}
                }
          )->status
              == 0,
          "valid 64-hex v1 restore_data should succeed"
      );
      const size_t prevSessions = fx.bridge.sessions.size();
      auto startReply = fx.callAsync(
          *fx.proxy, kRemoteDesktop, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{p},
          std::string("app.good"), std::string{}, Dict{}
      );
      fx.until([&] {
        return fx.bridge.sessions.size() == prevSessions + 1 && fx.bridge.latestSession()->prepareCount == 1;
      });
      const auto bs = fx.bridge.latestSession();
      require(
          bs->persistenceSet && bs->persistMode == 2U && bs->restoreCredential == kMixedHexCredential,
          "valid 64-hex restore credential must be forwarded verbatim"
      );
      bs->events.onPrepared(bs->lastPrepareSerial, 0U, 3U);
      fx.until([&] { return bs->commitCount == 1; });
      bs->events.onStarted(bs->lastCommitSerial, 0U, 3U);
      fx.until([&] { return startReply->done; });
      require(startReply->status == 0, "Start with valid 64-hex restore_data should succeed");
      fx.closeSession(p);
      fx.pump();
    }
  }

} // namespace

int main(int argc, char** argv) {
  require(argc >= 2, "expected path to vendored org.freedesktop.impl.portal.RemoteDesktop.xml");
  testLoopDefer();
  testIntrospectionAndProperties(argv[1]);
  testAuthAndNotifyMethods();
  testCreateCollisionOwnershipAndSelectionValidation();
  testInputOnlyAndCombinedStartAndOrders();
  testRequestCloseAndFailureModes();
  testConnectToEisAndFdOwnership();
  testTransientScopesAndFrontendReplacement();
  testNotifyForwardingValidationAndHandoff();
  testRestoreCredentialValidation();
  testWaylandBridgeAndOutputGenerations();
  return EXIT_SUCCESS;
}

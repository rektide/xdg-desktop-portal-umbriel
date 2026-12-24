#include "dbus/session.h"

#include "loop/loop.h"
#include "pipewire/pipewire.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <pipewire/stream.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <spa/buffer/buffer.h>
#include <spa/buffer/meta.h>
#include <utility>

namespace xdpu {

  namespace {

    constexpr char kSessionInterface[] = "org.freedesktop.impl.portal.Session";
    constexpr uint64_t kNsecPerSec = 1000000000ULL;

    uint32_t sourceType(Session::SourceKind kind) { return kind == Session::SourceKind::Monitor ? 1U : 2U; }

    std::string_view kindName(Session::SourceKind kind) {
      switch (kind) {
      case Session::SourceKind::Monitor:
        return "monitor";
      case Session::SourceKind::Window:
        return "window";
      }
      return "window";
    }

  } // namespace

  std::string applicationInstance(std::string_view path) {
    constexpr std::string_view prefix = "/org/freedesktop/portal/desktop/session/";
    if (!path.starts_with(prefix)) {
      return {};
    }
    path.remove_prefix(prefix.size());
    const size_t separator = path.find('/');
    if (separator == std::string_view::npos || separator == 0 || separator > 255) {
      return {};
    }
    const std::string_view component = path.substr(0, separator);
    bool needDigit = true;
    bool hasSeparator = false;
    for (const char character : component) {
      if (character >= '0' && character <= '9') {
        needDigit = false;
      } else if (character == '_' && !needDigit) {
        hasSeparator = true;
        needDigit = true;
      } else {
        return {};
      }
    }
    if (needDigit || !hasSeparator) {
      return {};
    }
    std::string sender = ":" + std::string(component);
    std::ranges::replace(sender, '_', '.');
    return sender;
  }

  struct Session::Impl {
    struct StreamState : public std::enable_shared_from_this<StreamState> {
      Loop* loop = nullptr;
      WaylandContext* wayland = nullptr;
      std::unique_ptr<WaylandContext::CaptureSession> capture;
      std::unique_ptr<PipeWireStream> stream;
      CaptureConstraints constraints;
      Selection selection;
      ClosedHandler backendClosedHandler;
      uint32_t maxFps = 0;
      CaptureCursorMode cursorMode = CaptureCursorMode::Hidden;
      int fpsTimer = 0;
      bool stopped = false;
      DynamicMode dynamicMode = DynamicMode::Static;
      bool frameInFlight = false;
      bool constraintsDirty = false;
      bool waitingForConstraints = false;
      bool reconfiguring = false;
      CaptureConstraints reconfigureTarget;
      std::unique_ptr<WaylandContext::CaptureFrame> pendingFrame;
      pw_buffer* inFlightBuffer = nullptr;
      uint64_t sequence = 0;
      std::chrono::steady_clock::time_point lastFrame;

      ~StreamState() { stop(); }

      void cancelFrame() {
        pendingFrame.reset();
        frameInFlight = false;
        if (inFlightBuffer != nullptr && stream && stream->connected() && stream->ownsBuffer(inFlightBuffer)) {
          stream->discardBuffer(inFlightBuffer);
        }
        inFlightBuffer = nullptr;
      }

      StreamResult result() const {
        StreamResult value;
        value.nodeId = stream ? stream->nodeId() : 0;
        value.sourceType = sourceType(selection.kind);
        value.x = selection.x;
        value.y = selection.y;
        value.width = selection.width > 0 ? selection.width : static_cast<int32_t>(constraints.bufferWidth);
        value.height = selection.height > 0 ? selection.height : static_cast<int32_t>(constraints.bufferHeight);
        value.mappingId = selection.kind == SourceKind::Window ? selection.appId : selection.output;
        return value;
      }

      void stop() {
        if (stopped) {
          return;
        }
        stopped = true;
        if (fpsTimer != 0 && loop != nullptr) {
          const int timer = fpsTimer;
          fpsTimer = 0;
          loop->removeTimer(timer);
        }
        // Destroy the pending frame first because its proxy must be gone before
        // the capture session or stream buffers it references.
        cancelFrame();
        if (stream) {
          stream->onProcessRequest = nullptr;
          stream->onStateChanged = nullptr;
          stream->onAddBuffer = nullptr;
          stream->onRemoveBuffer = nullptr;
          stream->disconnect();
        }
        frameInFlight = false;
      }

      void captureStopped() {
        if (stopped) {
          return;
        }
        if (dynamicMode != DynamicMode::Static) {
          cancelFrame();
          waitingForConstraints = false;
          constraintsDirty = false;
          if (stream) {
            stream->setActive(false);
          }
          return;
        }
        stop();
        if (backendClosedHandler) {
          auto handler = std::move(backendClosedHandler);
          handler();
        }
      }

      void scheduleProcess(int delayMs) {
        if (fpsTimer != 0 || loop == nullptr) {
          return;
        }
        std::weak_ptr<StreamState> weak = shared_from_this();
        fpsTimer = loop->addTimer(delayMs, [weak] {
          if (auto self = weak.lock()) {
            self->fpsTimer = 0;
            self->processRequest();
          }
        });
      }

      void processRequest() {
        if (stopped || !stream || !stream->connected() || frameInFlight || waitingForConstraints || reconfiguring) {
          return;
        }
        if (constraintsDirty) {
          // No frame is in flight (guard above), so the pending constraints
          // can be applied immediately
          reconfigureStream();
          return;
        }

        if (maxFps > 0) {
          const auto now = std::chrono::steady_clock::now();
          const auto minInterval = std::chrono::microseconds(1000000 / std::max<uint32_t>(maxFps, 1));
          if (lastFrame.time_since_epoch().count() != 0 && now - lastFrame < minInterval) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(minInterval - (now - lastFrame));
            scheduleProcess(static_cast<int>(std::max<int64_t>(1, remaining.count())));
            return;
          }
        }

        requestFrame();
      }

      void constraintsChanged(const CaptureConstraints& newConstraints) {
        if (stopped) {
          return;
        }
        // Every done event settles a pending constraints-wait; dropping a
        // redundant one here would leave the stream waiting forever.
        waitingForConstraints = false;
        if (newConstraints == constraints) {
          scheduleProcess(1);
          return;
        }
        constraints = newConstraints;
        constraintsDirty = true;
        if (!frameInFlight && !reconfiguring) {
          reconfigureStream();
        }
      }

      void reconfigureStream() {
        if (stopped || !stream || frameInFlight || reconfiguring || !constraintsDirty) {
          return;
        }

        constraintsDirty = false;
        reconfiguring = true;
        reconfigureTarget = constraints;
        if (!stream->reconfigure(reconfigureTarget)) {
          std::println(stderr, "session: unable to reconfigure capture stream {}", stream->nodeId());
          stop();
          if (backendClosedHandler) {
            auto handler = std::move(backendClosedHandler);
            handler();
          }
        }
      }

      void bufferAdded(pw_buffer* buffer) {
        if (stopped || !reconfiguring || !stream) {
          return;
        }
        if (!stream->bufferMatches(buffer, reconfigureTarget)) {
          return;
        }
        reconfiguring = false;
        if (constraintsDirty) {
          reconfigureStream();
        } else {
          scheduleProcess(1);
        }
      }

      void bufferRemoved(pw_buffer* buffer) {
        if (inFlightBuffer == buffer) {
          cancelFrame();
          scheduleProcess(1);
        }
      }

      void requestFrame() {
        // Capture only while a consumer is streaming (state callback restarts on STREAMING)
        if (stopped || !stream || !stream->streaming() || !capture || wayland == nullptr || frameInFlight) {
          return;
        }

        pw_buffer* pwBuffer = stream->dequeueBuffer();
        if (pwBuffer == nullptr) {
          scheduleProcess(1);
          return;
        }

        CaptureBuffer* captureBuffer = stream->captureBuffer(pwBuffer);
        if (captureBuffer == nullptr
            || captureBuffer->wlBuffer == nullptr
            || !stream->bufferMatches(pwBuffer, constraints)) {
          stream->discardBuffer(pwBuffer);
          scheduleProcess(1);
          return;
        }

        frameInFlight = true;
        inFlightBuffer = pwBuffer;
        std::weak_ptr<StreamState> weak = shared_from_this();
        pendingFrame = wayland->captureFrame(
            *capture, captureBuffer->wlBuffer, /*damageBuffer=*/true,
            [weak, pwBuffer](CaptureBuffer& frame, uint64_t sec, uint32_t nsec) {
              if (auto self = weak.lock()) {
                self->frameReady(pwBuffer, frame.transform, sec, nsec);
              }
            },
            [weak, pwBuffer](CaptureFailureReason reason) {
              if (auto self = weak.lock()) {
                self->frameFailed(pwBuffer, reason);
              }
            }
        );
        // A synchronous failure has already run frameFailed, which cleared
        // frameInFlight and requeued the buffer; only a real frame is owned.
        if (!pendingFrame) {
          return;
        }
      }

      void frameReady(pw_buffer* pwBuffer, uint32_t transform, uint64_t sec, uint32_t nsec) {
        pendingFrame.reset(); // frame proxy already destroyed by the callback
        frameInFlight = false;
        inFlightBuffer = nullptr;
        // A stop can race with the Wayland ready event.  Never return a
        // buffer to a PipeWire stream after it has been disconnected.
        if (stopped || !stream || !stream->connected() || !stream->ownsBuffer(pwBuffer)) {
          return;
        }

        // Constraints can change while a frame is being copied. A frame from
        // the previous orientation must never escape through the new stream.
        if (constraintsDirty || transform != constraints.transform) {
          stream->discardBuffer(pwBuffer);
          if (!constraintsDirty) {
            constraints.transform = transform;
            constraintsDirty = true;
          }
          reconfigureStream();
          return;
        }
        if (!stream->prepareFrame(pwBuffer, transform)) {
          stream->discardBuffer(pwBuffer);
          scheduleProcess(1);
          return;
        }

        if (pwBuffer != nullptr && pwBuffer->buffer != nullptr) {
          auto* header = static_cast<spa_meta_header*>(
              spa_buffer_find_meta_data(pwBuffer->buffer, SPA_META_Header, sizeof(spa_meta_header))
          );
          if (header != nullptr) {
            header->flags = 0;
            header->offset = 0;
            header->pts = static_cast<int64_t>(sec * kNsecPerSec + nsec);
            header->dts_offset = 0;
            header->seq = ++sequence;
          }
          stream->setCursorMetadata(pwBuffer, capture->cursorMetadata());
        }

        lastFrame = std::chrono::steady_clock::now();
        stream->queueBuffer(pwBuffer);
        processRequest();
      }

      void frameFailed(pw_buffer* pwBuffer, CaptureFailureReason reason) {
        pendingFrame.reset(); // frame proxy already destroyed by the callback
        frameInFlight = false;
        inFlightBuffer = nullptr;
        if (!stopped && stream && stream->connected() && stream->ownsBuffer(pwBuffer)) {
          stream->discardBuffer(pwBuffer);
        }
        if (reason == CaptureFailureReason::Stopped) {
          captureStopped();
        } else if (reason == CaptureFailureReason::ConstraintsChanged) {
          if (constraintsDirty) {
            reconfigureStream();
          } else {
            waitingForConstraints = true;
          }
        } else {
          processRequest();
        }
      }

      void attachCaptureCallbacks() {
        if (!capture) {
          return;
        }
        std::weak_ptr<StreamState> weak = shared_from_this();
        capture->constraintsCb = [weak](const CaptureConstraints& newConstraints) {
          if (auto state = weak.lock()) {
            state->constraintsChanged(newConstraints);
          }
        };
        capture->stoppedCb = [weak] {
          if (auto state = weak.lock()) {
            state->captureStopped();
          }
        };
      }

      void setDynamicTarget(const std::optional<Selection>& target) {
        if (dynamicMode == DynamicMode::Static || stopped) {
          return;
        }
        cancelFrame();
        capture.reset();
        waitingForConstraints = false;
        constraintsDirty = false;
        reconfiguring = false;

        if (!target) {
          if (stream) {
            stream->setActive(false);
          }
          return;
        }

        std::weak_ptr<StreamState> weak = shared_from_this();
        ConstraintsCallback callback = [weak](const CaptureConstraints& newConstraints) {
          if (auto state = weak.lock()) {
            state->constraintsChanged(newConstraints);
          }
        };
        capture = target->kind == SourceKind::Monitor
            ? wayland->createOutputCapture(target->output, cursorMode, std::move(callback))
            : wayland->createToplevelCapture(target->identifier, cursorMode, std::move(callback));
        if (!capture) {
          if (stream) {
            stream->setActive(false);
          }
          return;
        }
        selection = *target;
        waitingForConstraints = true;
        attachCaptureCallbacks();
        if (stream) {
          stream->setActive(true);
        }
      }
    };

    const SessionOwnerKind ownerKind;
    const uint64_t ownerEpoch;
    std::weak_ptr<uint64_t> currentOwnerEpoch;
    std::unique_ptr<sdbus::IObject> object;
    std::string path;
    std::string appId;
    std::string appInstance;
    ClosedHandler closedHandler;
    std::shared_ptr<RemoteState> remoteState;
    std::vector<TeardownHook> closeHooks;
    bool isClosed = false;
    bool isClosing = false;
    bool hasSelectedSources = false;
    bool areSelectionsFrozen = false;
    uint32_t selectedSourceTypes = 1;
    bool allowMultiple = false;
    uint32_t selectedCursorMode = 1;
    uint32_t selectedPersistMode = 0;
    std::vector<Selection> restore;
    bool restoreIsDynamic = false;
    std::vector<Selection> currentSelections;
    std::vector<std::shared_ptr<StreamState>> streams;

    Impl(
        sdbus::IConnection& connection, const Frontend& frontend, SessionOwnerKind ownerKind, uint64_t ownerEpoch,
        std::weak_ptr<uint64_t> currentOwnerEpoch, std::string path, std::string appId, ClosedHandler closedHandler
    )
        : ownerKind(ownerKind), ownerEpoch(ownerEpoch), currentOwnerEpoch(std::move(currentOwnerEpoch)),
          path(std::move(path)), appId(std::move(appId)), appInstance(applicationInstance(this->path)),
          closedHandler(std::move(closedHandler)) {
      object = sdbus::createObject(connection, sdbus::ObjectPath{this->path});
      object
          ->addVTable(
              sdbus::registerMethod("Close").implementedAs([this, &frontend] {
                frontend.require("portal sessions");
                if (!isCurrentEpoch()) {
                  throw sdbus::Error{
                      sdbus::Error::Name{"org.freedesktop.portal.Error.NotAllowed"},
                      "Session belongs to a previous portal frontend instance"
                  };
                }
                close(false);
              }),
              sdbus::registerSignal("Closed").withParameters(),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{1}; })
          )
          .forInterface(kSessionInterface);
    }

    bool isCurrentEpoch() const {
      const auto current = currentOwnerEpoch.lock();
      return current && *current == ownerEpoch;
    }

    void close(bool backend) {
      if (isClosed) {
        return;
      }
      isClosed = true;
      isClosing = true;
      areSelectionsFrozen = true;

      if (auto state = remoteState) {
        state->onSessionClose(backend);
      }
      auto hooks = std::move(closeHooks);
      closeHooks.clear();
      for (auto& hook : hooks) {
        if (hook) {
          hook(backend);
        }
      }

      clearStreams();

      if (backend && object && isCurrentEpoch()) {
        try {
          object->emitSignal("Closed").onInterface(kSessionInterface).withArguments();
        } catch (const std::exception& error) {
          std::println(stderr, "session: failed to emit Closed for {}: {}", path, error.what());
        }
      }

      auto handler = std::move(closedHandler);
      isClosing = false;
      if (handler) {
        handler();
      }
    }

    void clearStreams() {
      for (auto& stream : streams) {
        if (stream) {
          stream->stop();
        }
      }
      streams.clear();
    }
  };

  Session::Session(
      sdbus::IConnection& connection, const Frontend& frontend, SessionOwnerKind ownerKind, uint64_t ownerEpoch,
      std::weak_ptr<uint64_t> currentOwnerEpoch, std::string path, std::string appId, ClosedHandler closedHandler
  )
      : m_impl(
            std::make_unique<Impl>(
                connection, frontend, ownerKind, ownerEpoch, std::move(currentOwnerEpoch), std::move(path),
                std::move(appId), std::move(closedHandler)
            )
        ) {}

  Session::~Session() = default;

  SessionOwnerKind Session::ownerKind() const { return m_impl->ownerKind; }

  uint64_t Session::ownerEpoch() const { return m_impl->ownerEpoch; }

  const std::string& Session::path() const { return m_impl->path; }

  const std::string& Session::appId() const { return m_impl->appId; }

  const std::string& Session::appInstance() const { return m_impl->appInstance; }

  bool Session::closed() const { return m_impl->isClosed; }

  void Session::setRemoteState(std::shared_ptr<RemoteState> state) { m_impl->remoteState = std::move(state); }

  std::shared_ptr<Session::RemoteState> Session::remoteState() const { return m_impl->remoteState; }

  void Session::addCloseHook(TeardownHook hook) {
    if (!hook) {
      return;
    }
    if (m_impl->isClosed) {
      hook(false);
      return;
    }
    m_impl->closeHooks.push_back(std::move(hook));
  }

  void Session::setSelectionOptions(
      uint32_t sourceTypes, bool multiple, uint32_t cursorMode, uint32_t persistMode,
      std::vector<Selection> restoreSelections, bool restoreDynamic
  ) {
    m_impl->hasSelectedSources = true;
    m_impl->selectedSourceTypes = (sourceTypes & 0x3U) == 0 ? 1U : (sourceTypes & 0x3U);
    m_impl->allowMultiple = multiple;
    m_impl->selectedCursorMode = cursorMode;
    m_impl->selectedPersistMode = std::min<uint32_t>(persistMode, 2);
    m_impl->restore = std::move(restoreSelections);
    m_impl->restoreIsDynamic = restoreDynamic;
  }

  bool Session::sourcesSelected() const { return m_impl->hasSelectedSources; }

  bool Session::selectionsFrozen() const { return m_impl->areSelectionsFrozen; }

  void Session::freezeSelections() { m_impl->areSelectionsFrozen = true; }

  uint32_t Session::sourceTypes() const { return m_impl->selectedSourceTypes; }

  bool Session::multiple() const { return m_impl->allowMultiple; }

  uint32_t Session::cursorMode() const { return m_impl->selectedCursorMode; }

  uint32_t Session::persistMode() const { return m_impl->selectedPersistMode; }

  const std::vector<Session::Selection>& Session::restoreSelections() const { return m_impl->restore; }

  bool Session::restoreDynamic() const { return m_impl->restoreIsDynamic; }

  void Session::setSelections(std::vector<Selection> selections) { m_impl->currentSelections = std::move(selections); }

  const std::vector<Session::Selection>& Session::selections() const { return m_impl->currentSelections; }

  bool Session::addStream(
      Loop& loop, WaylandContext& wayland, std::unique_ptr<WaylandContext::CaptureSession> capture,
      std::unique_ptr<PipeWireStream> stream, const CaptureConstraints& constraints, const Selection& selection,
      CaptureCursorMode cursorMode, uint32_t maxFps, DynamicMode dynamicMode, ClosedHandler backendClosedHandler
  ) {
    if (m_impl->isClosed || !capture || !stream || capture->stopped) {
      return false;
    }

    auto state = std::make_shared<Impl::StreamState>();
    state->loop = &loop;
    state->wayland = &wayland;
    state->capture = std::move(capture);
    state->stream = std::move(stream);
    state->constraints = constraints;
    state->selection = selection;
    state->cursorMode = cursorMode;
    state->maxFps = maxFps;
    state->dynamicMode = dynamicMode;
    state->backendClosedHandler = std::move(backendClosedHandler);

    std::weak_ptr<Impl::StreamState> weak = state;
    state->attachCaptureCallbacks();
    state->stream->onProcessRequest = [weak] {
      if (auto streamState = weak.lock()) {
        streamState->processRequest();
      }
    };
    state->stream->onAddBuffer = [weak](pw_buffer* buffer) {
      if (auto streamState = weak.lock()) {
        streamState->bufferAdded(buffer);
      }
    };
    state->stream->onRemoveBuffer = [weak](pw_buffer* buffer) {
      if (auto streamState = weak.lock()) {
        streamState->bufferRemoved(buffer);
      }
    };
    // createStream() may reach STREAMING before these callbacks are installed.
    // Start capture directly so the first buffer exists before graph scheduling.
    state->processRequest();

    m_impl->streams.push_back(std::move(state));
    return true;
  }

  void Session::superviseStreams(Loop& loop) {
    if (m_impl->isClosed) {
      return;
    }
    std::weak_ptr<Session> weakSession = weak_from_this();
    for (const auto& state : m_impl->streams) {
      if (!state || state->stopped || !state->stream) {
        continue;
      }
      std::weak_ptr<Impl::StreamState> weakStream = state;
      state->stream->onStateChanged = [&loop, weakSession, weakStream] {
        const auto streamState = weakStream.lock();
        if (!streamState || streamState->stopped || !streamState->stream) {
          return;
        }
        if (!streamState->stream->failed()) {
          return;
        }
        // Defer teardown out of the PipeWire state callback.
        loop.addTimer(0, [weakSession] {
          if (const auto live = weakSession.lock()) {
            if (!live->closed()) {
              live->closeByBackend();
            }
          }
        });
      };
    }
    if (streamsFailed()) {
      loop.addTimer(0, [weakSession] {
        if (const auto live = weakSession.lock()) {
          if (!live->closed()) {
            live->closeByBackend();
          }
        }
      });
    }
  }

  std::vector<Session::StreamResult> Session::streamResults() const {
    std::vector<StreamResult> results;
    results.reserve(m_impl->streams.size());
    for (const auto& stream : m_impl->streams) {
      if (stream) {
        results.push_back(stream->result());
      }
    }
    return results;
  }

  bool Session::streamsReady() const {
    if (m_impl->isClosed || m_impl->streams.empty()) {
      return false;
    }
    std::set<uint32_t> nodeIds;
    for (const auto& state : m_impl->streams) {
      if (!state || state->stopped || !state->stream || !state->stream->connected()) {
        return false;
      }
      const uint32_t id = state->stream->nodeId();
      if (id == 0 || !nodeIds.insert(id).second) {
        return false;
      }
    }
    return true;
  }

  bool Session::streamsFailed() const {
    return closed() || std::ranges::any_of(m_impl->streams, [](const auto& state) {
             return !state || state->stopped || !state->stream || state->stream->failed();
           });
  }

  void Session::setDynamicTarget(const std::optional<Selection>& target) {
    for (const auto& stream : m_impl->streams) {
      if (stream) {
        stream->setDynamicTarget(target);
      }
    }
  }

  void Session::setDynamicMode(DynamicMode mode) {
    for (const auto& stream : m_impl->streams) {
      if (stream && stream->dynamicMode != DynamicMode::Static) {
        stream->dynamicMode = mode;
      }
    }
  }

  void Session::setFollowTarget(DynamicMode mode, const std::optional<Selection>& target) {
    for (const auto& stream : m_impl->streams) {
      if (stream && stream->dynamicMode == mode) {
        stream->setDynamicTarget(target);
      }
    }
  }

  bool Session::hasDynamicStreams() const {
    return std::ranges::any_of(m_impl->streams, [](const auto& stream) {
      return stream && stream->dynamicMode != DynamicMode::Static;
    });
  }

  std::optional<Session::DynamicMode> Session::dynamicMode() const {
    const auto stream = std::ranges::find_if(m_impl->streams, [](const auto& candidate) {
      return candidate && candidate->dynamicMode != DynamicMode::Static;
    });
    return stream == m_impl->streams.end() ? std::nullopt : std::optional((*stream)->dynamicMode);
  }

  sdbus::Variant Session::restoreDataVariant(const std::string& token) const {
    std::vector<PortalResults> entries;
    entries.reserve(m_impl->currentSelections.size());
    const bool dynamic = hasDynamicStreams();
    for (const Selection& selection : m_impl->currentSelections) {
      PortalResults entry;
      entry.emplace("kind", sdbus::Variant{kindName(selection.kind)});
      entry.emplace("title", sdbus::Variant{selection.title});
      entry.emplace("token", sdbus::Variant{token});
      if (selection.kind == SourceKind::Monitor) {
        entry.emplace("output", sdbus::Variant{selection.output});
      } else {
        entry.emplace("identifier", sdbus::Variant{selection.identifier});
        entry.emplace("app_id", sdbus::Variant{selection.appId});
      }
      if (dynamic) {
        entry.emplace("dynamic", sdbus::Variant{true});
      }
      entries.push_back(std::move(entry));
    }

    return sdbus::Variant{sdbus::Struct<std::string, uint32_t, sdbus::Variant>{
        "umbriel", static_cast<uint32_t>(kRestoreDataVersion), sdbus::Variant{entries}
    }};
  }

  void Session::clearStreams() { m_impl->clearStreams(); }

  void Session::close() { m_impl->close(false); }

  void Session::closeByBackend() { m_impl->close(true); }

  void Session::setClosedHandler(ClosedHandler closedHandler) { m_impl->closedHandler = std::move(closedHandler); }

  bool Session::closing() const { return m_impl->isClosing; }

  void Session::releaseObject() { m_impl->object.reset(); }

  struct DesktopSessions::Impl {
    Loop& loop;
    sdbus::IConnection& connection;
    Frontend frontend;
    std::shared_ptr<uint64_t> ownerEpoch = std::make_shared<uint64_t>(1);
    std::map<std::string, std::shared_ptr<Session>> sessions;
    std::vector<int> deferredTimers;
    std::map<uint64_t, Observer> observers;
    uint64_t nextObserverId = 1;

    Impl(Loop& loop, sdbus::IConnection& connection)
        : loop(loop), connection(connection),
          frontend(connection, [this](const std::string& name, const std::string& owner, bool frontendChanged) {
            handleNameOwnerChanged(name, owner, frontendChanged);
          }) {}

    ~Impl() {
      for (const int timer : deferredTimers) {
        loop.removeTimer(timer);
      }
      deferredTimers.clear();
      observers.clear();
      std::vector<std::shared_ptr<Session>> remaining;
      remaining.reserve(sessions.size());
      for (auto& [path, session] : sessions) {
        (void)path;
        if (session) {
          remaining.push_back(std::move(session));
        }
      }
      sessions.clear();
      for (const auto& session : remaining) {
        session->close();
        session->releaseObject();
      }
    }

    std::vector<Observer> snapshotObservers() const {
      std::vector<Observer> list;
      list.reserve(observers.size());
      for (const auto& [id, observer] : observers) {
        (void)id;
        list.push_back(observer);
      }
      return list;
    }

    void defer(std::function<void()> callback) {
      const auto id = std::make_shared<int>(0);
      *id = loop.addTimer(0, [this, id, callback = std::move(callback)] {
        std::erase(deferredTimers, *id);
        callback();
      });
      if (*id != 0) {
        deferredTimers.push_back(*id);
      }
    }

    void handleNameOwnerChanged(const std::string& name, const std::string& owner, bool frontendChanged) {
      if (frontendChanged) {
        ++(*ownerEpoch);
        std::vector<std::shared_ptr<Session>> existing;
        existing.reserve(sessions.size());
        for (const auto& [path, session] : sessions) {
          (void)path;
          if (session && !session->closed()) {
            existing.push_back(session);
          }
        }
        // Frontend departed or changed owner: run teardown without signalling the departed owner.
        for (const auto& session : existing) {
          session->close();
        }
        const uint64_t epoch = *ownerEpoch;
        for (const auto& observer : snapshotObservers()) {
          if (observer.onFrontendChanged) {
            observer.onFrontendChanged(epoch);
          }
        }
        return;
      }

      if (owner.empty() && !name.empty()) {
        std::vector<std::shared_ptr<Session>> matching;
        for (const auto& [path, session] : sessions) {
          (void)path;
          if (session && !session->closed() && !session->appInstance().empty() && session->appInstance() == name) {
            matching.push_back(session);
          }
        }
        for (const auto& session : matching) {
          session->closeByBackend();
        }
        for (const auto& observer : snapshotObservers()) {
          if (observer.onBusNameVanished) {
            observer.onBusNameVanished(name);
          }
        }
      }
    }

    void onSessionClosed(const std::string& path, const std::weak_ptr<Session>& weakSession) {
      if (const auto session = weakSession.lock()) {
        for (const auto& observer : snapshotObservers()) {
          if (observer.onSessionClosing) {
            observer.onSessionClosing(session);
          }
        }
      }
      // Compare live weak_ptr identity before erasing so a closed session's deferred cleanup
      // can never erase a newer Session registered at the same path.
      defer([this, path, weakSession] {
        if (const auto target = weakSession.lock()) {
          if (const auto current = sessions.find(path); current != sessions.end() && current->second == target) {
            sessions.erase(current);
          }
        }
        for (const auto& observer : snapshotObservers()) {
          if (observer.onSessionErased) {
            observer.onSessionErased();
          }
        }
      });
    }

    std::shared_ptr<Session> create(SessionOwnerKind ownerKind, const std::string& path, const std::string& appId) {
      if (path.empty()) {
        return nullptr;
      }
      if (const auto existing = sessions.find(path); existing != sessions.end()) {
        if (!existing->second->closed() || existing->second->closing()) {
          return nullptr;
        }
        // The previous session at this path already finished closing and is only awaiting deferred erasure.
        // Release its D-Bus object so the replacement can register cleanly at path; the stale deferred timer
        // checks weak_ptr identity and will leave the replacement untouched.
        existing->second->releaseObject();
        sessions.erase(existing);
      }

      auto session = std::make_shared<Session>(connection, frontend, ownerKind, *ownerEpoch, ownerEpoch, path, appId);
      std::weak_ptr<Session> weakSession = session;
      session->setClosedHandler([this, path, weakSession] { onSessionClosed(path, weakSession); });
      sessions.emplace(path, session);
      return session;
    }

    std::shared_ptr<Session> findAnyOwner(const std::string& path, const std::string& appId) const {
      const auto found = sessions.find(path);
      if (found == sessions.end()) {
        return nullptr;
      }
      const auto& session = found->second;
      if (!session || session->closed() || session->ownerEpoch() != *ownerEpoch || session->appId() != appId) {
        return nullptr;
      }
      return session;
    }

    std::shared_ptr<Session> findByPath(const std::string& path, SessionOwnerKind ownerKind) const {
      const auto found = sessions.find(path);
      if (found == sessions.end()) {
        return nullptr;
      }
      const auto& session = found->second;
      if (!session || session->closed() || session->ownerEpoch() != *ownerEpoch || session->ownerKind() != ownerKind) {
        return nullptr;
      }
      return session;
    }

    std::shared_ptr<Session> find(const std::string& path, const std::string& appId, SessionOwnerKind ownerKind) const {
      auto session = findAnyOwner(path, appId);
      if (!session || session->ownerKind() != ownerKind) {
        return nullptr;
      }
      return session;
    }
  };

  DesktopSessions::DesktopSessions(Loop& loop, sdbus::IConnection& connection)
      : m_impl(std::make_unique<Impl>(loop, connection)) {}

  DesktopSessions::~DesktopSessions() = default;

  const Frontend& DesktopSessions::frontend() const { return m_impl->frontend; }

  uint64_t DesktopSessions::ownerEpoch() const { return *m_impl->ownerEpoch; }

  size_t DesktopSessions::size() const {
    return static_cast<size_t>(std::ranges::count_if(m_impl->sessions, [this](const auto& entry) {
      return entry.second && !entry.second->closed() && entry.second->ownerEpoch() == *m_impl->ownerEpoch;
    }));
  }

  size_t DesktopSessions::sizeForOwner(SessionOwnerKind ownerKind) const {
    return static_cast<size_t>(std::ranges::count_if(m_impl->sessions, [this, ownerKind](const auto& entry) {
      return entry.second
          && !entry.second->closed()
          && entry.second->ownerEpoch() == *m_impl->ownerEpoch
          && entry.second->ownerKind() == ownerKind;
    }));
  }

  std::shared_ptr<Session>
  DesktopSessions::create(SessionOwnerKind ownerKind, const std::string& path, const std::string& appId) {
    return m_impl->create(ownerKind, path, appId);
  }

  std::shared_ptr<Session>
  DesktopSessions::find(const std::string& path, const std::string& appId, SessionOwnerKind ownerKind) const {
    return m_impl->find(path, appId, ownerKind);
  }

  std::shared_ptr<Session> DesktopSessions::findByPath(const std::string& path, SessionOwnerKind ownerKind) const {
    return m_impl->findByPath(path, ownerKind);
  }

  std::shared_ptr<Session> DesktopSessions::findAnyOwner(const std::string& path, const std::string& appId) const {
    return m_impl->findAnyOwner(path, appId);
  }

  void DesktopSessions::forEach(
      SessionOwnerKind ownerKind, const std::function<void(const std::shared_ptr<Session>&)>& fn
  ) const {
    if (!fn) {
      return;
    }
    std::vector<std::shared_ptr<Session>> snapshot;
    for (const auto& [path, session] : m_impl->sessions) {
      (void)path;
      if (session
          && !session->closed()
          && session->ownerEpoch() == *m_impl->ownerEpoch
          && session->ownerKind() == ownerKind) {
        snapshot.push_back(session);
      }
    }
    for (const auto& session : snapshot) {
      fn(session);
    }
  }

  bool DesktopSessions::anyOf(SessionOwnerKind ownerKind, const std::function<bool(const Session&)>& predicate) const {
    if (!predicate) {
      return false;
    }
    return std::ranges::any_of(m_impl->sessions, [this, ownerKind, &predicate](const auto& entry) {
      const auto& session = entry.second;
      return session
          && !session->closed()
          && session->ownerEpoch() == *m_impl->ownerEpoch
          && session->ownerKind() == ownerKind
          && predicate(*session);
    });
  }

  uint64_t DesktopSessions::addObserver(Observer observer) {
    const uint64_t id = m_impl->nextObserverId++;
    m_impl->observers.emplace(id, std::move(observer));
    return id;
  }

  void DesktopSessions::removeObserver(uint64_t id) { m_impl->observers.erase(id); }

} // namespace xdpu

#include "dbus/remote_desktop.h"

#include "dbus/request.h"
#include "loop/loop.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace xdpu {

  namespace {

    constexpr char kInterface[] = "org.freedesktop.impl.portal.RemoteDesktop";
    constexpr uint32_t kPortalVersion = 2;
    constexpr uint32_t kDeviceKeyboard = 1;
    constexpr uint32_t kDevicePointer = 2;
    constexpr uint32_t kAvailableDeviceTypes = kDeviceKeyboard | kDevicePointer;
    constexpr uint32_t kKnownDeviceTypes = 7; // Keyboard (1) | Pointer (2) | Touchscreen (4)
    constexpr uint32_t kSourceMonitor = 1;
    constexpr uint32_t kAxisVertical = 0;
    constexpr uint32_t kAxisHorizontal = 1;
    constexpr double kMaxWlFixed = 8000000.0;
    constexpr char kRestoreVendor[] = "umbriel-remote-desktop";
    constexpr uint32_t kRestoreVersion = 1;
    constexpr size_t kRestoreCredentialLength = 64;
    constexpr size_t kSessionLimit = 64;
    constexpr size_t kMaxAppIdLength = 256;

    using RestoreTuple = sdbus::Struct<std::string, uint32_t, sdbus::Variant>;
    using FdResponse = sdbus::Result<sdbus::UnixFd>;

    bool isValidWlFixed(double value) { return std::isfinite(value) && std::fabs(value) <= kMaxWlFixed; }

    bool isValidRestoreCredential(std::string_view credential) {
      if (credential.size() != kRestoreCredentialLength) {
        return false;
      }
      return std::ranges::all_of(credential, [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
      });
    }

    template <typename T>
    bool strictOptionValue(const PortalResults& options, const std::string& key, std::optional<T>& out) {
      out.reset();
      const auto it = options.find(key);
      if (it == options.end()) {
        return true;
      }
      if (!it->second.containsValueOfType<T>()) {
        return false;
      }
      try {
        out = it->second.get<T>();
        return true;
      } catch (const std::exception&) {
        return false;
      }
    }

    sdbus::Error failedError(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.Failed"}, message};
    }

    sdbus::Error notAllowedError(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.NotAllowed"}, message};
    }

    sdbus::Error invalidArgumentError(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.InvalidArgument"}, message};
    }

    sdbus::Error notSupportedError(const char* message) {
      return sdbus::Error{sdbus::Error::Name{"org.freedesktop.portal.Error.NotSupported"}, message};
    }

    std::string parseRestoreCredential(const PortalResults& options) {
      const auto it = options.find("restore_data");
      if (it == options.end() || !it->second.containsValueOfType<RestoreTuple>()) {
        return {};
      }
      try {
        const auto tuple = it->second.get<RestoreTuple>();
        if (std::get<0>(tuple) != kRestoreVendor
            || std::get<1>(tuple) != kRestoreVersion
            || !std::get<2>(tuple).containsValueOfType<std::string>()) {
          return {};
        }
        auto credential = std::get<2>(tuple).get<std::string>();
        if (!isValidRestoreCredential(credential)) {
          return {};
        }
        return credential;
      } catch (const std::exception&) {
        // Malformed or foreign restore data is a cache miss, never an error or permission.
        return {};
      }
    }

  } // namespace

  struct RemoteDesktopPortal::Impl : public std::enable_shared_from_this<Impl> {
    enum class Phase : uint8_t {
      Configuring,
      Starting,
      Started,
      Connecting,
      EisIssued,
      Closing,
      Closed,
    };

    struct StagedGrant {
      uint32_t mode = 0;
      std::string credential;
    };

    struct RdSessionState;

    struct PendingConnect {
      Loop* loop = nullptr;
      FdResponse response;
      uint32_t serial = 0;
      int timer = 0;
      bool settled = false;

      PendingConnect(Loop& loop, FdResponse&& response, uint32_t serial)
          : loop(&loop), response(std::move(response)), serial(serial) {}

      ~PendingConnect() { clearTimer(); }

      void clearTimer() {
        if (timer != 0 && loop != nullptr) {
          const int doomed = std::exchange(timer, 0);
          loop->removeTimer(doomed);
        }
      }

      void succeed(const sdbus::UnixFd& fd) {
        if (settled) {
          return;
        }
        settled = true;
        clearTimer();
        response.returnResults(fd);
      }

      void fail(const sdbus::Error& error) {
        if (settled) {
          return;
        }
        settled = true;
        clearTimer();
        try {
          response.returnError(error);
        } catch (const sdbus::Error&) {
          // A departed frontend still needs its pending connect retired.
        }
      }
    };

    struct RemoteStart : public std::enable_shared_from_this<RemoteStart> {
      enum class Stage : uint8_t {
        Initial,
        Choosing,
        PreparingInput,
        PreparingVideo,
        Committing,
        Finished,
      };

      std::weak_ptr<Impl> portal;
      std::weak_ptr<Session> session;
      std::weak_ptr<RdSessionState> state;
      PortalResponse result;
      std::shared_ptr<Request> request;
      std::shared_ptr<CancellableOperation> activeChooser;
      std::shared_ptr<CancellableOperation> activeVideoSetup;
      std::vector<Session::Selection> chosenSelections;
      std::vector<RemoteDesktopMonitor> monitorSnapshot;
      uint32_t effectivePersistMode = 0;
      uint32_t pendingSerial = 0;
      uint32_t preparedMask = 0;
      std::optional<StagedGrant> stagedGrant;
      int commitTimer = 0;
      Stage stage = Stage::Initial;
      bool finished = false;

      RemoteStart(
          const std::shared_ptr<Impl>& portal, const std::shared_ptr<Session>& session,
          const std::shared_ptr<RdSessionState>& state, PortalResponse&& result, uint32_t effectivePersistMode
      )
          : portal(portal), session(session), state(state), result(std::move(result)),
            effectivePersistMode(effectivePersistMode) {}

      ~RemoteStart() { clearCommitTimer(); }

      void clearCommitTimer() {
        if (commitTimer == 0) {
          return;
        }
        const int doomed = std::exchange(commitTimer, 0);
        if (const auto owner = portal.lock()) {
          owner->loop.removeTimer(doomed);
        }
      }

      void start(const std::string& handle) {
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        if (!owner || !liveSession) {
          finishOnce(2, {}, false);
          return;
        }

        std::weak_ptr<RemoteStart> weak = shared_from_this();
        request = std::make_shared<Request>(owner->connection, owner->sessions.frontend(), handle, [weak] {
          if (const auto op = weak.lock()) {
            op->cancelFromRequest();
          }
        });

        if (liveSession->sourcesSelected()) {
          beginChoose();
        } else {
          beginPrepareInput();
        }
      }

      void cancelFromRequest() { finishOnce(1, {}, true); }

      void abortForSessionClose() { finishOnce(2, {}, false); }

      void beginChoose() {
        if (finished) {
          return;
        }
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        if (!owner || !liveSession || liveSession->closed()) {
          finishOnce(2, {}, true);
          return;
        }

        stage = Stage::Choosing;
        const ChooserPolicy policy{
            .sourceTypes = kSourceMonitor,
            .multiple = liveSession->multiple(),
            .allowRegion = false,
            .allowDynamic = false,
            .strictValidation = true,
        };
        auto self = shared_from_this();
        auto op =
            owner->chooseSources(policy, [self](const ChooserOutcome& outcome) { self->onChooserComplete(outcome); });
        if (!finished && stage == Stage::Choosing) {
          if (!op) {
            finishOnce(2, {}, true);
            return;
          }
          activeChooser = std::move(op);
        }
      }

      void onChooserComplete(const ChooserOutcome& outcome) {
        if (finished || stage != Stage::Choosing) {
          return;
        }
        activeChooser.reset();

        if (outcome.status == ChooserStatus::Cancelled) {
          finishOnce(1, {}, true);
          return;
        }
        if (outcome.status != ChooserStatus::Selected || outcome.selections.empty() || outcome.dynamic) {
          finishOnce(2, {}, true);
          return;
        }

        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        if (!owner || !liveSession || liveSession->closed() || !owner->isSessionCurrent(*liveSession)) {
          finishOnce(2, {}, true);
          return;
        }
        if (!liveSession->multiple() && outcome.selections.size() > 1) {
          finishOnce(2, {}, true);
          return;
        }

        // Step 2: Snapshot each chosen monitor against live Wayland output metadata.
        std::set<std::string> seenOutputs;
        chosenSelections.clear();
        chosenSelections.reserve(outcome.selections.size());
        monitorSnapshot.clear();
        monitorSnapshot.reserve(outcome.selections.size());

        for (auto selection : outcome.selections) {
          if (selection.kind != Session::SourceKind::Monitor
              || selection.region.has_value()
              || selection.output.empty()
              || !seenOutputs.insert(selection.output).second) {
            finishOnce(2, {}, true);
            return;
          }

          const auto resolved = owner->bridge.resolveOutput(selection.output);
          if (!resolved
              || !resolved->logicalSettled
              || resolved->output == nullptr
              || resolved->width <= 0
              || resolved->height <= 0
              || resolved->name != selection.output) {
            finishOnce(2, {}, true);
            return;
          }

          selection.x = resolved->x;
          selection.y = resolved->y;
          selection.width = resolved->width;
          selection.height = resolved->height;
          chosenSelections.push_back(std::move(selection));

          monitorSnapshot.push_back(
              RemoteDesktopMonitor{
                  .output = resolved->output,
                  .generation = resolved->generation,
                  .mappingId = resolved->name,
                  .x = resolved->x,
                  .y = resolved->y,
                  .width = static_cast<uint32_t>(resolved->width),
                  .height = static_cast<uint32_t>(resolved->height),
              }
          );
        }

        beginPrepareInput();
      }

      void beginPrepareInput() {
        if (finished) {
          return;
        }
        const auto keepAlive = shared_from_this();
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        const auto liveState = state.lock();
        if (!owner
            || !liveSession
            || !liveState
            || liveSession->closed()
            || !owner->isSessionCurrent(*liveSession)
            || !owner->bridge.available()) {
          finishOnce(2, {}, true);
          return;
        }

        auto bs = owner->bridge.createSession();
        if (!bs) {
          finishOnce(2, {}, true);
          return;
        }
        liveState->attachBridge(bs);

        pendingSerial = liveState->nextSerial();
        stage = Stage::PreparingInput;

        const auto bridgeStillActive = [&] {
          return !finished
              && liveState->bridgeSession == bs
              && !liveSession->closed()
              && owner->isSessionCurrent(*liveSession);
        };

        if (effectivePersistMode > 0 || !liveState->restoreCredential.empty()) {
          if (effectivePersistMode == 1 && !liveSession->appInstance().empty()) {
            owner->transientScopes.insert(liveSession->appInstance());
          }
          bs->setPersistence(effectivePersistMode, liveState->restoreCredential, liveSession->appInstance());
          if (!bridgeStillActive()) {
            finishOnce(2, {}, true);
            return;
          }
        }

        for (const auto& monitor : monitorSnapshot) {
          bs->addMonitor(monitor);
          if (!bridgeStillActive()) {
            finishOnce(2, {}, true);
            return;
          }
        }

        // No setup timeout during user review; the compositor drives preparation completion.
        bs->prepare(pendingSerial, liveSession->appId(), liveState->requestedDevices);
      }

      void onPrepared(uint32_t serial, uint32_t status, uint32_t devices) {
        if (finished) {
          return;
        }
        const auto liveState = state.lock();
        const auto liveSession = session.lock();
        if (stage != Stage::PreparingInput || serial != pendingSerial || !liveState || !liveSession) {
          finishOnce(2, {}, true);
          return;
        }

        if (status == 1) {
          finishOnce(1, {}, true);
          return;
        }
        if (status != 0
            || devices == 0
            || (devices & ~kAvailableDeviceTypes) != 0
            || (devices & ~liveState->requestedDevices) != 0) {
          finishOnce(2, {}, true);
          return;
        }

        preparedMask = devices;
        if (liveSession->sourcesSelected()) {
          beginPrepareVideo();
        } else {
          beginCommit();
        }
      }

      void beginPrepareVideo() {
        if (finished) {
          return;
        }
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        if (!owner || !liveSession || liveSession->closed() || !owner->isSessionCurrent(*liveSession)) {
          finishOnce(2, {}, true);
          return;
        }

        stage = Stage::PreparingVideo;
        auto self = shared_from_this();
        auto op = owner->prepareStreams(
            liveSession, chosenSelections, Session::DynamicMode::Static,
            [self](StreamPrepareStatus status) { self->onVideoPrepared(status); }
        );
        if (!finished && stage == Stage::PreparingVideo) {
          if (!op) {
            finishOnce(2, {}, true);
            return;
          }
          activeVideoSetup = std::move(op);
        }
      }

      void onVideoPrepared(StreamPrepareStatus status) {
        if (finished || stage != Stage::PreparingVideo) {
          return;
        }
        activeVideoSetup.reset();
        if (status != StreamPrepareStatus::Ready) {
          finishOnce(2, {}, true);
          return;
        }
        beginCommit();
      }

      bool
      revalidateBeforeCommit(const Impl& owner, const Session& liveSession, const RdSessionState& liveState) const {
        if (liveSession.closed()
            || !owner.isSessionCurrent(liveSession)
            || !owner.bridge.available()
            || !liveState.bridgeSession) {
          return false;
        }

        for (const auto& monitor : monitorSnapshot) {
          const auto resolved = owner.bridge.resolveOutput(monitor.mappingId);
          if (!resolved
              || !resolved->logicalSettled
              || resolved->output != monitor.output
              || resolved->generation != monitor.generation
              || resolved->name != monitor.mappingId
              || resolved->x != monitor.x
              || resolved->y != monitor.y
              || resolved->width != static_cast<int32_t>(monitor.width)
              || resolved->height != static_cast<int32_t>(monitor.height)) {
            return false;
          }
        }

        if (liveSession.sourcesSelected()) {
          if (owner.streamsFailed(liveSession) || !owner.streamsReady(liveSession)) {
            return false;
          }
          if (owner.encodeStreams(liveSession).size() != monitorSnapshot.size()) {
            return false;
          }
        }

        return true;
      }

      void beginCommit() {
        if (finished) {
          return;
        }
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        const auto liveState = state.lock();
        if (!owner || !liveSession || !liveState || !revalidateBeforeCommit(*owner, *liveSession, *liveState)) {
          finishOnce(2, {}, true);
          return;
        }

        pendingSerial = liveState->nextSerial();
        stagedGrant.reset();
        stage = Stage::Committing;

        std::weak_ptr<RemoteStart> weak = shared_from_this();
        commitTimer = owner->loop.addTimer(owner->bridgeTimeoutMs, [weak] {
          if (const auto op = weak.lock()) {
            op->commitTimer = 0;
            op->finishOnce(2, {}, true);
          }
        });
        if (commitTimer == 0) {
          finishOnce(2, {}, true);
          return;
        }

        liveState->bridgeSession->commit(pendingSerial);
      }

      void onGrant(uint32_t serial, uint32_t persistMode, std::string credential) {
        if (finished) {
          return;
        }
        const auto liveSession = session.lock();
        if (stage != Stage::Committing
            || serial != pendingSerial
            || stagedGrant.has_value()
            || !liveSession
            || persistMode == 0
            || persistMode > 2
            || persistMode > effectivePersistMode
            || (persistMode == 1 && liveSession->appInstance().empty())
            || !isValidRestoreCredential(credential)) {
          finishOnce(2, {}, true);
          return;
        }
        stagedGrant = StagedGrant{.mode = persistMode, .credential = std::move(credential)};
      }

      void onStarted(uint32_t serial, uint32_t status, uint32_t devices) {
        if (finished) {
          return;
        }
        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        const auto liveState = state.lock();
        if (stage != Stage::Committing || serial != pendingSerial || !owner || !liveSession || !liveState) {
          finishOnce(2, {}, true);
          return;
        }

        if (status == 1) {
          finishOnce(1, {}, true);
          return;
        }
        if (status != 0 || devices != preparedMask) {
          finishOnce(2, {}, true);
          return;
        }

        if (liveSession->closed() || !owner->isSessionCurrent(*liveSession)) {
          finishOnce(2, {}, true);
          return;
        }

        PortalResults results;
        results.emplace("devices", sdbus::Variant{devices});
        results.emplace("clipboard_enabled", sdbus::Variant{false});

        if (liveSession->sourcesSelected()) {
          if (owner->streamsFailed(*liveSession) || !owner->streamsReady(*liveSession)) {
            finishOnce(2, {}, true);
            return;
          }
          const auto encodedStreams = owner->encodeStreams(*liveSession);
          if (encodedStreams.size() != monitorSnapshot.size()) {
            finishOnce(2, {}, true);
            return;
          }
          results.emplace("streams", sdbus::Variant{encodedStreams});
        }

        if (stagedGrant) {
          if (stagedGrant->mode == 1) {
            owner->transientScopes.insert(liveSession->appInstance());
          }
          results.emplace("persist_mode", sdbus::Variant{stagedGrant->mode});
          results.emplace(
              "restore_data",
              sdbus::Variant{RestoreTuple{kRestoreVendor, kRestoreVersion, sdbus::Variant{stagedGrant->credential}}}
          );
        }

        liveState->approvedMask = devices;
        liveState->monitorSnapshot = monitorSnapshot;
        liveState->phase = Phase::Started;
        finishOnce(0, results, false);
      }

      void onFailed(uint32_t serial, uint32_t /*reason*/) {
        if (finished) {
          return;
        }
        (void)serial;
        finishOnce(2, {}, true);
      }

      void onClosed(uint32_t /*reason*/) {
        if (finished) {
          return;
        }
        finishOnce(2, {}, true);
      }

      void finishOnce(uint32_t response, const PortalResults& results, bool closeSessionAfter) {
        if (finished) {
          return;
        }
        const auto keepAlive = shared_from_this();
        finished = true;
        stage = Stage::Finished;
        clearCommitTimer();

        if (auto chooser = std::exchange(activeChooser, nullptr)) {
          chooser->cancel();
        }
        if (auto video = std::exchange(activeVideoSetup, nullptr)) {
          video->cancel();
        }

        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        const auto liveState = state.lock();

        if (liveState && liveState->activeStart.get() == this) {
          liveState->activeStart.reset();
        }

        if (response != 0) {
          if (liveState) {
            liveState->destroyBridge();
            liveState->phase = Phase::Closed;
          }
          if (liveSession) {
            liveSession->clearStreams();
          }
        }

        try {
          result.returnResults(response, results);
        } catch (const sdbus::Error&) {
          // A departed frontend still needs teardown completed.
        }

        if (request) {
          if (owner) {
            owner->defer([doomed = std::move(request)] mutable { doomed.reset(); });
          } else {
            request.reset();
          }
        }

        if (response != 0 && closeSessionAfter && liveSession && !liveSession->closed()) {
          liveSession->closeByBackend();
        }
      }
    };

    struct RdSessionState : public Session::RemoteState, public std::enable_shared_from_this<RdSessionState> {
      std::weak_ptr<Impl> portal;
      std::weak_ptr<Session> session;
      Phase phase = Phase::Configuring;
      bool devicesSelected = false;
      uint32_t requestedDevices = 0;
      uint32_t requestedPersistMode = 0;
      std::string restoreCredential;
      uint32_t approvedMask = 0;
      std::vector<RemoteDesktopMonitor> monitorSnapshot;
      std::shared_ptr<RemoteDesktopBridgeSession> bridgeSession;
      std::shared_ptr<RemoteStart> activeStart;
      std::shared_ptr<PendingConnect> pendingConnect;
      uint32_t serialCounter = 0;

      RdSessionState(const std::shared_ptr<Impl>& portal, const std::shared_ptr<Session>& session)
          : portal(portal), session(session) {}

      uint32_t nextSerial() {
        if (++serialCounter == 0) {
          ++serialCounter;
        }
        return serialCounter;
      }

      void destroyBridge() {
        if (auto bs = std::exchange(bridgeSession, nullptr)) {
          bs->setEvents({});
          bs->destroy();
        }
      }

      void closeSessionByBackend() {
        if (const auto liveSession = session.lock(); liveSession && !liveSession->closed()) {
          liveSession->closeByBackend();
        }
      }

      void attachBridge(std::shared_ptr<RemoteDesktopBridgeSession> bs) {
        destroyBridge();
        bridgeSession = std::move(bs);
        if (!bridgeSession) {
          return;
        }
        std::weak_ptr<RdSessionState> weak = shared_from_this();
        bridgeSession->setEvents(
            RemoteDesktopSessionEvents{
                .onPrepared =
                    [weak](uint32_t serial, uint32_t status, uint32_t devices) {
                      if (const auto self = weak.lock()) {
                        self->handlePrepared(serial, status, devices);
                      }
                    },
                .onGrant =
                    [weak](uint32_t serial, uint32_t persistMode, std::string credential) {
                      if (const auto self = weak.lock()) {
                        self->handleGrant(serial, persistMode, std::move(credential));
                      }
                    },
                .onStarted =
                    [weak](uint32_t serial, uint32_t status, uint32_t devices) {
                      if (const auto self = weak.lock()) {
                        self->handleStarted(serial, status, devices);
                      }
                    },
                .onEisFd =
                    [weak](uint32_t serial, const sdbus::UnixFd& fd) {
                      if (const auto self = weak.lock()) {
                        self->handleEisFd(serial, fd);
                      }
                    },
                .onFailed =
                    [weak](uint32_t serial, uint32_t reason) {
                      if (const auto self = weak.lock()) {
                        self->handleFailed(serial, reason);
                      }
                    },
                .onClosed =
                    [weak](uint32_t reason) {
                      if (const auto self = weak.lock()) {
                        self->handleClosed(reason);
                      }
                    },
            }
        );
      }

      void handlePrepared(uint32_t serial, uint32_t status, uint32_t devices) {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Starting && activeStart) {
          activeStart->onPrepared(serial, status, devices);
          return;
        }
        closeSessionByBackend();
      }

      void handleGrant(uint32_t serial, uint32_t persistMode, std::string credential) {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Starting && activeStart) {
          activeStart->onGrant(serial, persistMode, std::move(credential));
          return;
        }
        closeSessionByBackend();
      }

      void handleStarted(uint32_t serial, uint32_t status, uint32_t devices) {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Starting && activeStart) {
          activeStart->onStarted(serial, status, devices);
          return;
        }
        closeSessionByBackend();
      }

      void handleEisFd(uint32_t serial, const sdbus::UnixFd& fd) {
        const auto keepAlive = shared_from_this();
        // Late, duplicate, or stale FD outside Connecting is closed immediately by UnixFd RAII.
        if (phase != Phase::Connecting || !pendingConnect) {
          return;
        }

        const auto owner = portal.lock();
        const auto liveSession = session.lock();
        if (pendingConnect->serial != serial
            || fd.get() < 0
            || !owner
            || !liveSession
            || liveSession->closed()
            || !owner->isSessionCurrent(*liveSession)) {
          if (auto connect = std::exchange(pendingConnect, nullptr)) {
            connect->fail(failedError("Failed to establish remote desktop EIS connection"));
          }
          closeSessionByBackend();
          return;
        }

        auto connect = std::exchange(pendingConnect, nullptr);
        phase = Phase::EisIssued;
        try {
          connect->succeed(fd);
        } catch (const sdbus::Error&) {
          closeSessionByBackend();
        }
      }

      void handleFailed(uint32_t serial, uint32_t reason) {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Starting && activeStart) {
          activeStart->onFailed(serial, reason);
          return;
        }
        if (phase == Phase::Connecting && pendingConnect) {
          if (pendingConnect->serial == serial) {
            auto connect = std::exchange(pendingConnect, nullptr);
            connect->fail(failedError("Compositor rejected remote desktop EIS connection"));
          } else {
            auto connect = std::exchange(pendingConnect, nullptr);
            connect->fail(failedError("Remote desktop bridge failure"));
          }
          closeSessionByBackend();
          return;
        }
        closeSessionByBackend();
      }

      void handleClosed(uint32_t reason) {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Starting && activeStart) {
          activeStart->onClosed(reason);
          return;
        }
        if (phase == Phase::Connecting && pendingConnect) {
          auto connect = std::exchange(pendingConnect, nullptr);
          connect->fail(failedError("Remote desktop session closed by compositor"));
        }
        closeSessionByBackend();
      }

      void onSessionClose(bool /*backendInitiated*/) override {
        const auto keepAlive = shared_from_this();
        if (phase == Phase::Closed || phase == Phase::Closing) {
          return;
        }
        phase = Phase::Closing;

        if (auto start = std::exchange(activeStart, nullptr)) {
          start->abortForSessionClose();
        }
        if (auto connect = std::exchange(pendingConnect, nullptr)) {
          connect->fail(failedError("Remote desktop session closed"));
        }
        destroyBridge();
        phase = Phase::Closed;
      }
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    DesktopSessions& sessions;
    ScreenCastPortal& screencast;
    RemoteDesktopBridge& bridge;
    RemoteDesktopHooks hooks;
    int bridgeTimeoutMs = 5000;
    uint64_t observerId = 0;
    uint64_t nextDeferredId = 1;
    std::map<uint64_t, std::function<void()>> deferredCallbacks;
    std::set<std::string> transientScopes;

    Impl(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions,
        ScreenCastPortal& screencast, RemoteDesktopBridge& bridge, RemoteDesktopHooks hooks
    )
        : loop(loop), connection(connection), object(object), sessions(sessions), screencast(screencast),
          bridge(bridge), hooks(std::move(hooks)),
          bridgeTimeoutMs(this->hooks.bridgeTimeoutMs > 0 ? this->hooks.bridgeTimeoutMs : 5000) {}

    void initialize() {
      std::weak_ptr<Impl> weak = shared_from_this();
      observerId = sessions.addObserver({
          .onSessionClosing = {},
          .onSessionErased = {},
          .onFrontendChanged =
              [weak](uint64_t) {
                if (const auto self = weak.lock()) {
                  self->expireAllTransientScopes();
                }
              },
          .onBusNameVanished =
              [weak](const std::string& name) {
                if (const auto self = weak.lock()) {
                  self->onBusNameVanished(name);
                }
              },
      });

      registerVTable();
    }

    void shutdown() {
      if (observerId != 0) {
        sessions.removeObserver(observerId);
        observerId = 0;
      }
      sessions.forEach(SessionOwnerKind::RemoteDesktop, [](const std::shared_ptr<Session>& session) {
        session->close();
      });
      expireAllTransientScopes();
      deferredCallbacks.clear();
    }

    bool isSessionCurrent(const Session& session) const { return session.ownerEpoch() == sessions.ownerEpoch(); }

    void defer(std::function<void()> callback) {
      if (!callback) {
        return;
      }
      const uint64_t id = nextDeferredId++;
      deferredCallbacks.emplace(id, std::move(callback));
      std::weak_ptr<Impl> weak = shared_from_this();
      loop.defer([weak, id] {
        const auto self = weak.lock();
        if (!self) {
          return;
        }
        const auto it = self->deferredCallbacks.find(id);
        if (it == self->deferredCallbacks.end()) {
          return;
        }
        auto cb = std::move(it->second);
        self->deferredCallbacks.erase(it);
        if (cb) {
          cb();
        }
      });
    }

    std::shared_ptr<CancellableOperation>
    chooseSources(const ChooserPolicy& policy, ScreenCastPortal::ChooserCallback callback) {
      if (hooks.chooseSources) {
        return hooks.chooseSources(policy, std::move(callback));
      }
      return screencast.chooseSources(policy, std::move(callback));
    }

    std::shared_ptr<CancellableOperation> prepareStreams(
        const std::shared_ptr<Session>& session, std::vector<Session::Selection> selections, Session::DynamicMode mode,
        ScreenCastPortal::StreamPrepareCallback callback
    ) {
      if (hooks.prepareStreams) {
        return hooks.prepareStreams(session, std::move(selections), mode, std::move(callback));
      }
      return screencast.prepareStreams(session, std::move(selections), mode, std::move(callback));
    }

    bool streamsReady(const Session& session) const {
      if (hooks.streamsReady) {
        return hooks.streamsReady(session);
      }
      return session.streamsReady();
    }

    bool streamsFailed(const Session& session) const {
      if (hooks.streamsFailed) {
        return hooks.streamsFailed(session);
      }
      return session.streamsFailed();
    }

    std::vector<Session::StreamResult> streamResults(const Session& session) const {
      if (hooks.streamResults) {
        return hooks.streamResults(session);
      }
      return session.streamResults();
    }

    std::vector<ScreenCastPortal::EncodedStream> encodeStreams(const Session& session) const {
      if (hooks.encodeStreams) {
        return hooks.encodeStreams(session);
      }
      return ScreenCastPortal::encodeStreams(session);
    }

    static std::shared_ptr<RdSessionState> sessionState(const Session& session) {
      return std::dynamic_pointer_cast<RdSessionState>(session.remoteState());
    }

    void onBusNameVanished(const std::string& name) {
      if (name.empty()) {
        return;
      }
      if (transientScopes.erase(name) != 0 && bridge.available()) {
        bridge.expireScope(name);
      }
    }

    void expireAllTransientScopes() {
      auto scopes = std::exchange(transientScopes, {});
      if (!bridge.available()) {
        return;
      }
      for (const auto& scope : scopes) {
        bridge.expireScope(scope);
      }
    }

    void createSession(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId
    ) {
      auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
      if (!bridge.available()
          || sessions.sizeForOwner(SessionOwnerKind::RemoteDesktop) >= kSessionLimit
          || appId.size() > kMaxAppIdLength) {
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      auto session = sessions.create(SessionOwnerKind::RemoteDesktop, sessionPath, appId);
      if (!session) {
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      auto state = std::make_shared<RdSessionState>(shared_from_this(), session);
      session->setRemoteState(std::move(state));

      PortalResults results;
      results.emplace("session", sdbus::Variant{sessionPath});
      result.returnResults(uint32_t{0}, results);
      defer([request = std::move(request)] mutable { request.reset(); });
    }

    void selectDevices(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId,
        const PortalResults& options
    ) {
      auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
      const auto replyAndDefer = [&](uint32_t status) {
        result.returnResults(status, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
      };

      if (!bridge.available()) {
        replyAndDefer(2);
        return;
      }

      const auto session = sessions.find(sessionPath, appId, SessionOwnerKind::RemoteDesktop);
      if (!session) {
        replyAndDefer(2);
        return;
      }

      const auto state = sessionState(*session);
      if (!state || state->phase != Phase::Configuring || state->devicesSelected || session->selectionsFrozen()) {
        replyAndDefer(2);
        return;
      }

      // Validate recognized option types before applying defaults.
      std::optional<uint32_t> rawTypes;
      std::optional<uint32_t> persistModeOpt;
      if (!strictOptionValue(options, "types", rawTypes)
          || !strictOptionValue(options, "persist_mode", persistModeOpt)) {
        replyAndDefer(2);
        return;
      }

      const uint32_t requestedTypes = rawTypes.value_or(kAvailableDeviceTypes);
      if ((requestedTypes & ~kKnownDeviceTypes) != 0) {
        replyAndDefer(2);
        return;
      }
      const uint32_t effectiveTypes = requestedTypes & kAvailableDeviceTypes;
      if (effectiveTypes == 0) {
        replyAndDefer(2);
        return;
      }

      const uint32_t persistMode = persistModeOpt.value_or(0);
      if (persistMode > 2) {
        replyAndDefer(2);
        return;
      }

      state->devicesSelected = true;
      state->requestedDevices = effectiveTypes;
      state->requestedPersistMode = persistMode;
      state->restoreCredential = parseRestoreCredential(options);
      replyAndDefer(0);
    }

    void start(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId,
        const PortalResults& options
    ) {
      const auto failImmediate = [&] {
        auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
      };

      if (!bridge.available()) {
        failImmediate();
        return;
      }

      const auto session = sessions.find(sessionPath, appId, SessionOwnerKind::RemoteDesktop);
      if (!session) {
        failImmediate();
        return;
      }

      const auto state = sessionState(*session);
      if (!state || state->phase != Phase::Configuring || !state->devicesSelected || state->activeStart) {
        failImmediate();
        return;
      }

      std::optional<uint32_t> startPersistMode;
      if (!strictOptionValue(options, "persist_mode", startPersistMode)
          || (startPersistMode && *startPersistMode > 2)) {
        failImmediate();
        return;
      }

      uint32_t effectivePersistMode = state->requestedPersistMode;
      if (startPersistMode) {
        effectivePersistMode = std::min(effectivePersistMode, *startPersistMode);
      }
      if (effectivePersistMode == 1 && session->appInstance().empty()) {
        effectivePersistMode = 0;
      }

      // Transition synchronously to Starting and freeze selections before any async callback can run.
      state->phase = Phase::Starting;
      session->freezeSelections();

      auto op =
          std::make_shared<RemoteStart>(shared_from_this(), session, state, std::move(result), effectivePersistMode);
      state->activeStart = op;
      op->start(handle);
    }

    void connectToEis(FdResponse&& response, const std::string& sessionPath, const std::string& appId) {
      const auto session = sessions.find(sessionPath, appId, SessionOwnerKind::RemoteDesktop);
      if (!session) {
        response.returnError(failedError("Invalid remote desktop session"));
        return;
      }

      const auto state = sessionState(*session);
      if (!state || state->phase != Phase::Started || state->pendingConnect) {
        response.returnError(failedError("Remote desktop session is not ready for EIS connection"));
        return;
      }

      if (!bridge.available() || !state->bridgeSession) {
        response.returnError(failedError("Remote desktop compositor bridge is unavailable"));
        session->closeByBackend();
        return;
      }

      // Transition immediately to Connecting: rejects duplicate calls and freezes Notify*.
      state->phase = Phase::Connecting;
      const uint32_t serial = state->nextSerial();
      auto pending = std::make_shared<PendingConnect>(loop, std::move(response), serial);

      std::weak_ptr<RdSessionState> weakState = state;
      std::weak_ptr<PendingConnect> weakConnect = pending;
      pending->timer = loop.addTimer(bridgeTimeoutMs, [weakState, weakConnect] {
        const auto liveState = weakState.lock();
        const auto liveConnect = weakConnect.lock();
        if (!liveState || !liveConnect || liveState->pendingConnect != liveConnect) {
          return;
        }
        liveConnect->timer = 0;
        liveState->pendingConnect.reset();
        liveConnect->fail(failedError("Timed out waiting for remote desktop EIS descriptor"));
        liveState->closeSessionByBackend();
      });
      if (pending->timer == 0) {
        state->phase = Phase::Closed;
        pending->fail(failedError("Unable to arm remote desktop EIS timeout"));
        session->closeByBackend();
        return;
      }

      state->pendingConnect = std::move(pending);
      state->bridgeSession->connectEis(serial);
    }

    struct NotifyTarget {
      std::shared_ptr<Session> session;
      std::shared_ptr<RdSessionState> state;
    };

    NotifyTarget requireNotifyTarget(const std::string& sessionPath, uint32_t requiredDevice) const {
      if (!bridge.available()) {
        throw failedError("Remote desktop compositor bridge is unavailable");
      }
      const auto session = sessions.findByPath(sessionPath, SessionOwnerKind::RemoteDesktop);
      if (!session) {
        throw failedError("Invalid remote desktop session");
      }
      const auto state = sessionState(*session);
      if (!state || state->phase != Phase::Started || !state->bridgeSession) {
        throw failedError("Remote desktop session is not accepting legacy notifications");
      }
      if ((state->approvedMask & requiredDevice) == 0) {
        throw notAllowedError("Requested device type was not granted for this remote desktop session");
      }
      return NotifyTarget{.session = session, .state = state};
    }

    void notifyPointerMotion(const std::string& sessionPath, double dx, double dy) const {
      const auto target = requireNotifyTarget(sessionPath, kDevicePointer);
      if (!isValidWlFixed(dx) || !isValidWlFixed(dy)) {
        throw invalidArgumentError("Invalid pointer motion delta");
      }
      target.state->bridgeSession->notifyMotion(dx, dy);
    }

    void notifyPointerMotionAbsolute(const std::string& sessionPath, uint32_t stream, double x, double y) const {
      const auto target = requireNotifyTarget(sessionPath, kDevicePointer);
      if (target.state->monitorSnapshot.empty() || !target.session->sourcesSelected()) {
        throw failedError("Absolute pointer motion requires an active video stream");
      }
      if (stream == 0) {
        throw invalidArgumentError("Invalid remote desktop stream node ID");
      }
      if (streamsFailed(*target.session)) {
        throw failedError("Remote desktop video stream is not active");
      }
      const auto activeStreams = streamResults(*target.session);
      if (activeStreams.size() != target.state->monitorSnapshot.size()) {
        throw failedError("Remote desktop streams do not match monitor snapshot");
      }

      std::optional<uint32_t> monitorIndex;
      for (size_t i = 0; i < activeStreams.size(); ++i) {
        if (activeStreams[i].nodeId == stream) {
          if (activeStreams[i].mappingId != target.state->monitorSnapshot[i].mappingId) {
            throw failedError("Remote desktop stream does not match monitor snapshot");
          }
          monitorIndex = static_cast<uint32_t>(i);
          break;
        }
      }
      if (!monitorIndex) {
        throw invalidArgumentError("Unknown remote desktop stream node ID");
      }

      const auto& monitor = target.state->monitorSnapshot[*monitorIndex];
      if (!isValidWlFixed(x)
          || !isValidWlFixed(y)
          || monitor.width == 0
          || monitor.height == 0
          || x < 0.0
          || y < 0.0
          || x >= static_cast<double>(monitor.width)
          || y >= static_cast<double>(monitor.height)) {
        throw invalidArgumentError("Absolute pointer coordinates out of monitor bounds");
      }

      target.state->bridgeSession->notifyMotionAbsolute(*monitorIndex, x, y);
    }

    void notifyPointerButton(const std::string& sessionPath, int32_t button, uint32_t state) const {
      const auto target = requireNotifyTarget(sessionPath, kDevicePointer);
      if (button < 0 || state > 1) {
        throw invalidArgumentError("Invalid pointer button or state");
      }
      target.state->bridgeSession->notifyButton(static_cast<uint32_t>(button), state);
    }

    void notifyPointerAxis(const std::string& sessionPath, const PortalResults& options, double dx, double dy) const {
      const auto target = requireNotifyTarget(sessionPath, kDevicePointer);
      if (!isValidWlFixed(dx) || !isValidWlFixed(dy)) {
        throw invalidArgumentError("Invalid pointer axis delta");
      }
      std::optional<bool> finishOpt;
      if (!strictOptionValue(options, "finish", finishOpt)) {
        throw invalidArgumentError("Invalid finish option type");
      }
      target.state->bridgeSession->notifyAxis(dx, dy, finishOpt.value_or(false));
    }

    void notifyPointerAxisDiscrete(const std::string& sessionPath, uint32_t axis, int32_t steps) const {
      const auto target = requireNotifyTarget(sessionPath, kDevicePointer);
      if ((axis != kAxisVertical && axis != kAxisHorizontal) || steps == std::numeric_limits<int32_t>::min()) {
        throw invalidArgumentError("Invalid discrete pointer axis or steps");
      }
      target.state->bridgeSession->notifyAxisDiscrete(axis, steps);
    }

    void notifyKeyboardKeycode(const std::string& sessionPath, int32_t keycode, uint32_t state) const {
      const auto target = requireNotifyTarget(sessionPath, kDeviceKeyboard);
      if (keycode < 0 || state > 1) {
        throw invalidArgumentError("Invalid keyboard keycode or state");
      }
      target.state->bridgeSession->notifyKeycode(static_cast<uint32_t>(keycode), state);
    }

    void notifyKeyboardKeysym(const std::string& sessionPath, int32_t keysym, uint32_t state) const {
      const auto target = requireNotifyTarget(sessionPath, kDeviceKeyboard);
      if (keysym <= 0 || state > 1) {
        throw invalidArgumentError("Invalid keyboard keysym or state");
      }
      target.state->bridgeSession->notifyKeysym(static_cast<uint32_t>(keysym), state);
    }

    void registerVTable() {
      object
          .addVTable(
              sdbus::registerMethod("CreateSession")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    createSession(std::move(result), std::string(handle), std::string(sessionHandle), appId);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("SelectDevices")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    sessions.frontend().require("remote desktop");
                    selectDevices(std::move(result), std::string(handle), std::string(sessionHandle), appId, options);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("Start")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const std::string& parentWindow, const PortalResults& options
                                 ) {
                    (void)parentWindow;
                    sessions.frontend().require("remote desktop");
                    start(std::move(result), std::string(handle), std::string(sessionHandle), appId, options);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "parent_window", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("NotifyPointerMotion")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options, double dx,
                                     double dy
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyPointerMotion(std::string(sessionHandle), dx, dy);
                  })
                  .withInputParamNames("session_handle", "options", "dx", "dy"),
              sdbus::registerMethod("NotifyPointerMotionAbsolute")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     uint32_t stream, double x, double y
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyPointerMotionAbsolute(std::string(sessionHandle), stream, x, y);
                  })
                  .withInputParamNames("session_handle", "options", "stream", "x", "y"),
              sdbus::registerMethod("NotifyPointerButton")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     int32_t button, uint32_t state
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyPointerButton(std::string(sessionHandle), button, state);
                  })
                  .withInputParamNames("session_handle", "options", "button", "state"),
              sdbus::registerMethod("NotifyPointerAxis")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options, double dx,
                                     double dy
                                 ) {
                    sessions.frontend().require("remote desktop");
                    notifyPointerAxis(std::string(sessionHandle), options, dx, dy);
                  })
                  .withInputParamNames("session_handle", "options", "dx", "dy"),
              sdbus::registerMethod("NotifyPointerAxisDiscrete")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     uint32_t axis, int32_t steps
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyPointerAxisDiscrete(std::string(sessionHandle), axis, steps);
                  })
                  .withInputParamNames("session_handle", "options", "axis", "steps"),
              sdbus::registerMethod("NotifyKeyboardKeycode")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     int32_t keycode, uint32_t state
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyKeyboardKeycode(std::string(sessionHandle), keycode, state);
                  })
                  .withInputParamNames("session_handle", "options", "keycode", "state"),
              sdbus::registerMethod("NotifyKeyboardKeysym")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     int32_t keysym, uint32_t state
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    notifyKeyboardKeysym(std::string(sessionHandle), keysym, state);
                  })
                  .withInputParamNames("session_handle", "options", "keysym", "state"),
              sdbus::registerMethod("NotifyTouchDown")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     uint32_t stream, uint32_t slot, double x, double y
                                 ) {
                    (void)sessionHandle;
                    (void)options;
                    (void)stream;
                    (void)slot;
                    (void)x;
                    (void)y;
                    sessions.frontend().require("remote desktop");
                    throw notSupportedError("Touch input is not supported");
                  })
                  .withInputParamNames("session_handle", "options", "stream", "slot", "x", "y"),
              sdbus::registerMethod("NotifyTouchMotion")
                  .implementedAs([this](
                                     const sdbus::ObjectPath& sessionHandle, const PortalResults& options,
                                     uint32_t stream, uint32_t slot, double x, double y
                                 ) {
                    (void)sessionHandle;
                    (void)options;
                    (void)stream;
                    (void)slot;
                    (void)x;
                    (void)y;
                    sessions.frontend().require("remote desktop");
                    throw notSupportedError("Touch input is not supported");
                  })
                  .withInputParamNames("session_handle", "options", "stream", "slot", "x", "y"),
              sdbus::registerMethod("NotifyTouchUp")
                  .implementedAs(
                      [this](const sdbus::ObjectPath& sessionHandle, const PortalResults& options, uint32_t slot) {
                        (void)sessionHandle;
                        (void)options;
                        (void)slot;
                        sessions.frontend().require("remote desktop");
                        throw notSupportedError("Touch input is not supported");
                      }
                  )
                  .withInputParamNames("session_handle", "options", "slot"),
              sdbus::registerMethod("ConnectToEIS")
                  .implementedAs([this](
                                     FdResponse&& response, const sdbus::ObjectPath& sessionHandle,
                                     const std::string& appId, const PortalResults& options
                                 ) {
                    (void)options;
                    sessions.frontend().require("remote desktop");
                    connectToEis(std::move(response), std::string(sessionHandle), appId);
                  })
                  .withInputParamNames("session_handle", "app_id", "options")
                  .withOutputParamNames("fd"),
              sdbus::registerProperty("AvailableDeviceTypes").withGetter([this] {
                return bridge.available() ? kAvailableDeviceTypes : uint32_t{0};
              }),
              sdbus::registerProperty("version").withGetter([] { return kPortalVersion; })
          )
          .forInterface(kInterface);
    }
  };

  RemoteDesktopPortal::RemoteDesktopPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions,
      ScreenCastPortal& screencast, RemoteDesktopBridge& bridge, RemoteDesktopHooks hooks
  )
      : m_impl(std::make_shared<Impl>(loop, connection, object, sessions, screencast, bridge, std::move(hooks))) {
    m_impl->initialize();
  }

  RemoteDesktopPortal::~RemoteDesktopPortal() { m_impl->shutdown(); }

} // namespace xdpu

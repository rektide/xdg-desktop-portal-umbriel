#include "config/config.h"
#include "dbus/request.h"
#include "dbus/screencast.h"
#include "dbus/session.h"
#include "loop/loop.h"
#include "pipewire/pipewire.h"
#include "umbriel/ipc.h"
#include "wayland/wayland.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <source_location>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
  using Dict = xdpu::PortalResults;
  using RestoreTuple = sdbus::Struct<std::string, uint32_t, sdbus::Variant>;

  constexpr auto kBackend = "org.freedesktop.impl.portal.desktop.umbriel";
  constexpr auto kFrontend = "org.freedesktop.portal.Desktop";
  constexpr auto kDesktop = "/org/freedesktop/portal/desktop";
  constexpr auto kScreenCast = "org.freedesktop.impl.portal.ScreenCast";
  constexpr auto kSession = "org.freedesktop.impl.portal.Session";

  void require(bool condition, const char* message, const std::source_location& loc = std::source_location::current()) {
    if (!condition) {
      std::println(stderr, "FAIL ({}:{}): {}", loc.file_name(), loc.line(), message);
      std::exit(EXIT_FAILURE);
    }
  }

  void testApplicationInstance() {
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/1_42/token") == ":1.42",
        "standard session path should parse unique name"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/1_42/a/b") == ":1.42",
        "nested token path should parse unique name"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/1_0/tok") == ":1.0",
        "zero suffix should parse"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/transform_test/s1").empty(),
        "non-numeric sender component must return empty"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/1_/s1").empty(),
        "trailing underscore must return empty"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/_1/s1").empty(),
        "leading underscore must return empty"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/123/s1").empty(),
        "missing underscore separator must return empty"
    );
    require(
        xdpu::applicationInstance("/org/freedesktop/portal/desktop/session/1_42").empty(),
        "missing token slash must return empty"
    );
    require(xdpu::applicationInstance("/other/path/1_42/s1").empty(), "wrong prefix must return empty");
    const std::string huge = "/org/freedesktop/portal/desktop/session/1_" + std::string(260, '9') + "/s1";
    require(xdpu::applicationInstance(huge).empty(), "oversized sender component must return empty");
  }

  void testParseChooserReply() {
    const std::vector<xdpu::OutputInfo> outputs{
        {.name = "DP-1",
         .description = "Left Display",
         .width = 1920,
         .height = 1080,
         .x = 0,
         .y = 0,
         .logicalX = -1280,
         .logicalY = 0,
         .logicalWidth = 1280,
         .logicalHeight = 720},
        {.name = "HDMI-A-1",
         .description = "Right Display",
         .width = 1920,
         .height = 1080,
         .x = 0,
         .y = 0,
         .logicalX = 0,
         .logicalY = 0,
         .logicalWidth = 1920,
         .logicalHeight = 1080},
    };
    const std::vector<xdpu::ToplevelInfo> toplevels{
        {.identifier = "win-1", .appId = "org.example.App", .title = "Example"},
    };

    const xdpu::ChooserPolicy strictSingle{
        .sourceTypes = 1,
        .multiple = false,
        .allowRegion = false,
        .allowDynamic = false,
        .strictValidation = true,
    };
    const xdpu::ChooserPolicy strictMultiple{
        .sourceTypes = 1,
        .multiple = true,
        .allowRegion = false,
        .allowDynamic = false,
        .strictValidation = true,
    };
    const xdpu::ChooserPolicy permissive{
        .sourceTypes = 3,
        .multiple = false,
        .allowRegion = true,
        .allowDynamic = true,
        .strictValidation = false,
    };

    // Valid strict single monitor.
    {
      const auto out = xdpu::parseChooserReply(
          outputs, toplevels, R"({"selections":[{"kind":"monitor","output":"DP-1"}]})", strictSingle
      );
      require(out.status == xdpu::ChooserStatus::Selected, "valid strict single monitor should succeed");
      require(!out.dynamic, "strict monitor selection should not be dynamic");
      require(out.selections.size() == 1, "expected 1 selection");
      require(
          out.selections[0].output == "DP-1" && out.selections[0].x == -1280 && out.selections[0].width == 1280,
          "logical output geometry should be preserved"
      );
    }

    // Empty / cancelled replies in strict mode.
    require(
        xdpu::parseChooserReply(outputs, toplevels, "", strictSingle).status == xdpu::ChooserStatus::Cancelled,
        "empty output should cancel"
    );
    require(
        xdpu::parseChooserReply(outputs, toplevels, R"({"selections":[]})", strictSingle).status
            == xdpu::ChooserStatus::Cancelled,
        "empty selections array should cancel"
    );

    // Strict mode rejections.
    require(
        xdpu::parseChooserReply(outputs, toplevels, "{bad json", strictSingle).status == xdpu::ChooserStatus::Failed,
        "invalid JSON must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels, R"({"selections":[{"kind":"monitor","output":"DP-1"}],"dynamic":true})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "dynamic=true must fail when allowDynamic=false"
    );
    require(
        xdpu::parseChooserReply(outputs, toplevels, R"({"selections":[],"dynamic":true})", strictSingle).status
            == xdpu::ChooserStatus::Failed,
        "dynamic=true with empty selections must fail when allowDynamic=false"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels, R"({"selections":[{"kind":"monitor","output":"DP-1"}],"dynamic":"no"})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "non-boolean dynamic must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels,
            R"({"selections":[{"kind":"monitor","output":"DP-1"},{"kind":"monitor","output":"HDMI-A-1"}]})",
            strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "excess monitor count must fail when multiple=false"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels,
            R"({"selections":[{"kind":"monitor","output":"DP-1"},{"kind":"monitor","output":"DP-1"}]})", strictMultiple
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "duplicate monitor must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels,
            R"({"selections":[{"kind":"monitor","output":"DP-1"},{"kind":"window","identifier":"win-1"}]})",
            strictMultiple
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "mixed targets must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels, R"({"selections":[{"kind":"window","identifier":"win-1"}]})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "disallowed window target must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels,
            R"({"selections":[{"kind":"region","output":"DP-1","x":0,"y":0,"width":100,"height":100}]})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "disallowed region target must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels,
            R"({"selections":[{"kind":"monitor","output":"DP-1","x":0,"y":0,"width":100,"height":100}]})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "crop fields on monitor target must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels, R"({"selections":[{"kind":"unknown","output":"DP-1"}]})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "unknown target kind must fail in strict mode"
    );
    require(
        xdpu::parseChooserReply(
            outputs, toplevels, R"({"selections":[{"kind":"monitor","output":"NO-SUCH"}]})", strictSingle
        )
                .status
            == xdpu::ChooserStatus::Failed,
        "unresolvable monitor must fail in strict mode"
    );

    // Valid strict multiple monitors.
    {
      const auto out = xdpu::parseChooserReply(
          outputs, toplevels,
          R"({"selections":[{"kind":"monitor","output":"DP-1"},{"kind":"monitor","output":"HDMI-A-1"}]})",
          strictMultiple
      );
      require(
          out.status == xdpu::ChooserStatus::Selected && out.selections.size() == 2,
          "strict multiple monitors should succeed"
      );
      require(
          out.selections[0].output == "DP-1" && out.selections[1].output == "HDMI-A-1",
          "selection order must be preserved"
      );
    }

    // Permissive standalone behavior preserved.
    {
      const auto out = xdpu::parseChooserReply(
          outputs, toplevels,
          R"({"selections":[{"kind":"bogus"},{"kind":"window","identifier":"win-1"},{"kind":"monitor","output":"DP-1"}],"dynamic":true})",
          permissive
      );
      require(
          out.status == xdpu::ChooserStatus::Selected && out.selections.size() == 1 && out.dynamic,
          "permissive mode should skip bad entry, truncate to 1, and allow dynamic"
      );
      require(
          out.selections[0].kind == xdpu::Session::SourceKind::Window && out.selections[0].identifier == "win-1",
          "permissive mode should resolve first valid entry"
      );
    }
    {
      const auto out = xdpu::parseChooserReply(
          outputs, toplevels,
          R"({"selections":[{"kind":"region","output":"DP-1","x":10,"y":20,"width":300,"height":200}],"dynamic":true})",
          permissive
      );
      require(
          out.status == xdpu::ChooserStatus::Selected && out.selections.size() == 1 && !out.dynamic,
          "permissive mode should accept region and force dynamic=false"
      );
      require(
          out.selections[0].region.has_value() && out.selections[0].region->width == 300,
          "region geometry should be populated"
      );
    }
  }

  struct MockRemoteState : public xdpu::Session::RemoteState {
    int closeCount = 0;
    std::optional<bool> lastBackendInitiated;
    void onSessionClose(bool backendInitiated) override {
      ++closeCount;
      lastBackendInitiated = backendInitiated;
    }
  };

  struct Reply {
    bool done = false;
    std::string error;
    uint32_t status = 99;
    Dict results;
  };

  struct PortalFixture {
    xdpu::Loop loop;
    xdpu::WaylandContext wayland;
    xdpu::PipeWireContext pipewire;
    std::unique_ptr<sdbus::IConnection> frontend;
    std::unique_ptr<sdbus::IConnection> backend;
    std::unique_ptr<sdbus::IConnection> other;
    std::unique_ptr<sdbus::IObject> desktop;
    std::unique_ptr<xdpu::DesktopSessions> sessions;
    std::unique_ptr<xdpu::ScreenCastPortal> screencast;
    std::unique_ptr<sdbus::IProxy> proxy;
    std::unique_ptr<sdbus::IProxy> otherProxy;
    uint32_t nextHandle = 0;

    explicit PortalFixture(const xdpu::Config& config = {}) : wayland(loop), pipewire(loop) {
      frontend = sdbus::createSessionBusConnection(sdbus::ServiceName{kFrontend});
      backend = sdbus::createSessionBusConnection(sdbus::ServiceName{kBackend});
      other = sdbus::createSessionBusConnection();
      desktop = sdbus::createObject(*backend, sdbus::ObjectPath{kDesktop});
      sessions = std::make_unique<xdpu::DesktopSessions>(loop, *backend);
      screencast =
          std::make_unique<xdpu::ScreenCastPortal>(loop, *backend, *desktop, *sessions, config, wayland, pipewire);
      proxy = sdbus::createProxy(*frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});
      otherProxy = sdbus::createProxy(*other, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{kDesktop});
    }

    ~PortalFixture() {
      screencast.reset();
      sessions.reset();
      desktop.reset();
    }

    void pump() {
      for (auto* conn : {backend.get(), frontend.get(), other.get()}) {
        if (conn != nullptr) {
          while (conn->processPendingEvent()) {
          }
        }
      }
      require(loop.addTimer(0, [this] { loop.quit(); }) != 0, "failed to schedule loop quit timer");
      loop.run();
      for (auto* conn : {backend.get(), frontend.get(), other.get()}) {
        if (conn != nullptr) {
          while (conn->processPendingEvent()) {
          }
        }
      }
    }

    void until(const std::function<bool()>& ready) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for async D-Bus condition");
        pump();
      }
    }

    std::string handle() { return "/org/freedesktop/portal/desktop/request/1_1/r" + std::to_string(++nextHandle); }

    template <typename... Args> std::shared_ptr<Reply> call(sdbus::IProxy& target, const char* method, Args&&... args) {
      auto reply = std::make_shared<Reply>();
      target.callMethodAsync(method)
          .onInterface(kScreenCast)
          .withArguments(std::forward<Args>(args)...)
          .uponReplyInvoke([reply](std::optional<sdbus::Error> error, uint32_t status, Dict results) {
            reply->error = error ? std::string(error->getName()) : std::string{};
            reply->status = status;
            reply->results = std::move(results);
            reply->done = true;
          });
      until([&] { return reply->done; });
      return reply;
    }
  };

  void testDesktopSessionsAndScreenCast() {
    xdpu::Config config;
    config.screencast.chooserCmd = "sleep 30";
    PortalFixture fx(config);

    // 1. Non-frontend caller is rejected with NotAllowed.
    {
      const auto reply = fx.call(
          *fx.otherProxy, "CreateSession", sdbus::ObjectPath{fx.handle()},
          sdbus::ObjectPath{"/org/freedesktop/portal/desktop/session/1_1/unauth"}, std::string("app.a"), Dict{}
      );
      require(reply->error == "org.freedesktop.portal.Error.NotAllowed", "non-frontend CreateSession must fail");
    }

    // 2. CreateSession collision must reject without closing the live entry.
    const std::string scPath = "/org/freedesktop/portal/desktop/session/1_1/sc1";
    {
      const auto first = fx.call(
          *fx.proxy, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{scPath}, std::string("app.sc"),
          Dict{}
      );
      require(first->error.empty() && first->status == 0, "first ScreenCast.CreateSession should succeed");
      const auto live = fx.sessions->find(scPath, "app.sc", xdpu::SessionOwnerKind::ScreenCast);
      require(live != nullptr && !live->closed(), "session should be live in DesktopSessions");

      const auto collide = fx.call(
          *fx.proxy, "CreateSession", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{scPath}, std::string("app.sc"),
          Dict{}
      );
      require(collide->error.empty() && collide->status == 2, "colliding CreateSession must return status 2");
      require(!live->closed(), "colliding CreateSession must NOT close the existing live session");
      require(
          fx.sessions->find(scPath, "app.sc", xdpu::SessionOwnerKind::ScreenCast) == live,
          "live session identity must remain unchanged after collision"
      );
    }

    // 3. RD-owned Session: SelectSources validation, Start rejection, RemoteState teardown hooks, Closed() rules.
    const std::string rdPath = "/org/freedesktop/portal/desktop/session/1_1/rd1";
    auto rdSession = fx.sessions->create(xdpu::SessionOwnerKind::RemoteDesktop, rdPath, "app.rd");
    require(rdSession != nullptr, "RD session creation should succeed");
    auto rdState = std::make_shared<MockRemoteState>();
    rdSession->setRemoteState(rdState);
    int hookCount = 0;
    rdSession->addCloseHook([&](bool) { ++hookCount; });
    require(rdSession->appInstance() == ":1.1", "RD session appInstance should parse");
    require(
        xdpu::ScreenCastPortal::encodeStreams(*rdSession).empty(), "encodeStreams on empty session should be empty"
    );

    // ScreenCast.Start must reject RD-owned session without mutating or closing it.
    {
      const auto startReply = fx.call(
          *fx.proxy, "Start", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath}, std::string("app.rd"),
          std::string{}, Dict{}
      );
      require(startReply->error.empty() && startReply->status == 2, "ScreenCast.Start must reject RD session");
      require(!rdSession->closed(), "ScreenCast.Start must not close RD session");
    }

    // ScreenCast.SelectSources invalid cases on RD session must reject without mutating it.
    const auto expectRdSelectFail = [&](const std::string& appId, const Dict& options, const char* why) {
      const auto r = fx.call(
          *fx.proxy, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath}, appId, options
      );
      require(r->error.empty() && r->status == 2, why);
      require(!rdSession->sourcesSelected(), "failed RD SelectSources must not mark sourcesSelected");
      require(!rdSession->closed(), "failed RD SelectSources must not close RD session");
    };
    expectRdSelectFail("wrong.app", Dict{}, "wrong app_id must fail");
    expectRdSelectFail("", Dict{}, "empty app_id against non-empty session must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{0}}}}, "types=0 must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{2}}}}, "window-only must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{4}}}}, "virtual-only must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{6}}}}, "window|virtual must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{uint32_t{9}}}}, "unknown type bits must fail");
    expectRdSelectFail("app.rd", Dict{{"types", sdbus::Variant{std::string{"monitor"}}}}, "wrong types type must fail");
    expectRdSelectFail("app.rd", Dict{{"multiple", sdbus::Variant{uint32_t{1}}}}, "wrong multiple type must fail");
    expectRdSelectFail("app.rd", Dict{{"cursor_mode", sdbus::Variant{uint32_t{3}}}}, "invalid cursor_mode must fail");
    expectRdSelectFail(
        "app.rd", Dict{{"cursor_mode", sdbus::Variant{std::string{"hidden"}}}}, "wrong cursor_mode type must fail"
    );
    expectRdSelectFail("app.rd", Dict{{"persist_mode", sdbus::Variant{uint32_t{1}}}}, "nonzero persist_mode must fail");
    expectRdSelectFail("app.rd", Dict{{"persist_mode", sdbus::Variant{uint32_t{2}}}}, "persist_mode=2 must fail on RD");
    expectRdSelectFail(
        "app.rd",
        Dict{{"restore_data", sdbus::Variant{RestoreTuple{"umbriel", 2U, sdbus::Variant{std::vector<Dict>{}}}}}},
        "separate restore_data must fail on RD"
    );

    // Valid RD SelectSources: monitor|window (3) clamped to monitor (1), multiple=true, cursor_mode=2.
    {
      const auto r = fx.call(
          *fx.proxy, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath}, std::string("app.rd"),
          Dict{
              {"types", sdbus::Variant{uint32_t{3}}},
              {"multiple", sdbus::Variant{true}},
              {"cursor_mode", sdbus::Variant{uint32_t{2}}},
              {"persist_mode", sdbus::Variant{uint32_t{0}}},
              {"unknown_extension_key", sdbus::Variant{std::string{"ignored"}}},
          }
      );
      require(r->error.empty() && r->status == 0, "valid RD SelectSources should succeed");
      require(rdSession->sourcesSelected(), "sourcesSelected should be set");
      require(rdSession->sourceTypes() == 1U, "RD sourceTypes must be clamped to monitor bit only");
      require(rdSession->multiple(), "RD multiple=true should be preserved");
      require(rdSession->cursorMode() == 2U, "RD cursor_mode should be preserved");
      require(rdSession->persistMode() == 0U, "RD persist_mode must be 0");
    }

    // Duplicate RD SelectSources must fail.
    {
      const auto dup = fx.call(
          *fx.proxy, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath}, std::string("app.rd"),
          Dict{}
      );
      require(dup->error.empty() && dup->status == 2, "duplicate RD SelectSources must fail");
    }

    // RD SelectSources after freezeSelections() (i.e. Starting) must fail; empty app_id matching works.
    const std::string rdPath2 = "/org/freedesktop/portal/desktop/session/1_1/rd2";
    auto rdSession2 = fx.sessions->create(xdpu::SessionOwnerKind::RemoteDesktop, rdPath2, "");
    require(rdSession2 != nullptr, "empty app_id RD session creation should succeed");
    auto rdState2 = std::make_shared<MockRemoteState>();
    rdSession2->setRemoteState(rdState2);
    rdSession2->freezeSelections();
    {
      const auto frozen = fx.call(
          *fx.proxy, "SelectSources", sdbus::ObjectPath{fx.handle()}, sdbus::ObjectPath{rdPath2}, std::string(""),
          Dict{}
      );
      require(frozen->error.empty() && frozen->status == 2, "SelectSources after Starting/freeze must fail");
      require(!rdSession2->sourcesSelected(), "frozen RD session must not be mutated");
    }

    // Standalone commands / focus changes / reportActive must not touch RD sessions.
    bool activeReported = false;
    fx.screencast->setActiveChangedHandler([&](bool active) { activeReported = active; });
    require(!activeReported, "reportActive should be false with no dynamic standalone streams");
    fx.screencast->onScreenCastCommand({.kind = xdpu::ScreenCastCommand::Kind::Clear, .value = {}, .serial = 1});
    fx.screencast->onFocusedWindowChanged(std::string("win-1"));
    fx.screencast->onFocusedOutputChanged(std::string("DP-1"));
    require(!rdSession->closed() && !rdSession2->closed(), "standalone commands must not affect RD sessions");

    // 4. Frontend Session.Close invokes RemoteState::onSessionClose(false) and does NOT emit Closed().
    {
      auto sessionProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{rdPath});
      int closedSignals = 0;
      sessionProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });

      // Non-frontend Close must fail with NotAllowed.
      auto otherSessionProxy = sdbus::createProxy(*fx.other, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{rdPath});
      bool otherClosed = false;
      std::string otherErr;
      otherSessionProxy->callMethodAsync("Close").onInterface(kSession).uponReplyInvoke(
          [&](std::optional<sdbus::Error> e) {
            otherErr = e ? std::string(e->getName()) : std::string{};
            otherClosed = true;
          }
      );
      fx.until([&] { return otherClosed; });
      require(otherErr == "org.freedesktop.portal.Error.NotAllowed", "non-frontend Session.Close must fail");
      require(!rdSession->closed(), "failed non-frontend Close must not close session");

      bool closedDone = false;
      std::string closeErr;
      sessionProxy->callMethodAsync("Close").onInterface(kSession).uponReplyInvoke([&](std::optional<sdbus::Error> e) {
        closeErr = e ? std::string(e->getName()) : std::string{};
        closedDone = true;
      });
      fx.until([&] { return closedDone; });
      require(closeErr.empty(), "frontend Session.Close should succeed");
      require(rdSession->closed(), "session should be marked closed");
      require(
          rdState->closeCount == 1 && rdState->lastBackendInitiated == false,
          "Session.Close must invoke RemoteState::onSessionClose(false)"
      );
      require(hookCount == 1, "close hook must run on Session.Close");
      fx.pump();
      require(closedSignals == 0, "frontend Session.Close must NOT echo Closed() signal");
    }

    // 5. Backend closeByBackend() invokes RemoteState::onSessionClose(true) and emits Closed() once.
    {
      auto sessionProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{rdPath2});
      int closedSignals = 0;
      sessionProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });
      fx.pump();
      rdSession2->closeByBackend();
      rdSession2->closeByBackend(); // idempotent
      fx.until([&] { return closedSignals == 1; });
      fx.pump();
      require(closedSignals == 1, "closeByBackend must emit Closed() exactly once");
      require(
          rdState2->closeCount == 1 && rdState2->lastBackendInitiated == true,
          "closeByBackend must invoke RemoteState::onSessionClose(true)"
      );
    }

    // 6. Stale path reuse: close old session and immediately recreate at same path before deferred erase runs;
    //    old deferred erase timer must NOT erase the new owner of the same path!
    {
      const std::string reusePath = "/org/freedesktop/portal/desktop/session/1_1/reuse";
      auto oldSession = fx.sessions->create(xdpu::SessionOwnerKind::ScreenCast, reusePath, "app.reuse");
      require(oldSession != nullptr, "initial reuse session should succeed");
      oldSession->close(); // queues deferred erase on loop timer 0

      // Immediately create replacement BEFORE pumping the loop.
      auto newSession = fx.sessions->create(xdpu::SessionOwnerKind::RemoteDesktop, reusePath, "app.reuse");
      require(newSession != nullptr && newSession != oldSession, "immediate reuse after close should succeed");

      // Pump loop so oldSession's deferred erase fires.
      fx.pump();
      fx.pump();

      const auto found = fx.sessions->find(reusePath, "app.reuse", xdpu::SessionOwnerKind::RemoteDesktop);
      require(
          found == newSession && !newSession->closed(),
          "stale deferred erase must NOT remove the newer session at the same path"
      );
      newSession->close();
      fx.pump();
    }

    // 7. App exit tracking via NameOwnerChanged closes matching appInstance session and notifies observer.
    {
      auto appConn = sdbus::createSessionBusConnection();
      const std::string uniqueName = std::string(appConn->getUniqueName());
      require(!uniqueName.empty() && uniqueName[0] == ':', "app connection must have unique name");
      std::string component = uniqueName.substr(1);
      std::ranges::replace(component, '.', '_');
      const std::string appPath = "/org/freedesktop/portal/desktop/session/" + component + "/exit_test";

      std::string vanishedName;
      xdpu::DesktopSessions::Observer observer;
      observer.onBusNameVanished = [&](const std::string& name) {
        if (name == uniqueName) {
          vanishedName = name;
        }
      };
      const uint64_t obs = fx.sessions->addObserver(std::move(observer));

      auto appSession = fx.sessions->create(xdpu::SessionOwnerKind::RemoteDesktop, appPath, "app.exit");
      require(
          appSession != nullptr && appSession->appInstance() == uniqueName, "app exit session should record unique name"
      );
      auto appState = std::make_shared<MockRemoteState>();
      appSession->setRemoteState(appState);

      appConn.reset(); // disconnect app peer from D-Bus
      fx.until([&] { return appSession->closed() && vanishedName == uniqueName; });
      require(
          appState->closeCount == 1 && appState->lastBackendInitiated == true,
          "app exit must close session via closeByBackend()"
      );
      fx.sessions->removeObserver(obs);
    }

    // 8. Cancellable chooseSources: cancel terminates chooser without invoking callback;
    //    strict invalid JSON returns ChooserStatus::Failed; empty returns Cancelled.
    {
      bool called = false;
      auto op = fx.screencast->chooseSources(
          {.sourceTypes = 1, .multiple = false, .allowRegion = false, .allowDynamic = false, .strictValidation = true},
          [&](const xdpu::ChooserOutcome&) { called = true; }
      );
      require(op != nullptr, "chooseSources should return cancellable operation");
      op->cancel();
      fx.pump();
      require(!called, "cancelled chooseSources must not invoke callback");

      xdpu::Config badCfg;
      badCfg.screencast.chooserCmd = R"(printf '{"selections":[{"kind":"window","identifier":"w1"}]}\n')";
      fx.screencast->onConfigChanged(config, badCfg);
      std::optional<xdpu::ChooserOutcome> badOutcome;
      auto op2 = fx.screencast->chooseSources(
          {.sourceTypes = 1, .multiple = false, .allowRegion = false, .allowDynamic = false, .strictValidation = true},
          [&](xdpu::ChooserOutcome out) { badOutcome = std::move(out); }
      );
      fx.until([&] { return badOutcome.has_value(); });
      require(badOutcome->status == xdpu::ChooserStatus::Failed, "strict chooser rejection must yield Failed");

      xdpu::Config cancelCfg;
      cancelCfg.screencast.chooserCmd = R"(printf '{"selections":[]}\n')";
      fx.screencast->onConfigChanged(badCfg, cancelCfg);
      std::optional<xdpu::ChooserOutcome> cancelOutcome;
      auto op3 = fx.screencast->chooseSources(
          {.sourceTypes = 1, .multiple = false, .allowRegion = false, .allowDynamic = false, .strictValidation = true},
          [&](xdpu::ChooserOutcome out) { cancelOutcome = std::move(out); }
      );
      fx.until([&] { return cancelOutcome.has_value(); });
      require(cancelOutcome->status == xdpu::ChooserStatus::Cancelled, "empty chooser reply must yield Cancelled");
    }

    // 9. Frontend owner replacement increments ownerEpoch, closes old sessions without emitting Closed(),
    //    and prevents the new frontend from using old sessions.
    {
      const uint64_t initialEpoch = fx.sessions->ownerEpoch();
      const std::string epochPath = "/org/freedesktop/portal/desktop/session/1_1/epoch1";
      auto oldRd = fx.sessions->create(xdpu::SessionOwnerKind::RemoteDesktop, epochPath, "app.epoch");
      require(oldRd != nullptr && oldRd->ownerEpoch() == initialEpoch, "session should capture current epoch");
      auto oldState = std::make_shared<MockRemoteState>();
      oldRd->setRemoteState(oldState);

      auto sessionProxy = sdbus::createProxy(*fx.frontend, sdbus::ServiceName{kBackend}, sdbus::ObjectPath{epochPath});
      int closedSignals = 0;
      sessionProxy->uponSignal("Closed").onInterface(kSession).call([&] { ++closedSignals; });
      fx.pump();

      uint64_t notifiedEpoch = 0;
      xdpu::DesktopSessions::Observer observer;
      observer.onFrontendChanged = [&](uint64_t epoch) { notifiedEpoch = epoch; };
      const uint64_t obs = fx.sessions->addObserver(std::move(observer));

      // Drop old frontend owner and claim on a new connection.
      sessionProxy.reset();
      fx.proxy.reset();
      fx.frontend.reset();
      fx.until([&] { return fx.sessions->ownerEpoch() > initialEpoch; });
      require(oldRd->closed(), "frontend departure must close old sessions");
      require(
          oldState->closeCount == 1 && oldState->lastBackendInitiated == false,
          "frontend departure must close without signalling departed owner"
      );
      require(closedSignals == 0, "must not emit Closed() to departed frontend");
      require(notifiedEpoch == fx.sessions->ownerEpoch(), "observer should receive updated epoch");

      auto replacement = sdbus::createSessionBusConnection(sdbus::ServiceName{kFrontend});
      const uint64_t afterLossEpoch = fx.sessions->ownerEpoch();
      fx.until([&] { return fx.sessions->ownerEpoch() > afterLossEpoch; });
      require(
          fx.sessions->findAnyOwner(epochPath, "app.epoch") == nullptr,
          "old session must not be visible under new frontend epoch"
      );

      fx.sessions->removeObserver(obs);
    }
  }
} // namespace

int main() {
  testApplicationInstance();
  testParseChooserReply();
  testDesktopSessionsAndScreenCast();
  return EXIT_SUCCESS;
}

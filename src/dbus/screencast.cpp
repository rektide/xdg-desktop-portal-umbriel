#include "dbus/screencast.h"

#include "config/config.h"
#include "dbus/request.h"
#include "dbus/session.h"
#include "loop/loop.h"
#include "pipewire/pipewire.h"
#include "umbriel/ipc.h"
#include "wayland/wayland.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <format>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <optional>
#include <print>
#include <random>
#include <sdbus-c++/sdbus-c++.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace xdpu {

  namespace {

    constexpr char kInterface[] = "org.freedesktop.impl.portal.ScreenCast";
    constexpr uint32_t kSourceMonitor = 1;
    constexpr uint32_t kSourceWindow = 2;
    constexpr uint32_t kKnownSourceTypes = 0x7U; // Monitor (1) | Window (2) | Virtual (4)
    constexpr uint32_t kAvailableSourceTypes = kSourceMonitor | kSourceWindow;
    constexpr uint32_t kCursorHidden = 1;
    constexpr uint32_t kCursorEmbedded = 2;
    constexpr uint32_t kCursorMetadata = 4;
    constexpr uint32_t kAvailableCursorModes = kCursorHidden | kCursorEmbedded | kCursorMetadata;
    constexpr int kStreamSetupTimeoutMs = 5000;

    using RestoreTuple = sdbus::Struct<std::string, uint32_t, sdbus::Variant>;

    std::string firstLine(std::string_view text) {
      const size_t begin = text.find_first_not_of(" \t\r\n");
      if (begin == std::string_view::npos) {
        return {};
      }
      const size_t end = text.find_first_of("\r\n", begin);
      const std::string_view line =
          text.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin);
      const size_t trimmedEnd = line.find_last_not_of(" \t");
      if (trimmedEnd == std::string_view::npos) {
        return {};
      }
      return std::string(line.substr(0, trimmedEnd + 1));
    }

    template <typename T> std::optional<T> optionValue(const PortalResults& options, const std::string& key) {
      const auto it = options.find(key);
      if (it == options.end() || !it->second.containsValueOfType<T>()) {
        return std::nullopt;
      }
      try {
        return it->second.get<T>();
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }

    // Distinguishes absent option (nullopt) from present-with-wrong-type (false return).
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

    std::optional<std::string> dictString(const PortalResults& dict, const std::string& key) {
      const auto it = dict.find(key);
      if (it == dict.end() || !it->second.containsValueOfType<std::string>()) {
        return std::nullopt;
      }
      try {
        return it->second.get<std::string>();
      } catch (const std::exception&) {
        return std::nullopt;
      }
    }

    const OutputInfo* findOutput(const std::vector<OutputInfo>& outputs, std::string_view name) {
      const auto it = std::ranges::find_if(outputs, [&](const OutputInfo& output) { return output.name == name; });
      return it == outputs.end() ? nullptr : &*it;
    }

    const OutputInfo* findOutput(const WaylandContext& wayland, std::string_view name) {
      return findOutput(wayland.outputs(), name);
    }

    const ToplevelInfo* findToplevelByIdentifier(const std::vector<ToplevelInfo>& toplevels, std::string_view id) {
      const auto it =
          std::ranges::find_if(toplevels, [&](const ToplevelInfo& toplevel) { return toplevel.identifier == id; });
      return it == toplevels.end() ? nullptr : &*it;
    }

    const ToplevelInfo* findToplevelByIdentifier(const WaylandContext& wayland, std::string_view identifier) {
      return findToplevelByIdentifier(wayland.toplevels(), identifier);
    }

    Session::Selection selectionForOutput(const OutputInfo& output) {
      Session::Selection selection;
      selection.kind = Session::SourceKind::Monitor;
      selection.output = output.name;
      selection.title = output.description;
      // The portal reports stream position and size in compositor (logical)
      // coordinates.  Without xdg-output, fall back to the wl_output geometry.
      const bool logical = output.logicalWidth > 0 && output.logicalHeight > 0;
      selection.x = logical ? output.logicalX : output.x;
      selection.y = logical ? output.logicalY : output.y;
      selection.width = logical ? output.logicalWidth : output.width;
      selection.height = logical ? output.logicalHeight : output.height;
      return selection;
    }

    Session::Selection selectionForToplevel(const ToplevelInfo& toplevel) {
      Session::Selection selection;
      selection.kind = Session::SourceKind::Window;
      selection.identifier = toplevel.identifier;
      selection.appId = toplevel.appId;
      selection.title = toplevel.title;
      return selection;
    }

    std::optional<Session::Selection> parseWindowEntry(const PortalResults& entry, RestoreDataVersion version) {
      switch (version) {
      case RestoreDataVersion::AppIdOnly:
        // v1 identified windows by app_id, which names an application, not a window; prompt.
        return std::nullopt;

      case RestoreDataVersion::Identifier: {
        // The protocol guarantees a nonempty identifier, not a nonempty app_id.
        const auto identifier = dictString(entry, "identifier");
        if (!identifier || identifier->empty()) {
          return std::nullopt;
        }
        Session::Selection selection;
        selection.kind = Session::SourceKind::Window;
        selection.identifier = *identifier;
        selection.appId = dictString(entry, "app_id").value_or(std::string{});
        selection.title = dictString(entry, "title").value_or(std::string{});
        return selection;
      }
      }
      return std::nullopt;
    }

    std::optional<Session::Selection> parseMonitorEntry(const PortalResults& entry) {
      const auto output = dictString(entry, "output");
      if (!output || output->empty()) {
        return std::nullopt;
      }
      Session::Selection selection;
      selection.kind = Session::SourceKind::Monitor;
      selection.output = *output;
      selection.title = dictString(entry, "title").value_or(std::string{});
      return selection;
    }

    std::optional<Session::Selection> parseEntry(const PortalResults& entry, RestoreDataVersion version) {
      const auto kind = dictString(entry, "kind");
      if (!kind) {
        return std::nullopt;
      }
      if (*kind == "monitor") {
        return parseMonitorEntry(entry);
      }
      if (*kind == "window") {
        return parseWindowEntry(entry, version);
      }
      return std::nullopt;
    }

    struct SelectionRequest {
      std::vector<Session::Selection> selections;
      // The user opted this share into Umbriel's target-changing actions.
      bool dynamic = false;
    };

    SelectionRequest parseRestoreData(const PortalResults& options) {
      const auto it = options.find("restore_data");
      if (it == options.end() || !it->second.containsValueOfType<RestoreTuple>()) {
        return {};
      }

      RestoreTuple restore;
      try {
        restore = it->second.get<RestoreTuple>();
      } catch (const std::exception&) {
        return {};
      }

      const auto version = restoreDataVersionFromWire(std::get<1>(restore));
      if (std::get<0>(restore) != "umbriel" || !version) {
        return {};
      }

      std::vector<PortalResults> entries;
      try {
        if (!std::get<2>(restore).containsValueOfType<std::vector<PortalResults>>()) {
          return {};
        }
        entries = std::get<2>(restore).get<std::vector<PortalResults>>();
      } catch (const std::exception&) {
        return {};
      }

      SelectionRequest request;
      request.selections.reserve(entries.size());
      for (const PortalResults& entry : entries) {
        const auto selection = parseEntry(entry, *version);
        if (!selection) {
          return {};
        }
        request.selections.push_back(*selection);
      }
      // Only a lone source can follow target actions; older records never carry the key and restore fixed.
      request.dynamic = request.selections.size() == 1 && optionValue<bool>(entries.front(), "dynamic").value_or(false);
      return request;
    }

    std::optional<Session::Selection>
    resolveSelection(const WaylandContext& wayland, const Session::Selection& stored) {
      switch (stored.kind) {
      case Session::SourceKind::Monitor:
        if (const OutputInfo* output = findOutput(wayland, stored.output)) {
          return selectionForOutput(*output);
        }
        return std::nullopt;

      case Session::SourceKind::Window:
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, stored.identifier)) {
          return selectionForToplevel(*toplevel);
        }
        return std::nullopt;
      }
      return std::nullopt;
    }

    // Refused whole rather than narrowed: dropping a source the user chose is a
    // silent substitution, and which one got dropped would depend on entry order.
    std::vector<Session::Selection> resolveRestoreSelections(
        const WaylandContext& wayland, const std::vector<Session::Selection>& restore, bool multiple,
        uint32_t sourceTypes
    ) {
      if (restore.empty() || (!multiple && restore.size() > 1)) {
        return {};
      }
      // A source of a type the session did not request is refused like any unresolvable one.
      if (std::ranges::any_of(restore, [&](const Session::Selection& stored) {
            const uint32_t sourceType = stored.kind == Session::SourceKind::Monitor ? kSourceMonitor : kSourceWindow;
            return (sourceTypes & sourceType) == 0;
          })) {
        return {};
      }

      std::vector<Session::Selection> matches;
      matches.reserve(restore.size());
      for (const Session::Selection& stored : restore) {
        const auto live = resolveSelection(wayland, stored);
        if (!live) {
          return {};
        }
        matches.push_back(*live);
      }
      return matches;
    }

    // A chooser region names its output and gives the rectangle in that output's logical coordinates. It is
    // clipped to the output.
    std::optional<Session::Selection>
    selectionForRegion(const std::vector<OutputInfo>& outputs, const nlohmann::json& value) {
      const auto outputIt = value.find("output");
      if (outputIt == value.end() || !outputIt->is_string()) {
        return std::nullopt;
      }
      const OutputInfo* output = findOutput(outputs, outputIt->get<std::string>());
      if (output == nullptr || output->logicalWidth <= 0 || output->logicalHeight <= 0) {
        return std::nullopt;
      }
      const int32_t x = value.value("x", 0);
      const int32_t y = value.value("y", 0);
      const int32_t width = value.value("width", 0);
      const int32_t height = value.value("height", 0);
      if (width <= 0 || height <= 0) {
        return std::nullopt;
      }
      const int32_t left = std::clamp(x, 0, output->logicalWidth);
      const int32_t top = std::clamp(y, 0, output->logicalHeight);
      const auto right = static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(x) + width, output->logicalWidth));
      const auto bottom =
          static_cast<int32_t>(std::min<int64_t>(static_cast<int64_t>(y) + height, output->logicalHeight));
      if (right <= left || bottom <= top) {
        return std::nullopt;
      }

      Session::Selection selection = selectionForOutput(*output);
      selection.title = std::format("{} region", output->name);
      selection.x = output->logicalX + left;
      selection.y = output->logicalY + top;
      selection.width = right - left;
      selection.height = bottom - top;
      selection.region = CaptureRegion{
          .x = left,
          .y = top,
          .width = selection.width,
          .height = selection.height,
      };
      return selection;
    }

    bool hasCropFields(const nlohmann::json& value) {
      return value.contains("region")
          || value.contains("x")
          || value.contains("y")
          || value.contains("width")
          || value.contains("height");
    }

    ChooserOutcome chooserStatus(ChooserStatus status) {
      ChooserOutcome outcome;
      outcome.status = status;
      return outcome;
    }

    ChooserOutcome parseChooserReplyStrict(
        const std::vector<OutputInfo>& outputs, const std::vector<ToplevelInfo>& toplevels, std::string_view line,
        const ChooserPolicy& policy
    ) {
      nlohmann::json json;
      try {
        json = nlohmann::json::parse(line);
      } catch (const std::exception& error) {
        std::println(stderr, "screencast: chooser returned invalid JSON: {}", error.what());
        return chooserStatus(ChooserStatus::Failed);
      }
      if (!json.is_object()) {
        return chooserStatus(ChooserStatus::Failed);
      }

      bool requestedDynamic = false;
      if (const auto dynamicIt = json.find("dynamic"); dynamicIt != json.end()) {
        if (!dynamicIt->is_boolean()) {
          return chooserStatus(ChooserStatus::Failed);
        }
        requestedDynamic = dynamicIt->get<bool>();
        if (requestedDynamic && (!policy.allowDynamic || policy.multiple)) {
          return chooserStatus(ChooserStatus::Failed);
        }
      }

      const auto selectionsIt = json.find("selections");
      if (selectionsIt == json.end() || !selectionsIt->is_array()) {
        return chooserStatus(ChooserStatus::Failed);
      }
      if (selectionsIt->empty()) {
        return chooserStatus(ChooserStatus::Cancelled);
      }
      if (!policy.multiple && selectionsIt->size() > 1) {
        return chooserStatus(ChooserStatus::Failed);
      }
      if (requestedDynamic && selectionsIt->size() != 1) {
        return chooserStatus(ChooserStatus::Failed);
      }

      ChooserOutcome outcome;
      outcome.selections.reserve(selectionsIt->size());
      std::optional<std::string> firstKind;
      std::set<std::string> seenTargets;

      for (const auto& value : *selectionsIt) {
        if (!value.is_object()) {
          return chooserStatus(ChooserStatus::Failed);
        }
        const auto kindIt = value.find("kind");
        if (kindIt == value.end() || !kindIt->is_string()) {
          return chooserStatus(ChooserStatus::Failed);
        }
        const std::string kind = kindIt->get<std::string>();
        if (firstKind && *firstKind != kind) {
          return chooserStatus(ChooserStatus::Failed);
        }
        firstKind = kind;

        if (kind == "monitor") {
          if ((policy.sourceTypes & kSourceMonitor) == 0 || hasCropFields(value)) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const auto outputIt = value.find("output");
          if (outputIt == value.end() || !outputIt->is_string()) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const std::string outputName = outputIt->get<std::string>();
          if (outputName.empty() || !seenTargets.insert(outputName).second) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const OutputInfo* outputInfo = findOutput(outputs, outputName);
          if (outputInfo == nullptr) {
            return chooserStatus(ChooserStatus::Failed);
          }
          outcome.selections.push_back(selectionForOutput(*outputInfo));
        } else if (kind == "window") {
          if ((policy.sourceTypes & kSourceWindow) == 0) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const auto idIt = value.find("identifier");
          if (idIt == value.end() || !idIt->is_string()) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const std::string identifier = idIt->get<std::string>();
          if (identifier.empty() || !seenTargets.insert(identifier).second) {
            return chooserStatus(ChooserStatus::Failed);
          }
          const ToplevelInfo* toplevel = findToplevelByIdentifier(toplevels, identifier);
          if (toplevel == nullptr) {
            return chooserStatus(ChooserStatus::Failed);
          }
          outcome.selections.push_back(selectionForToplevel(*toplevel));
        } else if (kind == "region") {
          if (!policy.allowRegion || (policy.sourceTypes & kSourceMonitor) == 0 || requestedDynamic) {
            return chooserStatus(ChooserStatus::Failed);
          }
          auto region = selectionForRegion(outputs, value);
          if (!region) {
            return chooserStatus(ChooserStatus::Failed);
          }
          outcome.selections.push_back(std::move(*region));
        } else {
          return chooserStatus(ChooserStatus::Failed);
        }
      }

      outcome.status = ChooserStatus::Selected;
      outcome.dynamic = requestedDynamic;
      return outcome;
    }

    std::string makeUuid() {
      std::random_device random;
      std::uniform_int_distribution<uint32_t> dist(0, 255);
      std::array<uint8_t, 16> bytes{};
      for (uint8_t& byte : bytes) {
        byte = static_cast<uint8_t>(dist(random));
      }
      bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0f) | 0x40);
      bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3f) | 0x80);

      std::ostringstream out;
      out << std::hex << std::setfill('0');
      for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
          out << '-';
        }
        out << std::setw(2) << static_cast<int>(bytes[i]);
      }
      return out.str();
    }

  } // namespace

  ChooserOutcome parseChooserReply(
      const std::vector<OutputInfo>& outputs, const std::vector<ToplevelInfo>& toplevels, std::string_view output,
      const ChooserPolicy& policy
  ) {
    const std::string line = firstLine(output);
    if (line.empty()) {
      return chooserStatus(ChooserStatus::Cancelled);
    }

    if (policy.strictValidation) {
      return parseChooserReplyStrict(outputs, toplevels, line, policy);
    }

    ChooserOutcome outcome;
    auto& selections = outcome.selections;
    try {
      const auto json = nlohmann::json::parse(line);
      if (!json.is_object()) {
        return chooserStatus(ChooserStatus::Cancelled);
      }
      const auto values = json.value("selections", nlohmann::json::array());
      if (!values.is_array()) {
        return chooserStatus(ChooserStatus::Cancelled);
      }
      for (const auto& value : values) {
        if (!value.is_object()) {
          continue;
        }
        const std::string kind = value.value("kind", "");
        if (kind == "monitor" && (policy.sourceTypes & kSourceMonitor) != 0) {
          if (const OutputInfo* outputInfo = findOutput(outputs, value.value("output", ""))) {
            selections.push_back(selectionForOutput(*outputInfo));
          }
        } else if (kind == "window" && (policy.sourceTypes & kSourceWindow) != 0) {
          if (const ToplevelInfo* toplevel = findToplevelByIdentifier(toplevels, value.value("identifier", ""))) {
            selections.push_back(selectionForToplevel(*toplevel));
          }
        } else if (kind == "region" && policy.allowRegion && (policy.sourceTypes & kSourceMonitor) != 0) {
          if (auto region = selectionForRegion(outputs, value)) {
            selections.push_back(std::move(*region));
          }
        }

        if (!policy.multiple && !selections.empty()) {
          break;
        }
      }
      // A chooser that does not ask for a changeable share gets a fixed one.
      const auto dynamic = json.find("dynamic");
      // A region is fixed: target actions replace whole outputs or windows.
      outcome.dynamic = policy.allowDynamic
          && selections.size() == 1
          && !selections.front().region
          && dynamic != json.end()
          && dynamic->is_boolean()
          && dynamic->get<bool>();
    } catch (const std::exception& error) {
      std::println(stderr, "screencast: chooser returned invalid JSON: {}", error.what());
      return chooserStatus(ChooserStatus::Cancelled);
    }

    outcome.status = selections.empty() ? ChooserStatus::Cancelled : ChooserStatus::Selected;
    return outcome;
  }

  struct ScreenCastPortal::Impl {
    struct DynamicGrant {
      uint64_t serial = 0;
      Session::DynamicMode mode = Session::DynamicMode::Manual;
      std::chrono::steady_clock::time_point createdAt;
    };

    struct PendingCapture {
      Session::Selection selection;
      std::unique_ptr<WaylandContext::CaptureSession> capture;
      CaptureConstraints constraints;
      bool hasConstraints = false;
      Session::DynamicMode dynamicMode = Session::DynamicMode::Static;
    };

    struct ChooseOperation : public CancellableOperation, public std::enable_shared_from_this<ChooseOperation> {
      Impl& portal;
      ChooserPolicy policy;
      ChooserCallback callback;
      std::shared_ptr<AsyncProcess> process;
      bool done = false;

      ChooseOperation(Impl& portal, ChooserPolicy policy, ChooserCallback callback)
          : portal(portal), policy(policy), callback(std::move(callback)) {}

      ~ChooseOperation() override { cancel(); }

      void start() {
        if (portal.config.screencast.chooserCmd.empty()) {
          std::println(stderr, "screencast: no chooser command configured; cancelling");
          complete(chooserStatus(ChooserStatus::Cancelled));
          return;
        }

        std::string input = portal.wayland.buildChooserJson(
            policy.sourceTypes, policy.multiple, policy.allowRegion, policy.allowDynamic
        );
        input.push_back('\n');

        auto self = shared_from_this();
        process = AsyncProcess::start(
            portal.loop, portal.config.screencast.chooserCmd, std::move(input), [self](const ProcessResult& child) {
              if (self->done) {
                return;
              }
              if (child.commandNotFound()) {
                std::println(
                    stderr, "screencast: chooser command not found ({}); cancelling",
                    self->portal.config.screencast.chooserCmd
                );
                self->complete(chooserStatus(ChooserStatus::Cancelled));
                return;
              }
              if (!child.success()) {
                std::println(
                    stderr, "screencast: chooser exited unsuccessfully (status={}, signal={})", child.exitStatus,
                    child.termSignal
                );
                self->complete(chooserStatus(ChooserStatus::Cancelled));
                return;
              }

              auto outcome = parseChooserReply(
                  self->portal.wayland.outputs(), self->portal.wayland.toplevels(), child.output, self->policy
              );
              if (outcome.status != ChooserStatus::Selected) {
                std::println(stderr, "screencast: chooser returned no valid selections: {}", firstLine(child.output));
              }
              self->complete(std::move(outcome));
            }
        );
      }

      void cancel() override {
        if (done) {
          return;
        }
        done = true;
        callback = nullptr;
        if (auto running = std::move(process)) {
          running->terminate();
        }
      }

      void complete(ChooserOutcome outcome) {
        if (done) {
          return;
        }
        done = true;
        process.reset();
        auto cb = std::move(callback);
        if (cb) {
          cb(std::move(outcome));
        }
      }
    };

    struct PrepareStreamsOperation : public CancellableOperation,
                                     public std::enable_shared_from_this<PrepareStreamsOperation> {
      Impl& portal;
      std::shared_ptr<Session> session;
      StreamPrepareCallback callback;
      std::vector<PendingCapture> pending;
      CaptureCursorMode captureCursorMode = CaptureCursorMode::Hidden;
      int timeoutTimer = 0;
      int readinessTimer = 0;
      bool done = false;

      PrepareStreamsOperation(Impl& portal, std::shared_ptr<Session> session, StreamPrepareCallback callback)
          : portal(portal), session(std::move(session)), callback(std::move(callback)) {}

      ~PrepareStreamsOperation() override { cancel(); }

      void start(std::vector<Session::Selection> selections, Session::DynamicMode mode) {
        if (!session || session->closed() || selections.empty()) {
          fail();
          return;
        }
        if (mode == Session::DynamicMode::Static) {
          session->setSelections(selections);
        } else if (session->selections().empty()) {
          session->setSelections({selections.front()});
        }

        captureCursorMode = CaptureCursorMode::Hidden;
        if (session->cursorMode() == kCursorEmbedded) {
          captureCursorMode = CaptureCursorMode::Embedded;
        } else if (session->cursorMode() == kCursorMetadata) {
          if (portal.pipewire.supportsCursorMetadata()) {
            captureCursorMode = CaptureCursorMode::Metadata;
          } else {
            // Do not silently burn the cursor into the image when the caller
            // requested a separate metadata stream. Hidden is the only
            // degradation that keeps the captured pixels cursor-free.
            std::println(stderr, "screencast: PipeWire 1.4.8 is required for cursor metadata; hiding cursor");
          }
        }

        pending.clear();
        pending.reserve(selections.size());
        std::weak_ptr<PrepareStreamsOperation> weakSelf = shared_from_this();

        for (const Session::Selection& selection : selections) {
          const size_t index = pending.size();
          pending.push_back(PendingCapture{selection, nullptr, {}, false, mode});
          ConstraintsCallback onConstraints = [weakSelf, index](const CaptureConstraints& constraints) {
            if (auto self = weakSelf.lock(); self && !self->done) {
              self->constraintsReady(index, constraints);
            }
          };

          if (selection.region) {
            pending[index].capture = portal.wayland.createOutputRegionCapture(
                selection.output, *selection.region, captureCursorMode, std::move(onConstraints)
            );
          } else if (selection.kind == Session::SourceKind::Monitor) {
            pending[index].capture =
                portal.wayland.createOutputCapture(selection.output, captureCursorMode, std::move(onConstraints));
          } else {
            pending[index].capture =
                portal.wayland.createToplevelCapture(selection.identifier, captureCursorMode, std::move(onConstraints));
          }

          if (!pending[index].capture) {
            std::println(
                stderr, "screencast: unable to create capture for {}",
                selection.kind == Session::SourceKind::Monitor ? selection.output.c_str() : selection.identifier.c_str()
            );
            fail();
            return;
          }

          pending[index].capture->stoppedCb = [weakSelf] {
            if (auto self = weakSelf.lock(); self && !self->done) {
              self->fail();
            }
          };
        }

        // Setup timeout starts here when stream creation begins, never while the user is choosing.
        timeoutTimer = portal.loop.addTimer(kStreamSetupTimeoutMs, [weakSelf] {
          if (auto self = weakSelf.lock(); self && !self->done) {
            self->timeoutTimer = 0;
            std::println(stderr, "screencast: timed out waiting for capture setup");
            self->fail();
          }
        });
        if (timeoutTimer == 0) {
          fail();
          return;
        }
        maybeCompleteCaptures();
      }

      void constraintsReady(size_t index, const CaptureConstraints& constraints) {
        if (done || index >= pending.size()) {
          return;
        }
        pending[index].constraints = constraints;
        pending[index].hasConstraints = true;
        maybeCompleteCaptures();
      }

      void maybeCompleteCaptures() {
        if (done || pending.empty()) {
          return;
        }
        for (const PendingCapture& item : pending) {
          if (!item.capture || !item.hasConstraints) {
            return;
          }
        }

        const uint32_t maxFps = static_cast<uint32_t>(std::max(0, portal.config.screencast.maxFps));
        std::weak_ptr<PrepareStreamsOperation> weakOp = shared_from_this();
        std::weak_ptr<Session> weakSession = session;
        Loop* loopPtr = &portal.loop;

        for (PendingCapture& item : pending) {
          const uint32_t width = item.constraints.bufferWidth;
          const uint32_t height = item.constraints.bufferHeight;
          if (width == 0 || height == 0) {
            std::println(stderr, "screencast: capture reported empty buffer size");
            fail();
            return;
          }

          auto stream =
              portal.pipewire.createStream(width, height, item.constraints, maxFps, item.capture->hasCursorMetadata());
          if (!stream) {
            std::println(stderr, "screencast: unable to create PipeWire stream");
            fail();
            return;
          }
          stream->onStateChanged = [weakOp] {
            if (auto operation = weakOp.lock()) {
              operation->scheduleReadinessCheck();
            }
          };

          // Clear setup callbacks before transfer so the live Session owns capture callbacks.
          item.capture->constraintsCb = nullptr;
          item.capture->stoppedCb = nullptr;

          // Bind failure teardown to this exact Session instance via weak_ptr (never by path),
          // and defer teardown outside the Wayland/PipeWire callback stack.
          auto streamClosedHandler = [loopPtr, weakSession] {
            loopPtr->addTimer(0, [weakSession] {
              if (const auto live = weakSession.lock(); live && !live->closed()) {
                live->closeByBackend();
              }
            });
          };

          if (!session->addStream(
                  portal.loop, portal.wayland, std::move(item.capture), std::move(stream), item.constraints,
                  item.selection, captureCursorMode, maxFps, item.dynamicMode, std::move(streamClosedHandler)
              )) {
            fail();
            return;
          }
        }

        pending.clear();
        completeStreams();
      }

      void scheduleReadinessCheck() {
        if (done || readinessTimer != 0) {
          return;
        }
        // Stream destruction must happen after the PipeWire state callback returns.
        std::weak_ptr<PrepareStreamsOperation> weak = shared_from_this();
        readinessTimer = portal.loop.addTimer(0, [weak] {
          if (auto operation = weak.lock()) {
            operation->readinessTimer = 0;
            operation->completeStreams();
          }
        });
      }

      void completeStreams() {
        if (done) {
          return;
        }
        // Check failure before readiness so a failed or closed session never succeeds.
        if (!session || session->streamsFailed()) {
          fail();
          return;
        }
        if (!session->streamsReady()) {
          return;
        }
        // Transfer post-Start PipeWire stream error supervision to the live Session.
        session->superviseStreams(portal.loop);
        finish(StreamPrepareStatus::Ready);
      }

      void clearTimers() {
        if (readinessTimer != 0) {
          const int timer = readinessTimer;
          readinessTimer = 0;
          portal.loop.removeTimer(timer);
        }
        if (timeoutTimer != 0) {
          const int timer = timeoutTimer;
          timeoutTimer = 0;
          portal.loop.removeTimer(timer);
        }
      }

      void fail() {
        if (done) {
          return;
        }
        if (session) {
          session->clearStreams();
        }
        finish(StreamPrepareStatus::Failed);
      }

      void finish(StreamPrepareStatus status) {
        if (done) {
          return;
        }
        done = true;
        clearTimers();
        pending.clear();
        auto cb = std::move(callback);
        if (cb) {
          cb(status);
        }
      }

      void cancel() override {
        if (done) {
          return;
        }
        done = true;
        clearTimers();
        callback = nullptr;
        pending.clear();
        if (session) {
          session->clearStreams();
        }
      }
    };

    Loop& loop;
    sdbus::IConnection& connection;
    sdbus::IObject& object;
    DesktopSessions& sessions;
    Config config;
    WaylandContext& wayland;
    PipeWireContext& pipewire;
    uint64_t observerId = 0;
    std::vector<int> deferredTimers;
    std::map<std::string, DynamicGrant> dynamicGrants;
    ScreenCastCommand screenCastCommand;
    std::optional<Session::Selection> manualTarget;
    std::optional<std::string> focusedWindow;
    std::optional<std::string> focusedOutput;
    std::function<void(bool)> activeChangedHandler;
    bool reportedActive = false;

    static constexpr auto kDynamicGrantLifetime = std::chrono::seconds(2);

    Impl(
        Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions, Config config,
        WaylandContext& wayland, PipeWireContext& pipewire
    )
        : loop(loop), connection(connection), object(object), sessions(sessions), config(std::move(config)),
          wayland(wayland), pipewire(pipewire) {
      observerId = sessions.addObserver({
          .onSessionClosing =
              [this](const std::shared_ptr<Session>& session) {
                const auto operations = inflight;
                for (const auto& operation : operations) {
                  if (operation->session == session) {
                    operation->cancel();
                  }
                }
              },
          .onSessionErased = [this] { reportActive(); },
          .onFrontendChanged = [this](uint64_t) { dynamicGrants.clear(); },
          .onBusNameVanished = {},
      });

      object
          .addVTable(
              sdbus::registerMethod("CreateSession")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    (void)options;
                    this->sessions.frontend().require("screen casts");
                    createSession(std::move(result), std::string(handle), std::string(sessionHandle), appId);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerMethod("SelectSources")
                  .implementedAs([this](
                                     PortalResponse&& result, const sdbus::ObjectPath& handle,
                                     const sdbus::ObjectPath& sessionHandle, const std::string& appId,
                                     const PortalResults& options
                                 ) {
                    this->sessions.frontend().require("screen casts");
                    selectSources(std::move(result), std::string(handle), std::string(sessionHandle), appId, options);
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
                    (void)options;
                    this->sessions.frontend().require("screen casts");
                    start(std::move(result), std::string(handle), std::string(sessionHandle), appId);
                  })
                  .withInputParamNames("handle", "session_handle", "app_id", "parent_window", "options")
                  .withOutputParamNames("response", "results"),
              sdbus::registerProperty("AvailableSourceTypes").withGetter([] { return kAvailableSourceTypes; }),
              sdbus::registerProperty("AvailableCursorModes").withGetter([] { return kAvailableCursorModes; }),
              sdbus::registerProperty("version").withGetter([] { return uint32_t{4}; })
          )
          .forInterface(kInterface);
    }

    ~Impl() {
      if (observerId != 0) {
        sessions.removeObserver(observerId);
        observerId = 0;
      }
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->cancel();
      }
      inflight.clear();
      for (const int timer : deferredTimers) {
        loop.removeTimer(timer);
      }
      deferredTimers.clear();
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

    void reportActive(bool force = false) {
      const bool active = sessions.anyOf(SessionOwnerKind::ScreenCast, [](const Session& session) {
        return session.hasDynamicStreams();
      });
      if (!force && active == reportedActive) {
        return;
      }
      reportedActive = active;
      if (activeChangedHandler) {
        activeChangedHandler(active);
      }
    }

    std::shared_ptr<CancellableOperation> chooseSources(const ChooserPolicy& policy, ChooserCallback callback) {
      auto op = std::make_shared<ChooseOperation>(*this, policy, std::move(callback));
      op->start();
      return op;
    }

    std::shared_ptr<CancellableOperation> prepareStreams(
        const std::shared_ptr<Session>& session, std::vector<Session::Selection> selections, Session::DynamicMode mode,
        StreamPrepareCallback callback
    ) {
      auto op = std::make_shared<PrepareStreamsOperation>(*this, session, std::move(callback));
      op->start(std::move(selections), mode);
      return op;
    }

    void createSession(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId
    ) {
      auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
      // Reject collisions instead of closing an existing live session.
      auto session = sessions.create(SessionOwnerKind::ScreenCast, sessionPath, appId);
      if (!session) {
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      result.returnResults(uint32_t{0}, PortalResults{});
      defer([request = std::move(request)] mutable { request.reset(); });
    }

    bool selectRemoteDesktopSources(const std::shared_ptr<Session>& session, const PortalResults& options) const {
      if (session->sourcesSelected() || session->selectionsFrozen()) {
        return false;
      }

      std::optional<uint32_t> rawTypes;
      std::optional<bool> multipleOpt;
      std::optional<uint32_t> cursorModeOpt;
      std::optional<uint32_t> persistModeOpt;
      if (!strictOptionValue(options, "types", rawTypes)
          || !strictOptionValue(options, "multiple", multipleOpt)
          || !strictOptionValue(options, "cursor_mode", cursorModeOpt)
          || !strictOptionValue(options, "persist_mode", persistModeOpt)) {
        return false;
      }

      // Separate source persistence or restore data is not allowed on combined RemoteDesktop sessions.
      if (options.contains("restore_data") || persistModeOpt.value_or(0) != 0) {
        return false;
      }

      // Require monitor bit (default monitor), reject window-only/virtual-only/zero/unknown bits,
      // and clamp to the monitor bit before calling Session::setSelectionOptions.
      const uint32_t types = rawTypes.value_or(kSourceMonitor);
      if ((types & ~kKnownSourceTypes) != 0 || (types & kSourceMonitor) == 0) {
        return false;
      }

      const uint32_t cursorMode = cursorModeOpt.value_or(kCursorHidden);
      if (cursorMode != kCursorHidden && cursorMode != kCursorEmbedded && cursorMode != kCursorMetadata) {
        return false;
      }

      session->setSelectionOptions(kSourceMonitor, multipleOpt.value_or(false), cursorMode, 0, {}, false);
      return true;
    }

    void selectSources(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId,
        const PortalResults& options
    ) {
      auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
      const auto session = sessions.findAnyOwner(sessionPath, appId);
      if (!session) {
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      if (session->ownerKind() == SessionOwnerKind::RemoteDesktop) {
        const uint32_t status = selectRemoteDesktopSources(session, options) ? 0U : 2U;
        result.returnResults(status, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      const uint32_t types = optionValue<uint32_t>(options, "types").value_or(kSourceMonitor);
      const bool multiple = optionValue<bool>(options, "multiple").value_or(false);
      const uint32_t cursorMode = optionValue<uint32_t>(options, "cursor_mode").value_or(kCursorHidden);
      if (cursorMode != kCursorHidden && cursorMode != kCursorEmbedded && cursorMode != kCursorMetadata) {
        std::println(stderr, "screencast: unsupported cursor mode {}", cursorMode);
        session->closeByBackend();
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }
      const uint32_t persistMode = optionValue<uint32_t>(options, "persist_mode").value_or(0);
      auto restore = parseRestoreData(options);
      session->setSelectionOptions(
          types, multiple, cursorMode, persistMode, std::move(restore.selections), restore.dynamic
      );

      result.returnResults(uint32_t{0}, PortalResults{});
      defer([request = std::move(request)] mutable { request.reset(); });
    }

    struct StartOperation : public std::enable_shared_from_this<StartOperation> {
      Impl& portal;
      PortalResponse result;
      std::shared_ptr<Request> request;
      std::shared_ptr<CancellableOperation> activeOp;
      std::shared_ptr<Session> session;
      bool done = false;
      std::optional<Session::DynamicMode> waitingMode;
      std::optional<Session::DynamicMode> requestedDynamicMode;
      uint64_t screenCastSerial = 0;

      StartOperation(Impl& portal, PortalResponse&& result, std::shared_ptr<Session> session)
          : portal(portal), result(std::move(result)), session(std::move(session)) {}

      void start(const std::string& handle) {
        attachRequest(handle);
        const auto restored = resolveRestoreSelections(
            portal.wayland, session->restoreSelections(), session->multiple(), session->sourceTypes()
        );
        if (!restored.empty()) {
          startCaptures({restored, session->restoreDynamic()});
          return;
        }
        if (const auto mode = joinDynamicMode()) {
          startDynamic(std::nullopt, *mode);
          return;
        }
        runChooser();
      }

      // Only the short handoff after a changeable share joins it without a chooser. A concurrent share from the
      // same application, such as a second OBS source, is an independent request and always prompts.
      std::optional<Session::DynamicMode> joinDynamicMode() const {
        if (session->appId().empty()) {
          return std::nullopt;
        }
        if (const auto mode = portal.recentDynamicMode(session->appId())) {
          return mode;
        }
        const auto operation = std::ranges::find_if(portal.inflight, [this](const auto& candidate) {
          return candidate.get() != this
              && candidate->requestedDynamicMode.has_value()
              && candidate->session->appId() == session->appId();
        });
        return operation == portal.inflight.end() ? std::nullopt : (*operation)->requestedDynamicMode;
      }

      void attachRequest(const std::string& handle) {
        std::weak_ptr<StartOperation> weak = shared_from_this();
        request = std::make_shared<Request>(portal.connection, portal.sessions.frontend(), handle, [weak] {
          if (auto op = weak.lock()) {
            op->cancel();
          }
        });
      }

      void deferRequestDestroy() {
        if (!request) {
          return;
        }
        portal.defer([doomed = std::move(request)] mutable { doomed.reset(); });
      }

      void finish(uint32_t response, const PortalResults& results = {}) {
        if (done) {
          return;
        }
        done = true;
        if (auto op = std::move(activeOp)) {
          op->cancel();
        }
        if (response != 0 && session) {
          session->clearStreams();
        }
        result.returnResults(response, results);
        deferRequestDestroy();
        // Prevent erase from destroying `this` while we're in finish().
        auto prevent = shared_from_this();
        portal.inflight.erase(prevent);
      }

      void cancel() {
        if (done) {
          return;
        }
        if (auto op = std::move(activeOp)) {
          op->cancel();
        }
        if (session) {
          session->clearStreams();
        }
        finish(1, {});
      }

      void runChooser() {
        const ChooserPolicy policy{
            .sourceTypes = session->sourceTypes(),
            .multiple = session->multiple(),
            .allowRegion = true,
            .allowDynamic = true,
            .strictValidation = false,
        };
        auto self = shared_from_this();
        auto op = portal.chooseSources(policy, [self](ChooserOutcome outcome) {
          if (self->done) {
            return;
          }
          self->activeOp.reset();
          if (outcome.status != ChooserStatus::Selected || outcome.selections.empty()) {
            self->finish(1, {});
            return;
          }
          self->startCaptures({std::move(outcome.selections), outcome.dynamic});
        });
        if (!done) {
          activeOp = std::move(op);
        }
      }

      // Fixed unless the user opted this lone source into target-changing actions; only those shares follow and
      // update Umbriel's shared dynamic target.
      void startCaptures(SelectionRequest request) {
        auto& selections = request.selections;
        if (selections.empty()) {
          finish(1, {});
          return;
        }
        if (!session->multiple() && selections.size() > 1) {
          selections.resize(1);
        }
        if (request.dynamic && selections.size() == 1) {
          startDynamic(std::move(selections.front()), Session::DynamicMode::Manual);
          return;
        }
        startResolvedCaptures(std::move(selections), Session::DynamicMode::Static);
      }

      void startDynamic(std::optional<Session::Selection> initial, Session::DynamicMode mode) {
        requestedDynamicMode = mode;
        std::optional<Session::Selection> target;
        if (initial) {
          session->setSelections({*initial});
          target = *initial;
          if (mode == Session::DynamicMode::Manual) {
            portal.manualTarget = target;
          }
        } else {
          target = portal.targetForMode(mode);
          if (target) {
            session->setSelections({*target});
          }
        }
        if (target) {
          startResolvedCaptures({std::move(*target)}, mode);
          return;
        }
        waitingMode = mode;
        screenCastSerial = portal.screenCastCommand.serial;
      }

      void startResolvedCaptures(std::vector<Session::Selection> selections, Session::DynamicMode mode) {
        if (selections.empty()) {
          finish(2, {});
          return;
        }
        auto self = shared_from_this();
        auto op = portal.prepareStreams(session, std::move(selections), mode, [self](StreamPrepareStatus status) {
          if (self->done) {
            return;
          }
          self->activeOp.reset();
          if (status != StreamPrepareStatus::Ready) {
            self->finish(2, {});
            return;
          }
          self->portal.reportActive();
          self->finish(0, self->buildResults());
        });
        if (!done) {
          activeOp = std::move(op);
        }
      }

      void screenCastCommandChanged(const ScreenCastCommand& command) {
        if (done || !waitingMode || command.serial <= screenCastSerial) {
          return;
        }
        screenCastSerial = command.serial;
        if (command.kind == ScreenCastCommand::Kind::Clear) {
          waitingMode = Session::DynamicMode::Manual;
          return;
        }
        if (command.kind == ScreenCastCommand::Kind::FollowStop) {
          waitingMode = Session::DynamicMode::Manual;
          return;
        }
        const Session::DynamicMode mode = command.kind == ScreenCastCommand::Kind::FollowWindow
            ? Session::DynamicMode::FollowWindow
            : command.kind == ScreenCastCommand::Kind::FollowOutput ? Session::DynamicMode::FollowOutput
                                                                    : Session::DynamicMode::Manual;
        const auto selection = portal.targetForMode(mode);
        if (!selection) {
          waitingMode = mode;
          return;
        }
        waitingMode.reset();
        startResolvedCaptures({*selection}, mode);
      }

      void followTargetChanged(Session::DynamicMode mode, const std::optional<Session::Selection>& target) {
        if (done || waitingMode != mode || !target) {
          return;
        }
        waitingMode.reset();
        startResolvedCaptures({*target}, mode);
      }

      PortalResults buildResults() {
        PortalResults results;
        results.emplace("streams", sdbus::Variant{ScreenCastPortal::encodeStreams(*session)});

        // Restore data records whole outputs, so a region share is never persisted: restoring it would share
        // the full output.
        const bool hasRegion = std::ranges::any_of(session->selections(), [](const Session::Selection& selection) {
          return selection.region.has_value();
        });
        if (session->persistMode() > 0 && !hasRegion) {
          const std::string token = makeUuid();
          results.emplace("persist_mode", sdbus::Variant{session->persistMode()});
          results.emplace("restore_data", session->restoreDataVariant(token));
        }
        if (session->hasDynamicStreams()) {
          if (const auto mode = session->dynamicMode()) {
            portal.rememberDynamicGrant(session->appId(), *mode);
          }
        }

        return results;
      }
    };

    std::set<std::shared_ptr<StartOperation>> inflight;

    void rememberDynamicGrant(const std::string& appId, Session::DynamicMode mode) {
      if (appId.empty() || mode == Session::DynamicMode::Static) {
        return;
      }
      dynamicGrants[appId] = DynamicGrant{screenCastCommand.serial, mode, std::chrono::steady_clock::now()};
    }

    std::optional<Session::DynamicMode> recentDynamicMode(const std::string& appId) {
      const auto grant = dynamicGrants.find(appId);
      if (grant == dynamicGrants.end()) {
        return std::nullopt;
      }
      const auto now = std::chrono::steady_clock::now();
      if (grant->second.serial != screenCastCommand.serial || now - grant->second.createdAt > kDynamicGrantLifetime) {
        dynamicGrants.erase(grant);
        return std::nullopt;
      }
      return grant->second.mode;
    }

    std::optional<Session::Selection> targetForMode(Session::DynamicMode mode) const {
      if (mode == Session::DynamicMode::Manual) {
        return manualTarget;
      }
      if (mode == Session::DynamicMode::FollowWindow && focusedWindow) {
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, *focusedWindow)) {
          return selectionForToplevel(*toplevel);
        }
      }
      if (mode == Session::DynamicMode::FollowOutput && focusedOutput) {
        if (const OutputInfo* output = findOutput(wayland, *focusedOutput)) {
          return selectionForOutput(*output);
        }
      }
      return std::nullopt;
    }

    void setScreenCastCommand(const ScreenCastCommand& command) {
      if (command.serial <= screenCastCommand.serial) {
        return;
      }
      screenCastCommand = command;

      Session::DynamicMode mode = Session::DynamicMode::Manual;
      std::optional<Session::Selection> selection;
      if (command.kind == ScreenCastCommand::Kind::Window) {
        if (const ToplevelInfo* toplevel = findToplevelByIdentifier(wayland, command.value)) {
          selection = selectionForToplevel(*toplevel);
        }
        manualTarget = selection;
      } else if (command.kind == ScreenCastCommand::Kind::Output) {
        if (const OutputInfo* output = findOutput(wayland, command.value)) {
          selection = selectionForOutput(*output);
        }
        manualTarget = selection;
      } else if (command.kind == ScreenCastCommand::Kind::FollowWindow) {
        mode = Session::DynamicMode::FollowWindow;
        selection = targetForMode(mode);
      } else if (command.kind == ScreenCastCommand::Kind::FollowOutput) {
        mode = Session::DynamicMode::FollowOutput;
        selection = targetForMode(mode);
      } else if (command.kind == ScreenCastCommand::Kind::Clear) {
        manualTarget.reset();
      } else if (command.kind == ScreenCastCommand::Kind::FollowStop) {
        bool updatedManual = false;
        sessions.forEach(SessionOwnerKind::ScreenCast, [&](const std::shared_ptr<Session>& session) {
          if (updatedManual) {
            return;
          }
          const auto currentMode = session->dynamicMode();
          if (currentMode == Session::DynamicMode::FollowWindow || currentMode == Session::DynamicMode::FollowOutput) {
            manualTarget = targetForMode(*currentMode);
            updatedManual = true;
          }
        });
      }

      sessions.forEach(SessionOwnerKind::ScreenCast, [&](const std::shared_ptr<Session>& session) {
        if (command.kind == ScreenCastCommand::Kind::FollowStop) {
          session->setDynamicMode(Session::DynamicMode::Manual);
          if (session->hasDynamicStreams()) {
            rememberDynamicGrant(session->appId(), Session::DynamicMode::Manual);
          }
          return;
        }
        session->setDynamicMode(mode);
        session->setDynamicTarget(selection);
        if (selection && session->hasDynamicStreams()) {
          rememberDynamicGrant(session->appId(), mode);
        }
      });
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->screenCastCommandChanged(command);
      }
    }

    void setFocusedWindow(const std::optional<std::string>& identifier) {
      if (focusedWindow == identifier) {
        return;
      }
      focusedWindow = identifier;
      const auto target = targetForMode(Session::DynamicMode::FollowWindow);
      sessions.forEach(SessionOwnerKind::ScreenCast, [&](const std::shared_ptr<Session>& session) {
        session->setFollowTarget(Session::DynamicMode::FollowWindow, target);
      });
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->followTargetChanged(Session::DynamicMode::FollowWindow, target);
      }
    }

    void setFocusedOutput(const std::optional<std::string>& output) {
      if (focusedOutput == output) {
        return;
      }
      focusedOutput = output;
      const auto target = targetForMode(Session::DynamicMode::FollowOutput);
      sessions.forEach(SessionOwnerKind::ScreenCast, [&](const std::shared_ptr<Session>& session) {
        session->setFollowTarget(Session::DynamicMode::FollowOutput, target);
      });
      const auto operations = inflight;
      for (const auto& operation : operations) {
        operation->followTargetChanged(Session::DynamicMode::FollowOutput, target);
      }
    }

    void start(
        PortalResponse&& result, const std::string& handle, const std::string& sessionPath, const std::string& appId
    ) {
      // Only ScreenCast-owned sessions can be started through ScreenCast.Start.
      const auto session = sessions.find(sessionPath, appId, SessionOwnerKind::ScreenCast);
      if (!session) {
        auto request = std::make_shared<Request>(connection, sessions.frontend(), handle, [] {});
        result.returnResults(uint32_t{2}, PortalResults{});
        defer([request = std::move(request)] mutable { request.reset(); });
        return;
      }

      auto op = std::make_shared<StartOperation>(*this, std::move(result), session);
      inflight.insert(op);
      op->start(handle);
    }
  };

  ScreenCastPortal::ScreenCastPortal(
      Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object, DesktopSessions& sessions,
      const Config& config, WaylandContext& wayland, PipeWireContext& pipewire
  )
      : m_impl(std::make_unique<Impl>(loop, connection, object, sessions, config, wayland, pipewire)) {}

  ScreenCastPortal::~ScreenCastPortal() = default;

  std::shared_ptr<CancellableOperation>
  ScreenCastPortal::chooseSources(const ChooserPolicy& policy, ChooserCallback callback) {
    return m_impl->chooseSources(policy, std::move(callback));
  }

  std::shared_ptr<CancellableOperation> ScreenCastPortal::prepareStreams(
      const std::shared_ptr<Session>& session, std::vector<Session::Selection> selections, Session::DynamicMode mode,
      StreamPrepareCallback callback
  ) {
    return m_impl->prepareStreams(session, std::move(selections), mode, std::move(callback));
  }

  std::vector<ScreenCastPortal::EncodedStream> ScreenCastPortal::encodeStreams(const Session& session) {
    std::vector<EncodedStream> streams;
    for (const Session::StreamResult& stream : session.streamResults()) {
      PortalResults properties;
      properties.emplace("size", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{stream.width, stream.height}});
      properties.emplace("source_type", sdbus::Variant{stream.sourceType});
      if (stream.sourceType == kSourceMonitor) {
        properties.emplace("position", sdbus::Variant{sdbus::Struct<int32_t, int32_t>{stream.x, stream.y}});
      }
      if (!stream.mappingId.empty()) {
        properties.emplace("mapping_id", sdbus::Variant{stream.mappingId});
      }
      streams.emplace_back(stream.nodeId, std::move(properties));
    }
    return streams;
  }

  void ScreenCastPortal::onConfigChanged(const Config&, const Config& newCfg) { m_impl->config = newCfg; }

  void ScreenCastPortal::onScreenCastCommand(const ScreenCastCommand& command) {
    m_impl->setScreenCastCommand(command);
  }

  void ScreenCastPortal::onFocusedWindowChanged(const std::optional<std::string>& identifier) {
    m_impl->setFocusedWindow(identifier);
  }

  void ScreenCastPortal::onFocusedOutputChanged(const std::optional<std::string>& output) {
    m_impl->setFocusedOutput(output);
  }

  void ScreenCastPortal::setActiveChangedHandler(std::function<void(bool)> handler) {
    m_impl->activeChangedHandler = std::move(handler);
    m_impl->reportActive(true);
  }

} // namespace xdpu

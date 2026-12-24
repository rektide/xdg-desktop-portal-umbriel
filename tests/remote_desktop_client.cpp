// Drives the real RemoteDesktop and ScreenCast portal frontends together with
// a libei sender context. Stdin commands let an isolated compositor supply
// physical approval and emergency stop input.
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <libei.h>
#include <map>
#include <memory>
#include <poll.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace {
  constexpr char kRemoteDesktopInterface[] = "org.freedesktop.portal.RemoteDesktop";
  constexpr char kScreenCastInterface[] = "org.freedesktop.portal.ScreenCast";
  using Dict = std::map<std::string, sdbus::Variant>;
  using Stream = sdbus::Struct<uint32_t, Dict>;
  using SizeTuple = sdbus::Struct<int32_t, int32_t>;

  bool parseInt32(std::string_view token, int32_t& out) {
    if (token.empty()) {
      return false;
    }
    int base = 10;
    if (token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
      base = 16;
      token.remove_prefix(2);
    }
    int32_t value = 0;
    const auto* begin = token.data();
    const auto* end = token.data() + token.size();
    const auto result = std::from_chars(begin, end, value, base);
    if (result.ec != std::errc{} || result.ptr != end) {
      return false;
    }
    out = value;
    return true;
  }

  class Client {
  public:
    Client() {
      m_bus = sdbus::createSessionBusConnection();
      m_portal = sdbus::createProxy(
          *m_bus, sdbus::ServiceName{"org.freedesktop.portal.Desktop"},
          sdbus::ObjectPath{"/org/freedesktop/portal/desktop"}
      );
      sdbus::Variant version;
      m_portal->callMethod("Get")
          .onInterface("org.freedesktop.DBus.Properties")
          .withArguments(std::string(kRemoteDesktopInterface), std::string("version"))
          .storeResultsTo(version);
      sdbus::Variant devices;
      m_portal->callMethod("Get")
          .onInterface("org.freedesktop.DBus.Properties")
          .withArguments(std::string(kRemoteDesktopInterface), std::string("AvailableDeviceTypes"))
          .storeResultsTo(devices);
      const auto ver = version.get<uint32_t>();
      const auto dev = devices.get<uint32_t>();
      if (ver != 2 || dev != 3) {
        throw std::runtime_error("portal must advertise RemoteDesktop v2 with keyboard and pointer only");
      }
      std::println("properties version={} devices={}", ver, dev);

      std::string sender = m_bus->getUniqueName();
      if (!sender.empty() && sender.front() == ':') {
        sender.erase(0, 1);
      }
      std::ranges::replace(sender, '.', '_');
      m_requestPrefix = "/org/freedesktop/portal/desktop/request/" + sender + '/';
      createSession();
    }

    ~Client() { clearSender(); }
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void run() {
      const int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
      if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) != 0) {
        throw std::runtime_error("cannot make command input nonblocking");
      }
      while (!m_done) {
        while (m_bus->processPendingEvent()) {
        }
        drainEi();
        const auto busPoll = m_bus->getEventLoopPollData();
        std::array<pollfd, 3> fds{{
            {.fd = busPoll.fd, .events = static_cast<short>(busPoll.events), .revents = 0},
            {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0},
            {.fd = m_sender != nullptr ? ei_get_fd(m_sender) : -1, .events = POLLIN, .revents = 0},
        }};
        if (poll(fds.data(), fds.size(), 100) < 0 && errno != EINTR) {
          throw std::runtime_error("poll failed");
        }
        if ((fds[1].revents & POLLIN) != 0) {
          std::array<char, 2048> bytes{};
          const ssize_t count = read(STDIN_FILENO, bytes.data(), bytes.size());
          if (count > 0) {
            m_input.append(bytes.data(), static_cast<size_t>(count));
          } else if (count == 0) {
            m_done = true;
          }
          size_t newline = 0;
          while ((newline = m_input.find('\n')) != std::string::npos) {
            const std::string line = m_input.substr(0, newline);
            m_input.erase(0, newline + 1);
            command(line);
          }
        }
      }
    }

  private:
    void clearDevices() {
      if (m_keyboard != nullptr) {
        m_keyboard = ei_device_unref(m_keyboard);
      }
      if (m_pointerRel != nullptr) {
        m_pointerRel = ei_device_unref(m_pointerRel);
      }
      if (m_pointerAbs != nullptr) {
        m_pointerAbs = ei_device_unref(m_pointerAbs);
      }
      m_emulatingKeyboard = false;
    }

    void clearSender() {
      clearDevices();
      if (m_sender != nullptr) {
        m_sender = ei_unref(m_sender);
      }
    }

    void createSession() {
      const std::string sessionToken = "remote_desktop_test_" + std::to_string(++m_sessionSerial);
      request(
          "CreateSession",
          [&](const Dict& base, sdbus::ObjectPath& handle) {
            Dict options = base;
            options.emplace("session_handle_token", sdbus::Variant(sessionToken));
            m_portal->callMethod("CreateSession")
                .onInterface(kRemoteDesktopInterface)
                .withArguments(options)
                .storeResultsTo(handle);
          },
          [this](uint32_t status, const Dict& results) {
            if (status != 0) {
              return;
            }
            const auto& val = results.at("session_handle");
            if (val.containsValueOfType<sdbus::ObjectPath>()) {
              m_session = val.get<sdbus::ObjectPath>();
            } else {
              m_session = sdbus::ObjectPath{val.get<std::string>()};
            }
            m_sessionProxy =
                sdbus::createProxy(*m_bus, sdbus::ServiceName{"org.freedesktop.portal.Desktop"}, m_session);
            m_sessionProxy->uponSignal("Closed")
                .onInterface("org.freedesktop.portal.Session")
                .call([this](const Dict&) {
                  m_sessionOpen = false;
                  std::println("session-closed");
                });
            m_sessionOpen = true;
            std::println("ready session={}", m_session.c_str());
          }
      );
    }

    void request(
        const std::string& method, const std::function<void(const Dict&, sdbus::ObjectPath&)>& invoke,
        std::function<void(uint32_t, const Dict&)> onResponse = {}
    ) {
      const std::string token = "rd_request_" + std::to_string(++m_serial);
      const sdbus::ObjectPath expected{m_requestPrefix + token};
      auto proxy = sdbus::createProxy(*m_bus, sdbus::ServiceName{"org.freedesktop.portal.Desktop"}, expected);
      proxy->uponSignal("Response")
          .onInterface("org.freedesktop.portal.Request")
          .call([method, callback = std::move(onResponse)](uint32_t status, const Dict& results) {
            std::println("response {} status={}", method, status);
            if (callback) {
              callback(status, results);
            }
          });
      m_requests.push_back(std::move(proxy));
      const Dict options{{"handle_token", sdbus::Variant(token)}};
      sdbus::ObjectPath returned;
      invoke(options, returned);
      if (returned != expected) {
        throw std::runtime_error("frontend ignored request handle token");
      }
      std::println("requested {}", method);
    }

    void snapshotRegions(const std::string& label) {
      drainEi();
      size_t count = 0;
      if (m_pointerAbs != nullptr) {
        for (size_t index = 0; auto* region = ei_device_get_region(m_pointerAbs, index); ++index) {
          const char* mappingId = ei_region_get_mapping_id(region);
          std::println(
              "ei-region label={} x={} y={} width={} height={} scale={:.3f} mapping_id={}", label,
              ei_region_get_x(region), ei_region_get_y(region), ei_region_get_width(region),
              ei_region_get_height(region), ei_region_get_physical_scale(region), mappingId != nullptr ? mappingId : ""
          );
          ++count;
        }
      }
      std::println("ei-regions label={} count={}", label, count);
    }

    void command(const std::string& line) {
      std::istringstream input(line);
      std::string action;
      input >> action;
      if (action.empty()) {
        return;
      }

      if (action == "new-session") {
        if (m_sessionOpen && m_sessionProxy) {
          try {
            m_sessionProxy->callMethod("Close").onInterface("org.freedesktop.portal.Session");
          } catch (const sdbus::Error&) {
          }
        }
        m_sessionOpen = false;
        m_sessionProxy.reset();
        clearSender();
        m_requests.clear();
        createSession();
      } else if (action == "select-devices") {
        uint32_t types = 3;
        uint32_t persistMode = 0;
        input >> types >> persistMode;
        request("SelectDevices", [&](const Dict& base, sdbus::ObjectPath& handle) {
          Dict options = base;
          options.emplace("types", sdbus::Variant(types));
          options.emplace("persist_mode", sdbus::Variant(persistMode));
          if (!m_restoreToken.empty()) {
            options.emplace("restore_token", sdbus::Variant(m_restoreToken));
          }
          m_portal->callMethod("SelectDevices")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, options)
              .storeResultsTo(handle);
        });
      } else if (action == "select-sources") {
        uint32_t types = 1;
        uint32_t multiple = 0;
        input >> types >> multiple;
        request("SelectSources", [&](const Dict& base, sdbus::ObjectPath& handle) {
          Dict options = base;
          options.emplace("types", sdbus::Variant(types));
          options.emplace("multiple", sdbus::Variant(multiple != 0));
          m_portal->callMethod("SelectSources")
              .onInterface(kScreenCastInterface)
              .withArguments(m_session, options)
              .storeResultsTo(handle);
        });
      } else if (action == "start") {
        request(
            "Start",
            [&](const Dict& options, sdbus::ObjectPath& handle) {
              m_portal->callMethod("Start")
                  .onInterface(kRemoteDesktopInterface)
                  .withArguments(m_session, std::string{}, options)
                  .storeResultsTo(handle);
            },
            [this](uint32_t status, const Dict& results) {
              if (status != 0) {
                m_sessionOpen = false;
                return;
              }
              const uint32_t devices = results.contains("devices") ? results.at("devices").get<uint32_t>() : 0U;
              m_lastRestoreToken =
                  results.contains("restore_token") ? results.at("restore_token").get<std::string>() : std::string{};
              const bool clipboard =
                  results.contains("clipboard_enabled") && results.at("clipboard_enabled").get<bool>();
              std::vector<Stream> streams;
              if (results.contains("streams")) {
                streams = results.at("streams").get<std::vector<Stream>>();
              }
              std::println(
                  "started devices={} restore={} clipboard={} streams={}", devices,
                  m_lastRestoreToken.empty() ? 0U : 1U, clipboard ? 1U : 0U, streams.size()
              );
              for (const auto& stream : streams) {
                const uint32_t nodeId = stream.get<0>();
                const auto& props = stream.get<1>();
                const std::string mappingId =
                    props.contains("mapping_id") ? props.at("mapping_id").get<std::string>() : std::string{};
                int32_t width = 0;
                int32_t height = 0;
                if (props.contains("size")) {
                  const auto sz = props.at("size").get<SizeTuple>();
                  width = sz.get<0>();
                  height = sz.get<1>();
                }
                const uint32_t sourceType =
                    props.contains("source_type") ? props.at("source_type").get<uint32_t>() : 0U;
                std::println(
                    "stream node={} mapping_id={} width={} height={} source_type={}", nodeId, mappingId, width, height,
                    sourceType
                );
              }
            }
        );
      } else if (action == "open-pipewire") {
        sdbus::UnixFd fd;
        m_portal->callMethod("OpenPipeWireRemote")
            .onInterface(kScreenCastInterface)
            .withArguments(m_session, Dict{})
            .storeResultsTo(fd);
        std::println("pipewire-fd ok={}", fd.get() >= 0 ? 1U : 0U);
      } else if (action == "save-token") {
        std::string path;
        input >> path;
        if (path.empty() || m_lastRestoreToken.empty()) {
          throw std::runtime_error("save-token requires a path and an issued restore token");
        }
        std::ofstream file(path, std::ios::trunc);
        file << m_lastRestoreToken << '\n';
        file.close();
        if (!file) {
          throw std::runtime_error("cannot save restore token");
        }
        std::println("restore-token-saved");
      } else if (action == "load-token") {
        std::string path;
        input >> path;
        std::ifstream file(path);
        if (path.empty() || !std::getline(file, m_restoreToken) || m_restoreToken.empty()) {
          throw std::runtime_error("cannot load restore token");
        }
        std::println("restore-token-loaded");
      } else if (action == "forget-token") {
        m_restoreToken.clear();
        std::println("restore-token-forgotten");
      } else if (action == "notify-motion") {
        double dx = 0.0;
        double dy = 0.0;
        input >> dx >> dy;
        try {
          m_portal->callMethod("NotifyPointerMotion")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, dx, dy);
          std::println("notify-ok method=NotifyPointerMotion");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyPointerMotion name={}", err.getName().c_str());
        }
      } else if (action == "notify-motion-abs") {
        uint32_t stream = 0;
        double x = 0.0;
        double y = 0.0;
        input >> stream >> x >> y;
        try {
          m_portal->callMethod("NotifyPointerMotionAbsolute")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, stream, x, y);
          std::println("notify-ok method=NotifyPointerMotionAbsolute");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyPointerMotionAbsolute name={}", err.getName().c_str());
        }
      } else if (action == "notify-button") {
        int32_t button = 0;
        uint32_t state = 0;
        input >> button >> state;
        try {
          m_portal->callMethod("NotifyPointerButton")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, button, state);
          std::println("notify-ok method=NotifyPointerButton");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyPointerButton name={}", err.getName().c_str());
        }
      } else if (action == "notify-axis") {
        double dx = 0.0;
        double dy = 0.0;
        uint32_t finish = 0;
        input >> dx >> dy >> finish;
        Dict options;
        if (finish != 0) {
          options.emplace("finish", sdbus::Variant(true));
        }
        try {
          m_portal->callMethod("NotifyPointerAxis")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, options, dx, dy);
          std::println("notify-ok method=NotifyPointerAxis");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyPointerAxis name={}", err.getName().c_str());
        }
      } else if (action == "notify-axis-discrete") {
        uint32_t axis = 0;
        int32_t steps = 0;
        input >> axis >> steps;
        try {
          m_portal->callMethod("NotifyPointerAxisDiscrete")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, axis, steps);
          std::println("notify-ok method=NotifyPointerAxisDiscrete");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyPointerAxisDiscrete name={}", err.getName().c_str());
        }
      } else if (action == "notify-keycode") {
        int32_t keycode = 0;
        uint32_t state = 0;
        input >> keycode >> state;
        try {
          m_portal->callMethod("NotifyKeyboardKeycode")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, keycode, state);
          std::println("notify-ok method=NotifyKeyboardKeycode");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyKeyboardKeycode name={}", err.getName().c_str());
        }
      } else if (action == "notify-keysym") {
        std::string symToken;
        uint32_t state = 0;
        input >> symToken >> state;
        int32_t keysym = 0;
        if (!parseInt32(symToken, keysym)) {
          throw std::runtime_error("invalid keysym token: " + symToken);
        }
        try {
          m_portal->callMethod("NotifyKeyboardKeysym")
              .onInterface(kRemoteDesktopInterface)
              .withArguments(m_session, Dict{}, keysym, state);
          std::println("notify-ok method=NotifyKeyboardKeysym");
        } catch (const sdbus::Error& err) {
          std::println("notify-error method=NotifyKeyboardKeysym name={}", err.getName().c_str());
        }
      } else if (action == "connect") {
        sdbus::UnixFd fd;
        m_portal->callMethod("ConnectToEIS")
            .onInterface(kRemoteDesktopInterface)
            .withArguments(m_session, Dict{})
            .storeResultsTo(fd);
        clearSender();
        m_sender = ei_new_sender(nullptr);
        ei_configure_name(m_sender, "Umbriel portal remote desktop test");
        const int ownedFd = dup(fd.get());
        if (ownedFd < 0 || ei_setup_backend_fd(m_sender, ownedFd) != 0) {
          if (ownedFd >= 0) {
            close(ownedFd);
          }
          clearSender();
          throw std::runtime_error("EI fd setup failed");
        }
        std::println("eis-connected-fd");
      } else if (action == "regions") {
        std::string label;
        if (!(input >> label)) {
          throw std::runtime_error("regions requires a label");
        }
        snapshotRegions(label);
      } else if (action == "ei-key") {
        uint32_t code = 0;
        int pressed = 0;
        input >> code >> pressed;
        if (m_keyboard == nullptr || m_sender == nullptr) {
          throw std::runtime_error("ei-key without keyboard device");
        }
        if (!m_emulatingKeyboard) {
          ei_device_start_emulating(m_keyboard, ++m_sequence);
          m_emulatingKeyboard = true;
        }
        ei_device_keyboard_key(m_keyboard, code, pressed != 0);
        ei_device_frame(m_keyboard, ei_now(m_sender));
        std::println("ei-key-sent code={} pressed={}", code, pressed);
      } else if (action == "ei-motion") {
        double dx = 0.0;
        double dy = 0.0;
        input >> dx >> dy;
        if (m_pointerRel == nullptr || m_sender == nullptr) {
          throw std::runtime_error("ei-motion without relative pointer device");
        }
        ei_device_start_emulating(m_pointerRel, ++m_sequence);
        ei_device_pointer_motion(m_pointerRel, dx, dy);
        ei_device_frame(m_pointerRel, ei_now(m_sender));
        ei_device_stop_emulating(m_pointerRel);
        std::println("ei-motion-sent");
      } else if (action == "ei-motion-abs") {
        double x = 0.0;
        double y = 0.0;
        input >> x >> y;
        if (m_pointerAbs == nullptr || m_sender == nullptr) {
          throw std::runtime_error("ei-motion-abs without absolute pointer device");
        }
        ei_device_start_emulating(m_pointerAbs, ++m_sequence);
        ei_device_pointer_motion_absolute(m_pointerAbs, x, y);
        ei_device_frame(m_pointerAbs, ei_now(m_sender));
        ei_device_stop_emulating(m_pointerAbs);
        std::println("ei-motion-abs-sent");
      } else if (action == "ei-button") {
        uint32_t code = 0;
        int pressed = 0;
        input >> code >> pressed;
        ei_device* dev = m_pointerRel != nullptr ? m_pointerRel : m_pointerAbs;
        if (dev == nullptr || m_sender == nullptr) {
          throw std::runtime_error("ei-button without pointer device");
        }
        ei_device_start_emulating(dev, ++m_sequence);
        ei_device_button_button(dev, code, pressed != 0);
        ei_device_frame(dev, ei_now(m_sender));
        ei_device_stop_emulating(dev);
        std::println("ei-button-sent code={} pressed={}", code, pressed);
      } else if (action == "close") {
        if (m_sessionOpen && m_sessionProxy) {
          m_sessionProxy->callMethod("Close").onInterface("org.freedesktop.portal.Session");
          m_sessionOpen = false;
        }
        std::println("requested close");
      } else if (action == "quit") {
        m_done = true;
      } else {
        throw std::runtime_error("unknown command: " + line);
      }
    }

    void drainEi() {
      if (m_sender == nullptr) {
        return;
      }
      ei_dispatch(m_sender);
      while (auto* event = ei_get_event(m_sender)) {
        switch (ei_event_get_type(event)) {
        case EI_EVENT_CONNECT:
          std::println("ei-connected");
          break;
        case EI_EVENT_DISCONNECT:
          std::println("ei-disconnected");
          clearDevices();
          break;
        case EI_EVENT_SEAT_ADDED:
          ei_seat_bind_capabilities(
              ei_event_get_seat(event), EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_POINTER, EI_DEVICE_CAP_POINTER_ABSOLUTE,
              EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL, nullptr
          );
          break;
        case EI_EVENT_DEVICE_ADDED: {
          auto* device = ei_event_get_device(event);
          if (ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) {
            if (m_keyboard != nullptr) {
              ei_device_unref(m_keyboard);
            }
            m_keyboard = ei_device_ref(device);
          } else if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
            if (m_pointerAbs != nullptr) {
              ei_device_unref(m_pointerAbs);
            }
            m_pointerAbs = ei_device_ref(device);
          } else if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER)) {
            if (m_pointerRel != nullptr) {
              ei_device_unref(m_pointerRel);
            }
            m_pointerRel = ei_device_ref(device);
          }
          break;
        }
        case EI_EVENT_DEVICE_REMOVED: {
          auto* device = ei_event_get_device(event);
          if (device == m_keyboard) {
            m_keyboard = ei_device_unref(m_keyboard);
          } else if (device == m_pointerRel) {
            m_pointerRel = ei_device_unref(m_pointerRel);
          } else if (device == m_pointerAbs) {
            m_pointerAbs = ei_device_unref(m_pointerAbs);
          }
          break;
        }
        case EI_EVENT_DEVICE_RESUMED: {
          auto* device = ei_event_get_device(event);
          uint32_t caps = 0;
          if (ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) {
            caps |= 1U;
            std::println("ei-keyboard-ready");
          }
          if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER)) {
            caps |= 2U;
            std::println("ei-pointer-rel-ready");
          }
          if (ei_device_has_capability(device, EI_DEVICE_CAP_POINTER_ABSOLUTE)) {
            caps |= 4U;
            std::println("ei-pointer-abs-ready");
          }
          if (ei_device_has_capability(device, EI_DEVICE_CAP_BUTTON)) {
            caps |= 8U;
          }
          if (ei_device_has_capability(device, EI_DEVICE_CAP_SCROLL)) {
            caps |= 16U;
          }
          std::println("ei-device-ready caps={}", caps);
          break;
        }
        default:
          break;
        }
        ei_event_unref(event);
      }
    }

    std::unique_ptr<sdbus::IConnection> m_bus;
    std::unique_ptr<sdbus::IProxy> m_portal;
    std::unique_ptr<sdbus::IProxy> m_sessionProxy;
    std::vector<std::unique_ptr<sdbus::IProxy>> m_requests;
    sdbus::ObjectPath m_session;
    std::string m_requestPrefix;
    std::string m_input;
    std::string m_restoreToken;
    std::string m_lastRestoreToken;
    uint32_t m_sessionSerial = 0;
    uint32_t m_serial = 0;
    uint32_t m_sequence = 0;
    bool m_sessionOpen = false;
    bool m_emulatingKeyboard = false;
    ei* m_sender = nullptr;
    ei_device* m_keyboard = nullptr;
    ei_device* m_pointerRel = nullptr;
    ei_device* m_pointerAbs = nullptr;
    bool m_done = false;
  };
} // namespace

int main() {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    Client client;
    client.run();
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "remote-desktop-test-client: {}", error.what());
    return 1;
  }
}

// Drives the real RemoteDesktop and ScreenCast portal frontends together with
// a libei sender context. Stdin commands let an isolated compositor supply
// physical approval and emergency stop input.
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <functional>
#include <libei.h>
#include <map>
#include <memory>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <print>
#include <sdbus-c++/sdbus-c++.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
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
    Client(bool dropEisBeforeHandshake, bool requireShmSeal)
        : m_dropEisBeforeHandshake(dropEisBeforeHandshake), m_requireShmSeal(requireShmSeal) {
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

    ~Client() {
      clearPipeWire();
      clearSender();
      if (m_pwInitialized) {
        pw_deinit();
      }
    }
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
        drainPipeWire();
        if (!m_pwError.empty()) {
          throw std::runtime_error(m_pwError);
        }
        if (m_done) {
          break;
        }
        if (m_waitingForClose && std::chrono::steady_clock::now() >= m_closeDeadline) {
          throw std::runtime_error("timed out waiting for Session.Closed after dropping EIS FD");
        }
        const auto busPoll = m_bus->getEventLoopPollData();
        std::array<pollfd, 4> fds{{
            {.fd = busPoll.fd, .events = static_cast<short>(busPoll.events), .revents = 0},
            {.fd = m_waitingForClose ? -1 : STDIN_FILENO, .events = POLLIN, .revents = 0},
            {.fd = m_sender != nullptr ? ei_get_fd(m_sender) : -1, .events = POLLIN, .revents = 0},
            {.fd = m_pwLoop != nullptr ? pw_loop_get_fd(m_pwLoop) : -1, .events = POLLIN, .revents = 0},
        }};
        if (poll(fds.data(), fds.size(), 100) < 0 && errno != EINTR) {
          throw std::runtime_error("poll failed");
        }
        if ((fds[3].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
          drainPipeWire();
          if (!m_pwError.empty()) {
            throw std::runtime_error(m_pwError);
          }
        }
        if (!m_waitingForClose && (fds[1].revents & POLLIN) != 0) {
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
      if (m_dropEisBeforeHandshake) {
        while (m_bus->processPendingEvent()) {
        }
        if (m_sessionClosedCount != 1U) {
          throw std::runtime_error("expected exactly one Session.Closed signal after dropping EIS FD");
        }
      }
    }

  private:
    void clearPipeWire() {
      if (m_pwStream != nullptr) {
        spa_hook_remove(&m_pwStreamListener);
        pw_stream_destroy(m_pwStream);
        m_pwStream = nullptr;
      }
      if (m_pwCore != nullptr) {
        pw_core_disconnect(m_pwCore);
        m_pwCore = nullptr;
      }
      if (m_pwContext != nullptr) {
        pw_context_destroy(m_pwContext);
        m_pwContext = nullptr;
      }
      if (m_pwLoop != nullptr) {
        pw_loop_leave(m_pwLoop);
        pw_loop_destroy(m_pwLoop);
        m_pwLoop = nullptr;
      }
      m_pwSourceNode = 0;
      m_pwRequireShmSeal = false;
      m_pwFrames = 0;
      m_pwLastWidth = 0;
      m_pwLastHeight = 0;
      m_pwLastPixels = {};
      m_pwInfo = {};
      m_pwError.clear();
    }

    static std::string spaDataTypeName(uint32_t type) {
      switch (type) {
      case SPA_DATA_MemFd:
        return "MemFd";
      case SPA_DATA_DmaBuf:
        return "DmaBuf";
      case SPA_DATA_MemPtr:
        return "MemPtr";
      case SPA_DATA_MemId:
        return "MemId";
      case SPA_DATA_Invalid:
        return "Invalid";
      default:
        return std::to_string(type);
      }
    }

    static std::string spaVideoFormatName(uint32_t format) {
      switch (format) {
      case SPA_VIDEO_FORMAT_BGRx:
        return "BGRx";
      case SPA_VIDEO_FORMAT_BGRA:
        return "BGRA";
      case SPA_VIDEO_FORMAT_RGBx:
        return "RGBx";
      case SPA_VIDEO_FORMAT_RGBA:
        return "RGBA";
      case SPA_VIDEO_FORMAT_xRGB:
        return "xRGB";
      case SPA_VIDEO_FORMAT_ARGB:
        return "ARGB";
      case SPA_VIDEO_FORMAT_xBGR:
        return "xBGR";
      case SPA_VIDEO_FORMAT_ABGR:
        return "ABGR";
      default:
        return std::to_string(format);
      }
    }

    void failPipeWire(std::string message) {
      if (m_pwError.empty()) {
        m_pwError = std::move(message);
      }
    }

    static void pwStateChanged(void* data, pw_stream_state, pw_stream_state state, const char* error) {
      auto& self = *static_cast<Client*>(data);
      std::println("pw-state {}", pw_stream_state_as_string(state));
      if (state == PW_STREAM_STATE_ERROR && self.m_sessionOpen) {
        self.failPipeWire(error != nullptr ? error : "PipeWire stream error");
      }
    }

    static void pwFormatChanged(void* data, uint32_t id, const spa_pod* param) {
      auto& self = *static_cast<Client*>(data);
      if (id != SPA_PARAM_Format || param == nullptr) {
        return;
      }
      if (spa_format_video_raw_parse(param, &self.m_pwInfo) < 0) {
        self.failPipeWire("cannot parse negotiated video format");
        return;
      }
      std::println(
          "pw-format width={} height={} format={}", self.m_pwInfo.size.width, self.m_pwInfo.size.height,
          spaVideoFormatName(self.m_pwInfo.format)
      );
      std::array<uint8_t, 1024> storage{};
      spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
      const spa_pod* params[]{
          static_cast<const spa_pod*>(spa_pod_builder_add_object(
              &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
              SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_dataType,
              SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))
          )),
          static_cast<const spa_pod*>(spa_pod_builder_add_object(
              &builder, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
              SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header))
          )),
      };
      if (pw_stream_update_params(self.m_pwStream, params, 2) < 0) {
        self.failPipeWire("cannot negotiate capture buffers");
      }
    }

    static void pwProcess(void* data) {
      auto& self = *static_cast<Client*>(data);
      pw_buffer* buffer = pw_stream_dequeue_buffer(self.m_pwStream);
      if (buffer == nullptr) {
        return;
      }
      spa_buffer* spaBuffer = buffer->buffer;
      if (spaBuffer != nullptr && spaBuffer->n_datas > 0) {
        const spa_data& pixels = spaBuffer->datas[0];
        const uint32_t width = self.m_pwInfo.size.width;
        const uint32_t height = self.m_pwInfo.size.height;
        if (pixels.chunk != nullptr
            && pixels.chunk->size != 0U
            && width != 0U
            && height != 0U
            && pixels.chunk->stride > 0
            && (pixels.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) == 0U) {
          const auto stride = static_cast<uint32_t>(pixels.chunk->stride);
          const std::string dataType = spaDataTypeName(pixels.type);
          const std::string formatName = spaVideoFormatName(self.m_pwInfo.format);
          std::string sealsText = "none";
          bool planeOk = true;
          if (pixels.type == SPA_DATA_MemFd) {
            if (pixels.fd < 0) {
              sealsText = "err";
              planeOk = false;
              self.failPipeWire(
                  std::format(
                      "PipeWire MemFd plane ({}x{} format={} stride={}) has invalid fd {}", width, height, formatName,
                      stride, pixels.fd
                  )
              );
            } else {
              errno = 0;
              const int seals = fcntl(static_cast<int>(pixels.fd), F_GET_SEALS);
              if (seals < 0) {
                sealsText = "err";
                planeOk = false;
                self.failPipeWire(
                    std::format(
                        "F_GET_SEALS failed on PipeWire MemFd plane ({}x{} format={} stride={}): {}", width, height,
                        formatName, stride, std::strerror(errno)
                    )
                );
              } else {
                sealsText = std::format("0x{:x}", static_cast<unsigned int>(seals));
                if ((seals & F_SEAL_SHRINK) == 0) {
                  planeOk = false;
                  self.failPipeWire(
                      std::format(
                          "PipeWire MemFd plane ({}x{} format={} stride={}) is missing F_SEAL_SHRINK (seals={})", width,
                          height, formatName, stride, sealsText
                      )
                  );
                }
              }
            }
          } else if (self.m_pwRequireShmSeal) {
            planeOk = false;
            self.failPipeWire(
                std::format(
                    "expected sealed SPA_DATA_MemFd plane ({}x{} format={} stride={}), got data_type={}", width, height,
                    formatName, stride, dataType
                )
            );
          }

          if (planeOk && pixels.data != nullptr) {
            const uint64_t required = static_cast<uint64_t>(stride) * (height - 1U) + static_cast<uint64_t>(width) * 4U;
            if (static_cast<uint64_t>(pixels.chunk->offset) + required > pixels.maxsize) {
              self.failPipeWire("video frame exceeds mapped buffer");
            } else {
              const auto* bytes = static_cast<const uint8_t*>(pixels.data) + pixels.chunk->offset;
              std::array<uint32_t, 4> actual{};
              for (uint32_t i = 0; i < actual.size(); ++i) {
                const uint32_t x = ((i & 1U) != 0U ? 3U : 1U) * width / 4U;
                const uint32_t y = ((i & 2U) != 0U ? 3U : 1U) * height / 4U;
                const uint8_t* pixel = bytes + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4U;
                actual[i] =
                    (static_cast<uint32_t>(pixel[2]) << 16U) | (static_cast<uint32_t>(pixel[1]) << 8U) | pixel[0];
              }
              const bool nonZero = std::ranges::any_of(actual, [](uint32_t px) { return px != 0U; });
              ++self.m_pwFrames;
              if (self.m_pwFrames <= 5U
                  || width != self.m_pwLastWidth
                  || height != self.m_pwLastHeight
                  || actual != self.m_pwLastPixels) {
                self.m_pwLastWidth = width;
                self.m_pwLastHeight = height;
                self.m_pwLastPixels = actual;
                std::println(
                    "pw-frame={}x{} number={} node={} pixels={:06x},{:06x},{:06x},{:06x} nonzero={} data_type={} "
                    "seals={} format={} stride={}",
                    width, height, self.m_pwFrames, self.m_pwSourceNode, actual[0], actual[1], actual[2], actual[3],
                    nonZero ? 1U : 0U, dataType, sealsText, formatName, stride
                );
              }
            }
          }
        }
      }
      pw_stream_queue_buffer(self.m_pwStream, buffer);
    }

    void startPipeWireConsumer(sdbus::UnixFd fd, uint32_t nodeId, bool requireShmSeal) {
      if (!fd.isValid()) {
        throw std::runtime_error("OpenPipeWireRemote returned an invalid file descriptor");
      }
      if (nodeId == 0U || nodeId == PW_ID_ANY) {
        throw std::runtime_error("consume-pipewire requires a valid stream node id");
      }
      clearPipeWire();
      if (!m_pwInitialized) {
        pw_init(nullptr, nullptr);
        m_pwInitialized = true;
      }
      m_pwLoop = pw_loop_new(nullptr);
      if (m_pwLoop == nullptr) {
        throw std::runtime_error("cannot create PipeWire loop");
      }
      pw_loop_enter(m_pwLoop);
      m_pwContext = pw_context_new(m_pwLoop, nullptr, 0);
      if (m_pwContext == nullptr) {
        clearPipeWire();
        throw std::runtime_error("cannot create PipeWire context");
      }
      const int rawFd = fd.release();
      m_pwCore = pw_context_connect_fd(m_pwContext, rawFd, nullptr, 0);
      if (m_pwCore == nullptr) {
        clearPipeWire();
        throw std::runtime_error("cannot connect to PipeWire over OpenPipeWireRemote FD");
      }
      pw_properties* properties = pw_properties_new(
          PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", PW_KEY_NODE_NAME,
          "umbriel-rd-test-consumer", PW_KEY_NODE_WANT_DRIVER, "true", nullptr
      );
      m_pwStream = pw_stream_new(m_pwCore, "umbriel-rd-test-consumer", properties);
      if (m_pwStream == nullptr) {
        clearPipeWire();
        throw std::runtime_error("cannot create PipeWire consumer stream");
      }
      static const pw_stream_events kStreamEvents{
          .version = PW_VERSION_STREAM_EVENTS,
          .destroy = nullptr,
          .state_changed = pwStateChanged,
          .control_info = nullptr,
          .io_changed = nullptr,
          .param_changed = pwFormatChanged,
          .add_buffer = nullptr,
          .remove_buffer = nullptr,
          .process = pwProcess,
          .drained = nullptr,
          .command = nullptr,
          .trigger_done = nullptr,
      };
      m_pwStreamListener = {};
      pw_stream_add_listener(m_pwStream, &m_pwStreamListener, &kStreamEvents, this);
      std::array<uint8_t, 1024> storage{};
      spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage.data(), storage.size());
      const spa_rectangle preferred{640, 360};
      const spa_rectangle minimum{1, 1};
      const spa_rectangle maximum{8192, 8192};
      const spa_fraction rate{30, 1};
      const spa_fraction minRate{0, 1};
      const spa_fraction maxRate{120, 1};
      const spa_pod* params[]{static_cast<const spa_pod*>(spa_pod_builder_add_object(
          &builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
          SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
          SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(2, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA),
          SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferred, &minimum, &maximum),
          SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&rate, &minRate, &maxRate)
      ))};
      m_pwSourceNode = nodeId;
      m_pwRequireShmSeal = requireShmSeal;
      if (pw_stream_connect(m_pwStream, PW_DIRECTION_INPUT, m_pwSourceNode, PW_STREAM_FLAG_MAP_BUFFERS, params, 1)
          < 0) {
        clearPipeWire();
        throw std::runtime_error("cannot connect PipeWire consumer stream");
      }
      std::println("pw-consumer-ready node={}", m_pwSourceNode);
    }

    void drainPipeWire() {
      if (m_pwLoop != nullptr) {
        pw_loop_iterate(m_pwLoop, 0);
      }
    }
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
                  ++m_sessionClosedCount;
                  std::println("session-closed");
                  if (m_waitingForClose) {
                    m_waitingForClose = false;
                    m_done = true;
                  }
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
        clearPipeWire();
        clearSender();
        m_lastStreamNode = 0;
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
              m_lastStreamNode = 0;
              for (const auto& stream : streams) {
                const uint32_t nodeId = stream.get<0>();
                if (m_lastStreamNode == 0U && nodeId != 0U) {
                  m_lastStreamNode = nodeId;
                }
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
      } else if (action == "consume-pipewire") {
        uint32_t nodeId = m_lastStreamNode;
        bool requireShmSeal = m_requireShmSeal;
        std::string token;
        while (input >> token) {
          if (token == "--require-shm-seal") {
            requireShmSeal = true;
          } else {
            int32_t parsed = 0;
            if (!parseInt32(token, parsed) || parsed <= 0) {
              throw std::runtime_error("invalid consume-pipewire argument: " + token);
            }
            nodeId = static_cast<uint32_t>(parsed);
          }
        }
        sdbus::UnixFd fd;
        m_portal->callMethod("OpenPipeWireRemote")
            .onInterface(kScreenCastInterface)
            .withArguments(m_session, Dict{})
            .storeResultsTo(fd);
        std::println("pipewire-fd ok={}", fd.get() >= 0 ? 1U : 0U);
        startPipeWireConsumer(std::move(fd), nodeId, requireShmSeal);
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
      } else if (action == "connect" || action == "connect-drop") {
        sdbus::UnixFd fd;
        m_portal->callMethod("ConnectToEIS")
            .onInterface(kRemoteDesktopInterface)
            .withArguments(m_session, Dict{})
            .storeResultsTo(fd);
        clearSender();
        if (m_dropEisBeforeHandshake || action == "connect-drop") {
          if (!fd.isValid()) {
            throw std::runtime_error("ConnectToEIS returned an invalid file descriptor");
          }
          const int rawFd = fd.release();
          close(rawFd);
          std::println("eis-dropped-before-handshake");
          if (m_dropEisBeforeHandshake) {
            if (!m_sessionOpen) {
              m_done = true;
            } else {
              m_waitingForClose = true;
              m_closeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            }
          }
          return;
        }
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
        clearPipeWire();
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
    bool m_dropEisBeforeHandshake = false;
    bool m_requireShmSeal = false;
    bool m_waitingForClose = false;
    std::chrono::steady_clock::time_point m_closeDeadline;
    uint32_t m_sessionClosedCount = 0;
    uint32_t m_lastStreamNode = 0;
    bool m_pwInitialized = false;
    pw_loop* m_pwLoop = nullptr;
    pw_context* m_pwContext = nullptr;
    pw_core* m_pwCore = nullptr;
    pw_stream* m_pwStream = nullptr;
    spa_hook m_pwStreamListener{};
    spa_video_info_raw m_pwInfo{};
    uint32_t m_pwSourceNode = 0;
    bool m_pwRequireShmSeal = false;
    uint64_t m_pwFrames = 0;
    uint32_t m_pwLastWidth = 0;
    uint32_t m_pwLastHeight = 0;
    std::array<uint32_t, 4> m_pwLastPixels{};
    std::string m_pwError;
    bool m_done = false;
  };
} // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    bool dropEisBeforeHandshake = false;
    bool requireShmSeal = false;
    for (int i = 1; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if (arg == "--drop-eis-before-handshake") {
        dropEisBeforeHandshake = true;
      } else if (arg == "--require-shm-seal") {
        requireShmSeal = true;
      } else {
        throw std::runtime_error(
            "usage: remote-desktop-test-client [--drop-eis-before-handshake] [--require-shm-seal]"
        );
      }
    }
    Client client(dropEisBeforeHandshake, requireShmSeal);
    client.run();
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "remote-desktop-test-client: {}", error.what());
    return 1;
  }
}

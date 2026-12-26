// Exercise the production parameter builder with controlled GBM responses.
// Function sections let this test link without the unused Wayland/DBus paths.
#include "pipewire/pipewire.cpp"

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <print>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xdpu {
  WaylandContext* WaylandContext::defaultContext() { return nullptr; }
  struct wl_buffer*
  WaylandContext::createDmabufBuffer(uint32_t, uint32_t, uint32_t, uint64_t, const std::vector<DmabufPlane>&) {
    return nullptr;
  }
  struct wl_buffer* WaylandContext::createShmBuffer(uint32_t, uint32_t, uint32_t, uint32_t, int, size_t) {
    return nullptr;
  }
} // namespace xdpu

namespace {
  struct Fixture {
    int queryResult = 1;
    int bufferPlanes = 1;
    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    bool allocationFails = false;
    bool legacyOnly = false;
    bool modifierMismatch = false;
    int updateResult = 0;
    int queries = 0;
    int allocations = 0;
    int destroys = 0;
    int updates = 0;
    int blocks = 0;
    int cursorBytes = 0;
    int failAddSealsErrno = 0;
    int failAddSealsAt = 0;
    int sealAttempts = 0;
    int firstSealFd = -1;
    int lastSealFd = -1;
  } fixture;

  // Opaque sentinels: wrappers never dereference these addresses.
  char deviceStorage;
  char bufferStorage;

  void require(bool condition, const char* message) {
    if (!condition) {
      std::println(stderr, "{}", message);
      std::exit(EXIT_FAILURE);
    }
  }

  bool fdClosed(int fd) {
    errno = 0;
    return fcntl(fd, F_GETFD) == -1 && errno == EBADF;
  }

  void verifySealedMemfd(int fd, size_t expectedSize) {
    require(fd >= 0, "createMemfd returned an invalid file descriptor");
    const int seals = fcntl(fd, F_GET_SEALS);
    require(seals >= 0, "F_GET_SEALS failed on shared-memory memfd");
    if ((seals & F_SEAL_SHRINK) == 0) {
      std::println(stderr, "shared-memory memfd is missing F_SEAL_SHRINK (F_GET_SEALS=0x{:x})", seals);
      std::exit(EXIT_FAILURE);
    }

    struct stat info{};
    require(
        fstat(fd, &info) == 0 && info.st_size == static_cast<off_t>(expectedSize),
        "shared-memory memfd size differs from requested length"
    );

    void* mapping = mmap(nullptr, expectedSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(mapping != MAP_FAILED, "writable shared mapping of sealed memfd failed");
    auto* bytes = static_cast<uint8_t*>(mapping);
    bytes[0] = 0x5AU;
    bytes[expectedSize - 1U] = 0xA5U;
    require(bytes[0] == 0x5AU && bytes[expectedSize - 1U] == 0xA5U, "sealed memfd mapping did not retain writes");
    require(munmap(mapping, expectedSize) == 0, "munmap of sealed memfd failed");

    errno = 0;
    const int shrinkResult = ftruncate(fd, static_cast<off_t>(expectedSize / 2U));
    const int shrinkErrno = errno;
    require(shrinkResult == -1 && shrinkErrno == EPERM, "shrinking sealed memfd did not fail with EPERM");

    struct stat afterInfo{};
    require(
        fstat(fd, &afterInfo) == 0 && afterInfo.st_size == static_cast<off_t>(expectedSize),
        "failed shrink changed sealed memfd size"
    );
  }

  void verifyMemfdSealing() {
    fixture = {};
    constexpr size_t kDisposableSize = 4096;
    const int fd = xdpu::createMemfd("umbriel-test-shm", kDisposableSize);
    verifySealedMemfd(fd, kDisposableSize);
    require(close(fd) == 0, "closing sealed test memfd failed");

    fixture = {.failAddSealsErrno = EPERM};
    errno = 0;
    const int failedFd = xdpu::createMemfd("umbriel-test-shm-fail", kDisposableSize);
    const int savedErrno = errno;
    require(fixture.sealAttempts == 1, "createMemfd did not attempt F_ADD_SEALS");
    require(failedFd == -1, "createMemfd returned an unsealed descriptor after F_ADD_SEALS failed");
    require(savedErrno == EPERM, "createMemfd did not preserve the failing F_ADD_SEALS errno");
    require(fixture.lastSealFd >= 0 && fdClosed(fixture.lastSealFd), "createMemfd leaked fd after F_ADD_SEALS failure");

    const xdpu::FormatChoice shmChoice{
        .drm = DRM_FORMAT_XRGB8888,
        .valid = true,
        .spa = SPA_VIDEO_FORMAT_BGRx,
        .modifier = DRM_FORMAT_MOD_INVALID,
        .dmabuf = false,
    };

    fixture = {};
    xdpu::CaptureConstraints unrotated{
        .bufferWidth = 64,
        .bufferHeight = 32,
        .transform = 0,
        .shmFormats = {DRM_FORMAT_XRGB8888},
        .dmabufDevice = 0,
        .dmabufFormats = {},
    };
    {
      xdpu::PipeWireStream::Impl impl(64, 32, unrotated, 30, false);
      auto allocation = impl.allocateShm(shmChoice);
      require(allocation != nullptr, "SHM buffer allocation failed");
      verifySealedMemfd(allocation->fd, 64U * 4U * 32U);
      require(allocation->captureFd == -1, "unrotated SHM buffer unexpectedly allocated a staging memfd");

      spa_chunk chunk{};
      spa_data data{};
      data.chunk = &chunk;
      spa_buffer spaBuffer{};
      spaBuffer.n_datas = 1;
      spaBuffer.datas = &data;
      pw_buffer pwBuffer{};
      pwBuffer.buffer = &spaBuffer;
      impl.configureSpaData(&pwBuffer, *allocation);
      require(data.type == SPA_DATA_MemFd && data.fd == allocation->fd, "configureSpaData did not publish sealed fd");

      xdpu::CaptureConstraints rotated{
          .bufferWidth = 32,
          .bufferHeight = 64,
          .transform = 1,
          .shmFormats = {DRM_FORMAT_XRGB8888},
          .dmabufDevice = 0,
          .dmabufFormats = {},
      };
      require(impl.configureCaptureBuffer(*allocation, rotated), "reconfiguring SHM capture for rotation failed");
      verifySealedMemfd(allocation->captureFd, 32U * 4U * 64U);
      const int oldCaptureFd = allocation->captureFd;
      require(impl.configureCaptureBuffer(*allocation, unrotated), "reconfiguring SHM capture back to normal failed");
      require(allocation->captureFd == -1 && fdClosed(oldCaptureFd), "reconfiguration leaked replaced staging memfd");
    }

    fixture = {.failAddSealsErrno = EPERM, .failAddSealsAt = 1};
    {
      xdpu::PipeWireStream::Impl impl(64, 32, unrotated, 30, false);
      auto allocation = impl.allocateShm(shmChoice);
      require(allocation == nullptr, "allocateShm published an unsealed buffer after F_ADD_SEALS failure");
      require(fixture.sealAttempts == 1, "allocateShm did not attempt to seal exported SHM buffer");
      require(fixture.lastSealFd >= 0 && fdClosed(fixture.lastSealFd), "allocateShm leaked exported SHM fd on failure");
      require(impl.buffers.empty(), "failed allocateShm registered a buffer");
    }

    fixture = {.failAddSealsErrno = EPERM, .failAddSealsAt = 2};
    xdpu::CaptureConstraints rotated{
        .bufferWidth = 32,
        .bufferHeight = 64,
        .transform = 1,
        .shmFormats = {DRM_FORMAT_XRGB8888},
        .dmabufDevice = 0,
        .dmabufFormats = {},
    };
    {
      xdpu::PipeWireStream::Impl impl(32, 64, rotated, 30, false);
      auto allocation = impl.allocateShm(shmChoice);
      require(allocation == nullptr, "rotated allocateShm published an unsealed staging buffer");
      require(fixture.sealAttempts == 2, "rotated allocateShm did not attempt to seal both SHM buffers");
      require(
          fixture.firstSealFd >= 0 && fdClosed(fixture.firstSealFd),
          "rotated allocateShm leaked exported SHM fd after staging seal failure"
      );
      require(
          fixture.lastSealFd >= 0 && fdClosed(fixture.lastSealFd),
          "rotated allocateShm leaked staging SHM fd after seal failure"
      );
      require(impl.buffers.empty(), "failed rotated allocateShm registered a buffer");
    }
  }

  int dispatchWrappedFcntl(int (*realFn)(int, int, ...), int fd, int op, va_list args) {
    if (op == F_ADD_SEALS) {
      const int seals = va_arg(args, int);
      ++fixture.sealAttempts;
      if (fixture.firstSealFd < 0) {
        fixture.firstSealFd = fd;
      }
      fixture.lastSealFd = fd;
      if (fixture.failAddSealsErrno != 0
          && (fixture.failAddSealsAt == 0 || fixture.sealAttempts == fixture.failAddSealsAt)) {
        errno = fixture.failAddSealsErrno;
        return -1;
      }
      return realFn(fd, op, seals);
    }
    if (op == F_GET_SEALS || op == F_GETFD || op == F_GETFL) {
      return realFn(fd, op);
    }
    const auto arg = va_arg(args, intptr_t);
    return realFn(fd, op, arg);
  }

  gbm_bo* allocate(bool legacy) {
    ++fixture.allocations;
    return fixture.allocationFails || (fixture.legacyOnly && !legacy) ? nullptr
                                                                      : reinterpret_cast<gbm_bo*>(&bufferStorage);
  }

  bool configure(bool dmabuf = true, bool cursorMetadata = true) {
    xdpu::PipeWireStream::Impl impl(1920, 1080, {}, 60, cursorMetadata);
    impl.gbm = reinterpret_cast<gbm_device*>(&deviceStorage);
    const xdpu::FormatChoice choice{
        .drm = DRM_FORMAT_XRGB8888,
        .valid = true,
        .spa = SPA_VIDEO_FORMAT_BGRx,
        .modifier = fixture.modifier,
        .dmabuf = dmabuf,
    };
    return impl.updateBufferParams(choice);
  }

  void cursorPresent(int planes) {
    require(fixture.updates == 1, "capture parameters were not published exactly once");
    require(fixture.blocks == planes, "negotiated block count differs from the allocation");
    require(fixture.cursorBytes == static_cast<int>(xdpu::kCursorMetaSize), "cursor metadata was omitted");
  }
} // namespace

extern "C" {
int __real_fcntl(int fd, int op, ...);
int __wrap_fcntl(int fd, int op, ...) {
  va_list args;
  va_start(args, op);
  const int result = dispatchWrappedFcntl(__real_fcntl, fd, op, args);
  va_end(args);
  return result;
}
int __real_fcntl64(int fd, int op, ...);
int __wrap_fcntl64(int fd, int op, ...) {
  va_list args;
  va_start(args, op);
  const int result = dispatchWrappedFcntl(__real_fcntl64, fd, op, args);
  va_end(args);
  return result;
}
int __wrap_gbm_device_get_format_modifier_plane_count(gbm_device*, uint32_t, uint64_t) {
  ++fixture.queries;
  return fixture.queryResult;
}
gbm_bo*
__wrap_gbm_bo_create_with_modifiers2(gbm_device*, uint32_t, uint32_t, uint32_t, const uint64_t*, unsigned, uint32_t) {
  return allocate(false);
}
gbm_bo* __wrap_gbm_bo_create_with_modifiers(gbm_device*, uint32_t, uint32_t, uint32_t, const uint64_t*, unsigned) {
  return allocate(false);
}
gbm_bo* __wrap_gbm_bo_create(gbm_device*, uint32_t, uint32_t, uint32_t, uint32_t) { return allocate(true); }
uint64_t __wrap_gbm_bo_get_modifier(gbm_bo*) {
  return fixture.modifierMismatch ? DRM_FORMAT_MOD_LINEAR : fixture.modifier;
}
int __wrap_gbm_bo_get_plane_count(gbm_bo*) { return fixture.bufferPlanes; }
void __wrap_gbm_bo_destroy(gbm_bo*) { ++fixture.destroys; }
void __wrap_gbm_device_destroy(gbm_device*) {}
int __wrap_pw_stream_update_params(pw_stream*, const spa_pod** params, uint32_t count) {
  ++fixture.updates;
  for (uint32_t i = 0; i < count; ++i) {
    if (SPA_POD_OBJECT_ID(params[i]) == SPA_PARAM_Buffers) {
      spa_pod_parse_object(
          params[i], SPA_TYPE_OBJECT_ParamBuffers, nullptr, SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(&fixture.blocks)
      );
    } else if (SPA_POD_OBJECT_ID(params[i]) == SPA_PARAM_Meta) {
      uint32_t type = 0;
      int bytes = 0;
      spa_pod_parse_object(
          params[i], SPA_TYPE_OBJECT_ParamMeta, nullptr, SPA_PARAM_META_type, SPA_POD_Id(&type), SPA_PARAM_META_size,
          SPA_POD_Int(&bytes)
      );
      if (type == SPA_META_Cursor) {
        fixture.cursorBytes = bytes;
      }
    }
  }
  return fixture.updateResult;
}
}

int main() {
  // The implicit modifier is not queryable; use the buffer's actual plane count.
  fixture = {.queryResult = -1, .bufferPlanes = 1, .legacyOnly = true};
  require(configure(), "implicit DMA-BUF setup failed");
  cursorPresent(1);
  require(
      fixture.queries == 0 && fixture.allocations == 3 && fixture.destroys == 1,
      "implicit allocation fallback or lifetime is incorrect"
  );

  // Recover query failures for allocatable explicit formats without guessing
  // one plane: compressed layouts can need an auxiliary plane.
  for (int query : {0, -1}) {
    fixture = {.queryResult = query, .bufferPlanes = 2, .modifier = DRM_FORMAT_MOD_LINEAR};
    require(configure(), "allocatable explicit DMA-BUF setup failed");
    cursorPresent(2);
    require(fixture.queries == 1 && fixture.destroys == 1, "fallback buffer was not released");
  }

  fixture = {.queryResult = 2, .modifier = DRM_FORMAT_MOD_LINEAR};
  require(configure(), "queryable explicit DMA-BUF setup failed");
  cursorPresent(2);
  require(fixture.allocations == 0, "working explicit queries should not allocate a probe buffer");

  fixture = {.allocationFails = true};
  require(!configure() && fixture.updates == 0, "unallocatable format published incomplete parameters");
  require(fixture.destroys == 0, "failed allocation destroyed a nonexistent buffer");

  fixture = {.bufferPlanes = 0};
  require(!configure() && fixture.updates == 0, "invalid buffer plane count was accepted");
  require(fixture.destroys == 1, "invalid buffer leaked");

  fixture = {.modifierMismatch = true};
  require(!configure() && fixture.updates == 0, "a different buffer modifier was accepted");
  require(fixture.destroys == 1, "mismatched buffer leaked");

  fixture = {};
  require(configure(false), "shared-memory setup failed");
  cursorPresent(1);
  require(fixture.queries == 0 && fixture.allocations == 0, "shared-memory setup used GBM");

  fixture = {};
  require(configure(false, false), "hidden/embedded cursor setup failed");
  require(fixture.cursorBytes == 0, "cursor metadata was advertised when not requested");

  fixture = {.updateResult = -EIO};
  require(!configure(false), "PipeWire parameter update failure was ignored");

  verifyMemfdSealing();
  std::puts(
      "PipeWire buffer negotiation: implicit layouts, query failures, plane counts, cursor metadata, MemFd sealing and "
      "errors passed"
  );
}

#include "picker/request.h"

#include <cstdio>
#include <cstdlib>
#include <print>

namespace {
  void require(bool condition, const char* message) {
    if (!condition) {
      std::println(stderr, "{}", message);
      std::exit(EXIT_FAILURE);
    }
  }
} // namespace

int main() {
  using namespace xdpu::picker;

  {
    const ShareRequest req = parseRequest(R"({
      "multiple": false,
      "types": ["monitor", "window"],
      "region": true,
      "outputs": [{"name": "DP-1", "title": "DP-1", "description": "Left", "width": 1920, "height": 1080, "focused": true}],
      "windows": [{"identifier": "w1", "app_id": "app.one", "title": "Main"}]
    })");
    require(!req.multiple, "multiple should be false");
    require(req.showMonitors, "showMonitors should be true");
    require(req.showWindows, "showWindows should be true");
    require(req.showRegion, "showRegion should be true when monitor type and region are enabled");
    require(req.allowDynamic, "allow_dynamic should default to true when omitted");
    require(
        req.outputs.size() == 1 && req.outputs.front().name == "DP-1" && req.outputs.front().focused,
        "output entry did not parse"
    );
    require(req.windows.size() == 1 && req.windows.front().identifier == "w1", "window entry did not parse");
  }

  {
    const ShareRequest req = parseRequest(R"({
      "multiple": false,
      "types": ["monitor"],
      "region": false,
      "allow_dynamic": false,
      "outputs": [{"name": "DP-1", "title": "DP-1", "description": "Left", "width": 1920, "height": 1080}]
    })");
    require(req.showMonitors, "showMonitors should be true");
    require(!req.showWindows, "showWindows should be false");
    require(!req.showRegion, "showRegion should be false");
    require(!req.allowDynamic, "allow_dynamic=false must disable dynamic selection");
  }

  {
    const ShareRequest req = parseRequest(R"({"types": ["monitor"], "allow_dynamic": true})");
    require(req.allowDynamic, "allow_dynamic=true should allow dynamic selection");
  }

  {
    const ShareRequest req = parseRequest(R"({"types": ["monitor"], "allow_dynamic": "false"})");
    require(req.allowDynamic, "non-boolean allow_dynamic should fall back to true");
  }

  {
    const ShareRequest req = parseRequest(R"({"types": ["window"], "region": true})");
    require(!req.showMonitors && req.showWindows, "only window type should be enabled");
    require(!req.showRegion, "region must stay false without monitor type");
  }

  {
    const ShareRequest req = parseRequest("{invalid");
    require(
        !req.showMonitors && !req.showWindows && req.outputs.empty() && req.windows.empty(),
        "invalid JSON should yield empty request"
    );
    require(req.allowDynamic, "default ShareRequest should keep allowDynamic=true");
  }

  return EXIT_SUCCESS;
}

#include "config_check.h"
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <chrono>

static void check(bool ok, const std::string& detail) {
    if (!ok) throw std::runtime_error(detail);
}

int main() {
    namespace fs = std::filesystem;
    auto dir = fs::temp_directory_path() /
        ("proxy-config-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(dir)) return 1;
    const auto file = (dir / "settings with spaces.json").string();
    int status = 0;
    try {
        Json::Value current;
        current["keep"] = true;
        const auto original = current;
        auto reject = [&](const char* expected) {
            const auto error = proxy_config::read(file, true, current);
            check(error.find(file) != std::string::npos && error.find(expected) != std::string::npos,
                  "missing diagnostic for " + std::string(expected) + " in " + error);
            check(current == original, "failed read changed active configuration");
        };
        reject("Cannot open");
        for (auto bad : {"", "{", "{} {}", R"({"int":[],"int":[]})", R"({"control":{"ignore":[],"ignore":[]}})"}) {
            std::ofstream(file) << bad;
            reject("Invalid JSON");
        }
        std::ofstream(file) << R"({"control":{"stall":[{},{"content_pattern":["ok","\\x0"]}]}})";
        reject("control.stall[1].content_pattern[1]");
        std::ofstream(file) << R"({"isoc":[{},{"ep_address":"1"}]})";
        reject("isoc[1].ep_address");
        std::ofstream(file) << R"({"bulk":[{"enable":false}]})";
        check(proxy_config::read(file, true, current).empty(), "valid reload failed");
        check(current.size() == 1 && current["bulk"].size() == 1 &&
              current["bulk"][0]["enable"] == Json::Value(false), "stale or missing fields after reload");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        status = 1;
    }
    fs::remove(file);
    fs::remove(dir);
    return status;
}

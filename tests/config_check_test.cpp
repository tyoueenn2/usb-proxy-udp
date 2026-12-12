#include "config_check.h"
#include <cassert>
#include <sstream>

int main() {
    Json::Value config;
    assert(proxy_config::read("injection.json", true, config).empty());
    assert(proxy_config::read("config.json", false, config).empty());
    auto check = [](const char* text, bool injection = true) {
        Json::Value parsed;
        std::istringstream input(text);
        input >> parsed;
        return proxy_config::validate(parsed, injection);
    };
    assert(check("{}").empty());
    assert(check(R"({"int":[{"content_pattern":["\\x01"]}]})").empty());
    assert(!check("[]").empty());
    assert(!check(R"({"reset_device_before_proxy":"false"})", false).empty());
    assert(!check(R"({"control":[]})").empty());
    assert(!check(R"({"bulk":[{"content_pattern":[""]}]})").empty());
    assert(!check(R"({"int":[{"replacement":"\\xG0"}]})").empty());
    assert(check(R"({"control":{"modify":[{"enable":"true"}]}})").find("control.modify[0].enable") == 0);
    std::string data = "aa";
    assert(!proxy_config::replace_matches(data, "", "x"));
    assert(!proxy_config::replace_matches(data, "a", "a"));
    assert(proxy_config::replace_matches(data, "a", "aa") && data == "aaaa");
    assert(proxy_config::replace_matches(data, "a", "") && data.empty());
    data.assign(1023, 'a');
    assert(!proxy_config::replace_matches(data, "a", "ab"));
}

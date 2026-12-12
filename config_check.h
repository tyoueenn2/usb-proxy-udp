#pragma once

#if __has_include(<jsoncpp/json/json.h>)
#include <jsoncpp/json/json.h>
#else
#include <json/json.h>
#endif
#include <fstream>
#include <string>

namespace proxy_config {

inline bool valid_escapes(const std::string& value) {
    for (size_t i = 0; (i = value.find("\\x", i)) != std::string::npos; i += 4) {
        if (value.size() - i < 4 || value.find_first_not_of("0123456789abcdefABCDEF", i + 2) < i + 4)
            return false;
    }
    return true;
}

inline std::string check_rules(const Json::Value& rules, const std::string& path) {
    if (!rules.isArray()) return path + " must be an array";
    for (Json::ArrayIndex i = 0; i < rules.size(); ++i) {
        const auto& rule = rules[i];
        const auto at = path + "[" + std::to_string(i) + "]";
        if (!rule.isObject()) return at + " must be an object";
        if (rule.isMember("enable") && !rule["enable"].isBool()) return at + ".enable must be true or false";
        for (auto key : {"bRequestType", "bRequest", "wValue", "wIndex", "wLength", "ep_address"})
            if (rule.isMember(key) && !rule[key].isInt()) return at + "." + key + " must be an integer";
        if (rule.isMember("replacement") &&
            (!rule["replacement"].isString() || !valid_escapes(rule["replacement"].asString())))
            return at + ".replacement must be a string with valid byte escapes";
        if (!rule.isMember("content_pattern")) continue;
        const auto& patterns = rule["content_pattern"];
        if (!patterns.isArray()) return at + ".content_pattern must be an array";
        for (Json::ArrayIndex j = 0; j < patterns.size(); ++j) {
            if (!patterns[j].isString() || patterns[j].asString().empty() || !valid_escapes(patterns[j].asString()))
                return at + ".content_pattern[" + std::to_string(j) + "] must be a nonempty string with valid byte escapes";
        }
    }
    return {};
}

inline std::string validate(const Json::Value& root, bool injection) {
    if (!root.isObject()) return "expected a JSON object at the top level";
    if (!injection) {
        for (auto key : {"reset_device_before_proxy", "bmaxpacketsize0_must_greater_than_64"})
            if (root.isMember(key) && !root[key].isBool()) return std::string(key) + " must be true or false";
        return {};
    }
    if (root.isMember("control")) {
        const auto& control = root["control"];
        if (!control.isObject()) return "control must be an object";
        for (auto key : {"modify", "ignore", "stall"}) {
            if (!control.isMember(key)) continue;
            auto issue = check_rules(control[key], std::string("control.") + key);
            if (!issue.empty()) return issue;
        }
    }
    for (auto key : {"int", "bulk", "isoc"}) {
        if (!root.isMember(key)) continue;
        auto issue = check_rules(root[key], key);
        if (!issue.empty()) return issue;
    }
    return {};
}

inline std::string read(const std::string& file, bool injection, Json::Value& result) {
    std::ifstream input(file);
    if (!input) return "Cannot open " + file + ". Check the path and read permissions.";
    try {
        Json::CharReaderBuilder reader;
        reader["failIfExtra"] = true;
        reader["rejectDupKeys"] = true;
        Json::Value parsed;
        std::string error;
        if (!Json::parseFromStream(reader, input, &parsed, &error))
            return "Invalid JSON in " + file + "\n" + error;
        auto issue = validate(parsed, injection);
        if (!issue.empty()) return file + ": " + issue;
        result.swap(parsed);
        return {};
    } catch (const std::exception& error) {
        return "Cannot parse " + file + ": " + error.what();
    }
}

// Search strictly past any text just inserted. Deletions resume at the same offset.
inline bool replace_matches(std::string& data, const std::string& pattern, const std::string& replacement) {
    if (pattern.empty() || pattern == replacement) return false;
    bool changed = false;
    for (size_t pos = 0; (pos = data.find(pattern, pos)) != std::string::npos; pos += replacement.size()) {
        if (data.size() - pattern.size() + replacement.size() > 1023) break;
        data.replace(pos, pattern.size(), replacement);
        changed = true;
    }
    return changed;
}
} // namespace proxy_config

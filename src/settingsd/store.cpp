#include "settingsd/store.h"

#include "common/core/atomic_file.h"
#include "common/core/log.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <utility>

namespace sensornode::settings {

using nlohmann::json;

namespace {

using namespace std::chrono_literals;

constexpr auto kSaveDelay = 2s;

constexpr std::size_t kMaxText = 64;

struct Spec {
    const char*         key;
    json                fallback;
    std::pair<int, int> range;
    json                choices = json::array();
    bool                keep_on_reset = false;  // thiết bị không màn hình mất liên lạc nếu reset key này
};

const Spec kSchema[] = {
    {"brightness",        72,                 {0, 100}},
    {"auto_mode",         false,              {}},
    {"auto_dim_min",      5,                  {0, 60}},
    {"sampling_period_s", 5,                  {1, 3600}},
    {"temperature_unit",  "C",                {}, {"C", "F"}},
    {"language",          "vi",               {}, {"vi", "en"}},
    {"location",          "Hanoi",            {}},
    {"timezone",          "Asia/Ho_Chi_Minh", {}},
    // Rỗng nghĩa là dùng broker trong tham số dòng lệnh của daemon.
    {"mqtt_host",         "",                 {}, json::array(), true},
    {"mqtt_port",         1883,               {1, 65535}, json::array(), true},
};

const Spec* find_spec(const std::string& key) {
    for (const Spec& s : kSchema) {
        if (key == s.key) return &s;
    }
    return nullptr;
}

bool valid_text(const std::string& text) {
    if (text.empty() || text.size() > kMaxText) return false;
    if (text.front() == '/' || text.find("..") != std::string::npos) return false;
    for (const char ch : text) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && !std::strchr(" _-+./", ch)) return false;
    }
    return true;
}

bool valid(const Spec& spec, const json& value) {
    if (spec.fallback.is_boolean()) return value.is_boolean();
    if (spec.fallback.is_string()) {
        if (!value.is_string()) return false;
        if (!spec.choices.empty()) {
            return std::find(spec.choices.begin(), spec.choices.end(), value) != spec.choices.end();
        }
        return valid_text(value.get_ref<const std::string&>());
    }
    if (!value.is_number_integer()) return false;
    const auto n = value.get<long long>();
    return n >= spec.range.first && n <= spec.range.second;
}

json read_json(const std::filesystem::path& path) {
    std::ifstream in(path);
    if (!in) return json(nullptr);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    const json doc = json::parse(text, nullptr, false);
    return !doc.is_discarded() && doc.is_object() ? doc : json(nullptr);
}

} // namespace

Store::Store(std::string path)
    : path_(std::move(path)),
      save_timer_([this](std::uint64_t) { flush(); }) {
    load();
}

void Store::load_defaults() {
    for (const Spec& s : kSchema) values_[s.key] = s.fallback;
}

void Store::load() {
    load_defaults();

    if (!std::filesystem::exists(path_)) return;

    root_ = read_json(path_);
    if (root_.is_null()) {
        SN_LOG_WARN("settings", "corrupt settings, using defaults path=%s", path_.c_str());
        root_ = json::object();
        return;
    }

    for (const Spec& s : kSchema) {
        const auto it = root_.find(s.key);
        if (it == root_.end()) continue;
        if (valid(s, *it)) {
            values_[s.key] = *it;
        } else {
            SN_LOG_WARN("settings", "invalid value ignored key=%s", s.key);
        }
    }
}

SettingsError Store::check(const std::string& key, const json& value) {
    const Spec* spec = find_spec(key);
    if (!spec) return SettingsError::unknown_key;
    if (!valid(*spec, value)) return SettingsError::invalid_value;
    return SettingsError::none;
}

void Store::write(const std::string& key, const json& value) {
    if (values_[key] == value) return;
    values_[key] = value;
    dirty_ = true;
    save_timer_.start_oneshot(kSaveDelay);
}

SettingsError Store::set(const std::string& key, const json& value) {
    const SettingsError err = check(key, value);
    if (err == SettingsError::none) write(key, value);
    return err;
}

SettingsError Store::set_many(const json& values) {
    for (const auto& [key, value] : values.items()) {
        const SettingsError err = check(key, value);
        if (err != SettingsError::none) return err;
    }
    for (const auto& [key, value] : values.items()) write(key, value);
    return SettingsError::none;
}

bool Store::reset() {
    save_timer_.stop();
    json kept = json::object();
    for (const Spec& s : kSchema) {
        if (s.keep_on_reset) kept[s.key] = values_[s.key];
    }
    root_ = json::object();
    load_defaults();
    values_.update(kept);
    dirty_ = !save();
    return !dirty_;
}

void Store::flush() {
    if (dirty_ && save()) dirty_ = false;
}

bool Store::save() {
    root_.update(values_);

    if (const int rc = write_file_atomic(path_, root_.dump(2) + "\n")) {
        SN_LOG_ERR("settings", "save failed: %s path=%s", log::errstr(rc).c_str(), path_.c_str());
        return false;
    }
    return true;
}

} // namespace sensornode::settings

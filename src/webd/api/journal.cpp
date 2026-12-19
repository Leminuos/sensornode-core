#include "webd/api/journal.h"

#include "common/core/log.h"

namespace sensornode::web {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxEntries = 100;  // tối đa trả về cho mỗi request

const char* source_of(const json& entry) {
    const std::string unit = entry.value("_SYSTEMD_UNIT", "");
    if (unit.find("otad") != std::string::npos) return "ota";
    const json message = entry.value("MESSAGE", json());
    const std::string msg = message.is_string() ? message.get<std::string>() : std::string();
    if (msg.rfind("mqtt:", 0) == 0 || msg.rfind("forward:", 0) == 0) return "mqtt";
    return "sensor";
}

/**
 * journald ghi MESSAGE dạng mảng byte khi nội dung không phải UTF-8 hợp lệ.
 */
std::string message_of(const json& message) {
    if (message.is_string()) return message.get<std::string>();
    std::string text;
    if (message.is_array()) {
        for (const auto& byte : message) {
            if (byte.is_number_integer()) text.push_back(static_cast<char>(byte.get<int>()));
        }
    }
    return text;
}

} // namespace

bool Journal::valid_source(const std::string& source) {
    return source == "all" || source == "sensor" || source == "mqtt" || source == "ota";
}

void Journal::read(const std::string& source, ResultHandler on_result) {
    waiters_.emplace_back(source, std::move(on_result));
    if (process_ && process_->running()) return;
    start();
}

void Journal::start() {
    process_ = std::make_unique<Process>();
    entries_.clear();
    process_->on_output([this](const std::string& line) {
        const json entry = json::parse(line, nullptr, false);
        if (!entry.is_object()) return;
        const std::string realtime_us = entry.value("__REALTIME_TIMESTAMP", "0");
        entries_.push_back({{"ts",     std::stoll(realtime_us) / 1000},
                            {"source", source_of(entry)},
                            {"msg",    message_of(entry.value("MESSAGE", json()))}});
    });
    process_->on_exit([this](const Process::ExitStatus& status) { finish(status.success()); });
    try {
        process_->start({"journalctl", "-o", "json", "-r", "-n", "500", "-p", "warning", "--no-pager",
                         "-u", "sensornode-telemetryd.service", "-u", "sensornode-otad.service"});
    } catch (const std::exception& e) {
        SN_LOG_ERR("api", "journalctl failed to start: %s", e.what());
        finish(false);
    }
}

void Journal::finish(bool ok) {
    auto waiters = std::move(waiters_);
    waiters_.clear();
    for (auto& [source, on_result] : waiters) {
        json entries = json::array();
        if (ok) {
            for (const auto& entry : entries_) {
                if (source != "all" && entry["source"] != source) continue;
                entries.push_back(entry);
                if (entries.size() == kMaxEntries) break;
            }
        }
        on_result(ok, std::move(entries));
    }
}

} // namespace sensornode::web

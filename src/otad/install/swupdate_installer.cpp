#include "otad/install/installer.h"

#include "common/core/log.h"
#include "common/core/process.h"
#include "otad/install/swupdate_progress.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <initializer_list>
#include <regex>

namespace sensornode::ota {

namespace {

bool contains_any(const std::string& text, std::initializer_list<const char*> needles) {
    return std::any_of(needles.begin(), needles.end(), [&](const char* n) { return text.find(n) != std::string::npos; });
}

class SwupdateInstaller final : public Installer {
public:
    SwupdateInstaller() : progress_(on_event_) {
        proc_.on_output([this](const std::string& line) { handle_output(line); });
        proc_.on_exit([this](const Process::ExitStatus& status) { handle_exit(status); });
    }

    bool start(const std::string& url) override {
        error_.clear();
        error_code_.clear();

        try {
            proc_.start({kSwupdateTool, url});
        } catch (const std::exception& e) {
            error_ = e.what();
            return false;
        }

        SN_LOG_INFO("swupdate", "spawned pid=%d tool=%s", static_cast<int>(proc_.pid()), kSwupdateTool);
        progress_.start();
        return true;
    }

private:
    /**
     * Mỗi dòng ERROR của SWUpdate được đổi thành mã lỗi theo từ khoá, dòng ERROR cuối cùng quyết định.
     * Không khớp mẫu nào thì là unknown, xem docs/PROTOCOL.md.
     */
    void handle_output(const std::string& line) {
        SN_LOG_INFO("swupdate", "%s", line.c_str());
        if (line.find("ERROR") == std::string::npos) return;

        std::string text = line;
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
        static const std::regex http_status(R"(http[^0-9]*[45][0-9][0-9])");   // "HTTP error code 404"

        if (std::regex_search(text, http_status)) {
            error_code_ = "http_error";
        } else if (contains_any(text, {"signature", "signed", "verify", "certificate"})) {
            error_code_ = "signature_error";
        } else if (contains_any(text, {"hash", "sha256", "checksum"})) {
            error_code_ = "checksum_error";
        } else if (contains_any(text, {"hardware", "compatib"})) {
            error_code_ = "incompatible";
        } else if (contains_any(text, {"sw-description", "cpio", "corrupt", "invalid image", "parse", "magic"})) {
            error_code_ = "invalid_image";
        } else if (contains_any(text, {"resolve", "connect", "refused", "timed out", "timeout", "unreachable",
                                       "network", "recv failure", "failure when receiving", "channel", "curl"})) {
            error_code_ = "network_error";
        } else if (contains_any(text, {"write", "no space", "partition", "device", "mmc", "i/o error"})) {
            error_code_ = "write_error";
        } else {
            error_code_ = "unknown";
        }
    }

    void handle_exit(const Process::ExitStatus& status) {
        progress_.stop();
        SN_LOG_INFO("swupdate", "finished: %s", status.describe().c_str());
        
        if (status.success()) {
            on_event_({EventType::install_ok});
        } else {
            on_event_({EventType::install_failed, 0, {}, error_code_.empty() ? "unknown" : error_code_});
        }
    }

    Process        proc_;
    ProgressClient progress_;
    std::string    error_code_;    // mã lỗi từ dòng ERROR gần nhất của SWUpdate
};

} // namespace

std::unique_ptr<Installer> make_swupdate_installer() {
    return std::make_unique<SwupdateInstaller>();
}

} // namespace sensornode::ota

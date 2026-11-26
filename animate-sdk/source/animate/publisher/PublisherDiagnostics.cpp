#include "PublisherDiagnostics.h"

#include <array>
#include <cstdlib>
#include <format>

namespace Animate::Publisher {
    namespace {
        constexpr std::array<const char*, static_cast<std::size_t>(PublisherDiagnostics::Stage::Count)> StageNames =
            {"key", "replay", "restore", "replay-remap", "build", "capture", "remap", "finalize"};

        bool VerboseDiagnostics() {
            static const bool enabled = [] {
                const char* value = std::getenv("ANIMATE_SDK_VERBOSE");
                return value && (std::string(value) == "1" || std::string(value) == "true");
            }();
            return enabled;
        }

        void AppendTiming(std::string& result, const char* name, std::chrono::microseconds micros, uint64_t count) {
            if (count == 0)
                return;
            result +=
                std::format("; {}={}/{}", name, std::chrono::duration_cast<std::chrono::milliseconds>(micros), count);
        }
    }

    void PublisherDiagnostics::Reset() {
        for (auto& timing : m_timings) {
            timing.duration.store(Duration::zero());
            timing.count = 0;
        }
    }

    std::string PublisherDiagnostics::Summary() const {
        std::string result;
        for (std::size_t i = 0; i < static_cast<std::size_t>(Stage::Count); ++i) {
            const auto& timing = m_timings[i];
            AppendTiming(result, StageNames[i], timing.duration.load(), timing.count);
        }
        return result.empty() ? std::string("none") : result;
    }

    void PublisherDiagnostics::Report(std::string message) const {
        if (VerboseDiagnostics() && m_sink)
            m_sink(message);
    }

    void PublisherDiagnostics::ReportError(std::string message) const {
        if (m_sink)
            m_sink(message);
    }
}

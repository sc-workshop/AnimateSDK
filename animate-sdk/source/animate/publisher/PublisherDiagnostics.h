#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace Animate::Publisher {
    class PublisherDiagnostics {
    public:
        using Duration = std::chrono::microseconds;
        using Sink = std::function<void(const std::string&)>;

        enum class Stage : std::size_t {
            Key,
            Replay,
            Restore,
            ReplayRemap,
            FreshBuild,
            CommitCapture,
            CommitRemap,
            CommitFinalize,
            Count
        };

        void SetSink(Sink sink) { m_sink = std::move(sink); }

        void Reset();
        std::string Summary() const;

        void Report(std::string message) const;
        void ReportError(std::string message) const;

        static std::chrono::milliseconds Elapsed(std::chrono::steady_clock::time_point start) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        }

        template <typename F>
        decltype(auto) Measure(Stage stage, F&& fn) {
            Timing& timing = m_timings[static_cast<std::size_t>(stage)];
            const auto start = std::chrono::steady_clock::now();
            decltype(auto) result = fn();
            timing.duration.fetch_add(std::chrono::duration_cast<Duration>(std::chrono::steady_clock::now() - start));
            timing.count.fetch_add(1, std::memory_order_relaxed);
            return result;
        }

    private:
        class AtomicDuration {
        public:
            void fetch_add(Duration value) {
                m_value.fetch_add(value.count(), std::memory_order_relaxed);
            }

            Duration load() const {
                return Duration{m_value.load(std::memory_order_relaxed)};
            }

            void store(Duration value) {
                m_value.store(value.count(), std::memory_order_relaxed);
            }

        private:
            std::atomic<Duration::rep> m_value{0};
        };

        struct Timing {
            AtomicDuration duration;
            std::atomic<uint64_t> count {0};
        };

        Timing m_timings[static_cast<std::size_t>(Stage::Count)];
        Sink m_sink;
    };
}

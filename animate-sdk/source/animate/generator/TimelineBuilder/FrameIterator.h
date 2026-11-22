#pragma once

#include "animate/publisher/symbol/LoopingContext.h"

namespace Animate::Publisher {
    /**
     * @brief Maps baked output frames to source timeline frames.
     *
     * The output position is the frame currently being written to the exported movieclip.
     * CurrentFrame() is the source frame that must be read at that position. Those two differ
     * for looping, reverse and hold playback, so callers must never treat the iterator as a
     * monotonically increasing source frame index.
     */
    class FrameIterator {
    public:
        FrameIterator() = default;
        FrameIterator(const LoopingContext& context, uint32_t total_duration);

    public:
        /// True while there are baked output frames left to write.
        bool Active() const;

        /// Number of frames in the baked output timeline.
        uint32_t Duration() const;

        /// Current output frame index.
        uint32_t Position() const { return m_current; }
        uint32_t CurrentFrameIndex() const { return Position(); }

        /// Source frame to read for the current output frame.
        uint32_t CurrentFrame() const;

        /// Source frame for an arbitrary baked output position. Needed to remember where a
        /// graphic was when the timeline switches it to single-frame playback.
        uint32_t MapSourceFrame(uint32_t position) const;

        uint32_t StartFrame() const { return m_start; }
        bool HasEndFrame() const { return m_end != LoopingContext::kUnspecifiedFrame; }
        uint32_t EndFrame() const { return m_end; }

        FrameIterator& operator++();
        operator uint32_t() { return CurrentFrame(); }

    private:
        uint32_t m_current = 0;
        uint32_t m_frameCount = 1;

        uint32_t m_total_duration = 1;
        uint32_t m_start = 0;
        uint32_t m_end = 1;

        LoopingContext::LoopMode m_mode = LoopingContext::LoopMode::ANIMATION_LOOP;
    };
}

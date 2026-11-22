#include "FrameIterator.h"

#include <algorithm>

namespace Animate::Publisher {
    FrameIterator::FrameIterator(const LoopingContext& context, uint32_t total_duration) {
        m_total_duration = total_duration != 0 ? total_duration : 1;
        m_mode = context.GetMode();

        m_start = std::min(context.GetStartFrame(), m_total_duration - 1);

        if (context.GetEndFrame() == LoopingContext::kUnspecifiedFrame) {
            m_end = m_total_duration;
        } else {
            m_end = std::min(context.GetEndFrame(), m_total_duration);
        }

        // Single frame playback always reads one source frame, regardless of the authored end.
        if (m_mode == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME)
            m_end = m_start + 1;

        if (m_end <= m_start)
            m_end = std::min(m_start + 1, m_total_duration);

        if (m_end <= m_start) {
            m_start = 0;
            m_end = m_total_duration;
        }

        m_frameCount = context.HasFrameCount() ? context.GetFrameCount() : (m_end - m_start);
        if (m_frameCount == 0)
            m_frameCount = 1;
    }

    uint32_t FrameIterator::MapSourceFrame(uint32_t position) const {
        const uint32_t length = m_end - m_start;
        if (length <= 1)
            return m_start;

        switch (m_mode) {
            case LoopingContext::LoopMode::ANIMATION_LOOP:
                return m_start + (position % length);

            case LoopingContext::LoopMode::ANIMATION_PLAY_ONCE:
                return std::min(m_start + position, m_end - 1);

            case LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME:
                return m_start;

            case LoopingContext::LoopMode::ANIMATION_PLAY_REVERSE:
                return m_end - 1 - (position % length);

            case LoopingContext::LoopMode::ANIMATION_PLAY_REVERSE_ONCE:
                return position >= length ? m_start : (m_end - 1 - position);
        }

        return m_start + (position % length);
    }

    bool FrameIterator::Active() const {
        return m_current < m_frameCount;
    }

    uint32_t FrameIterator::Duration() const {
        return m_frameCount;
    }

    uint32_t FrameIterator::CurrentFrame() const {
        return MapSourceFrame(m_current);
    }

    FrameIterator& FrameIterator::operator++() {
        if (m_current < m_frameCount)
            ++m_current;
        return *this;
    }
}

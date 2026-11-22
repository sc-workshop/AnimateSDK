#pragma once

#include "AnimateDOM.h"

namespace Animate::Publisher {
    class LoopingContext {
    public:
        using LoopMode = DOM::FrameElement::AnimationLoopMode;

        static constexpr uint32_t kUnspecifiedFrame = 0xFFFFFFFF;

    public:
        LoopingContext(LoopMode mode = LoopMode::ANIMATION_LOOP,
                       uint32_t start = 0,
                       uint32_t end = kUnspecifiedFrame,
                       uint32_t frameCount = kUnspecifiedFrame);
        LoopingContext(DOM::FrameElement::IGraphic* graphic);

    public:
        LoopMode GetMode() const { return m_mode; }
        uint32_t GetStartFrame() const { return m_start_frame; }
        uint32_t GetEndFrame() const { return m_end_frame; }
        uint32_t GetFrameCount() const { return m_frame_count; }

        bool HasEndFrame() const { return m_end_frame != kUnspecifiedFrame; }
        bool HasFrameCount() const { return m_frame_count != kUnspecifiedFrame; }

        /// True when this context changes what the exported timeline must play.
        bool HasPlayback(uint32_t sourceDuration = 0) const;

    private:
        LoopMode m_mode = LoopMode::ANIMATION_LOOP;
        uint32_t m_start_frame = 0;
        uint32_t m_end_frame = kUnspecifiedFrame;
        uint32_t m_frame_count = kUnspecifiedFrame;
    };
}

#include "LoopingContext.h"

#include "animate/publisher/wheelchair/AdobeWheelchair.h"

namespace Animate::Publisher {
    LoopingContext::LoopingContext(LoopMode mode, uint32_t start, uint32_t end, uint32_t frameCount) :
        m_mode(mode),
        m_start_frame(start),
        m_end_frame(end),
        m_frame_count(frameCount) {
    }

    LoopingContext::LoopingContext(DOM::FrameElement::IGraphic* graphic) {
        AdobeWheelchair& wheelchair = AdobeWheelchair::Instance();
        if (!wheelchair.IsWheelchairMoving() || !wheelchair.CPicGraphic_stageFrameEndOffset)
            return;

        // CPicSymbol getters choose authored or clone state from the calling thread. Plugin workers
        // are not registered Animate background threads, so this queue keeps the reads on a single
        // host-call context without claiming main-thread authority.
        // Root preparation stays parallel.
        FCM::PluginModule::Instance().RunOnHostThread([&] {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            DOM::FrameElement::IGraphic* wrapper = graphic;

            uintptr_t* pic_graphic = nullptr;
            // offsets here should be the same across hompilers :hope:
            (*(void (**)(uint8_t*, uintptr_t**))(*((uintptr_t*) wrapper + 4) + 32LL))((uint8_t*) wrapper + 32,
                                                                                       &pic_graphic);
            if (pic_graphic == nullptr)
                return;

            // Getting object vtable
            uintptr_t* pic_graphic_vtable = *(uintptr_t**) pic_graphic;
            // Calling to stageFrameEndOffset
            int64_t end_offset = (*(int64_t (**)(uintptr_t*))(pic_graphic_vtable +
                                                             wheelchair.CPicGraphic_stageFrameEndOffset))(pic_graphic);

            // Getting the rest of props
            graphic->GetLoopMode(m_mode);
            graphic->GetFirstFrameIndex(m_start_frame);
            m_end_frame = (uint32_t) end_offset;
        });
    }

    bool LoopingContext::HasPlayback(uint32_t sourceDuration) const {
        if (HasFrameCount())
            return true;
        if (m_mode != LoopMode::ANIMATION_LOOP || m_start_frame != 0)
            return true;
        if (HasEndFrame() && sourceDuration != 0 && m_end_frame < sourceDuration)
            return true;

        return false;
    }
}

#pragma once

#include "AnimateDOM.h"
#include "AnimateService.h"
#include "AnimateWriter.h"
#include "FrameElements/FilledElement.h"
#include "FrameElements/StaticElementsGroup.h"
#include "FrameIterator.h"
#include "animate/publisher/symbol/LoopingContext.h"
#include "animate/publisher/symbol/SymbolContext.h"

namespace Animate::Publisher {
    class ResourcePublisher;
    class LayerBuilder;
    struct LayerBuilderContext;

    using Matrix_t = DOM::Utils::MATRIX2D;
    using Color_t = DOM::Utils::COLOR_MATRIX;

    struct FrameBuilderElement {
        // Optional symbol context for symbol instances and graphic items
        std::optional<SymbolContext> symbol = std::nullopt;

        // Optional color transform
        std::optional<Color_t> color = std::nullopt;

        // Element instance name
        std::u16string name;

        // Optional basic transforms for each frame element
        std::optional<Matrix_t> matrix = std::nullopt;

        // Element blending
        FCM::BlendMode blend_mode = FCM::BlendMode::NORMAL;

        // Is visible element
        FCM::Boolean visible = true;

        // Count of playing frames
        // Used for optimization purposes to create less object when using looping properties
        uint32_t framesCount = 0;

        // First output position of this baked element and its total output span. Later
        // keyframes inside that span reuse the same element instead of starting a new
        // playback on every source frame.
        uint32_t linkedPosition = LoopingContext::kUnspecifiedFrame;
        uint32_t linkedSpan = 0;
        uint32_t linkedEndFrame = LoopingContext::kUnspecifiedFrame;

        // Element id
        ResourceReference reference;

        // DOM element and keyframe offset used to declare this reference. Filter tweens
        // re-declare the element every output frame and must reuse both.
        FCM::AutoPtr<DOM::FrameElement::IFrameDisplayElement> sourceFrameElement;
        uint32_t declarationOffset = 0;

        // Slot of the element in its source frame. Two unnamed instances of the same
        // symbol are otherwise indistinguishable when a later keyframe reuses a live
        // baked graphic, and one instance can overwrite the other's matrix.
        std::optional<uint32_t> sourceSlot = std::nullopt;

        // Resolved baked playback from the original declaration. Filter tweens re-declare the
        // element every output frame and must not rescan the timeline for a shorter range.
        std::optional<LoopingContext> declaredPlayback;
        uint32_t declaredFrameCount = 0;
        uint32_t declaredVisibleSpan = 0;

        // Last source frame this graphic reached in the previous keyframe. A graphic switched to
        // "single frame" without an explicit firstFrame freezes at the frame it was showing.
        uint32_t lastPlaybackFrame = LoopingContext::kUnspecifiedFrame;

        // Is vector fill or stroke shape
        bool isVector : 1 = false;
    };

    class FrameBuilder {
    public:
        friend LayerBuilder;

        enum class StaticElementsState {
            None = 0,
            Invalid,
            Valid,
        };

    public:
        // A biiig workaround with magic numbers to get instance name from Graphic items
        static std::u16string GetInstanceName(DOM::FrameElement::ISymbolInstance* symbol);

        /// Drops the memoised frame-element interface probes. Call once per document.
        static void ClearInterfaceCache();

    private:
        struct GraphicPlayback {
            // Length of the baked child timeline. Loop modes export one loop cycle.
            // Play-once modes include the hold frames needed for the on-stage span.
            LoopingContext looping;
            uint32_t bakedFrameCount = 0;

            // How long the parent keeps this element on stage.
            uint32_t visibleSpan = 0;
        };

        SymbolContext& m_symbol;
        LayerBuilderContext& m_builder;
        ResourcePublisher& m_resources;
        LayerBuilder& m_layer_builder;

        // Current keyframe duration
        uint32_t m_duration = 0;

        // Current keyframe position [0 - m_duration]
        uint32_t m_position = 0;

        // Frame label
        std::u16string m_label;

        // Frame elements
        std::vector<FrameBuilderElement> m_elements;

        // Elements from the frame immediately before the last Update(). Needed to inherit the
        // reached source frame when a graphic changes to single-frame playback.
        std::vector<FrameBuilderElement> m_previousElements;

        // Tweeners
        FCM::AutoPtr<DOM::ITween> m_base_tween = nullptr;

        FCM::AutoPtr<DOM::Service::Tween::IGeometricTweener> m_matrix_tweener = nullptr;
        FCM::AutoPtr<DOM::Service::Tween::IColorTweener> m_color_tweener = nullptr;
        FCM::AutoPtr<DOM::Service::Tween::IShapeTweener> m_shape_tweener = nullptr;
        FCM::AutoPtr<DOM::Service::Tween::IFilterTweener> m_filter_tweener = nullptr;

        // Current frame
        // Mostly for child layers feature
        FCM::AutoPtr<DOM::IFrame1> m_frame = nullptr;

        // Array of raw frame elements wrappers
        FCM::FCMListPtr m_frame_elements;

        // Graphic Batching state for filled shapes and sprites
        StaticElementsState m_static_state = StaticElementsState::None; // State of current frame
        StaticElementsState m_keyframe_static_state =
            StaticElementsState::Valid;        // State of whole keyframe for early out
        StaticElementsGroup m_static_elements; // Array of sprites and filled shapes gathered for batch process

    public:
        FrameBuilder(SymbolContext& symbol, LayerBuilder& layer, LayerBuilderContext& builder,
                     ResourcePublisher& resources) :
            m_resources(resources),
            m_symbol(symbol),
            m_builder(builder),
            m_layer_builder(layer) {};

        void Update(FCM::AutoPtr<DOM::IFrame> frame, uint32_t offset = 0);

        void UpdateFrameElements(uint32_t offset = 0);

        void UpdateShapeTweener();

        void ReleaseFrameElement(SharedMovieclipWriter& writer, FrameBuilderElement& element);

        void operator()(SharedMovieclipWriter& writer);

        bool FlushMask() const { return !m_elements.empty() || !m_static_elements.Empty(); }

        void Next();

        uint32_t Duration() const { return m_duration; }

        uint32_t Position() const { return m_position; }

        StaticElementsState StaticElementsState() const { return m_static_state; }

        operator bool() const { return m_duration > m_position; }

        bool operator==(const FrameBuilder& builder) const;

        const StaticElementsGroup& StaticElements() const { return m_static_elements; }

        void ApplyName(SharedMovieclipWriter& writer) const {
            if (!m_label.empty()) {
                writer.SetLabel(m_label);
            }
        }

        void ReleaseStatic(const std::u16string& name);
        void InheritStatic(const FrameBuilder& frame);

        bool IsStatic() const;
        bool IsAnimated() const;

        void Reset();

    private:
        void InvalidateStaticState();

        void DeclareFrameElements(FCM::FCMListPtr frameElements, std::optional<Matrix_t> base_transform = std::nullopt,
                                  bool reverse = false, uint32_t offset = 0);

        void DeclareFrameElement(const FCM::AutoPtr<DOM::FrameElement::IFrameDisplayElement>& frameElement,
                                 uint32_t existingElementsCount, FrameBuilderElement& element,
                                 std::optional<Matrix_t> base_transform = std::nullopt, uint32_t offset = 0,
                                 std::optional<LoopingContext> playbackOverride = std::nullopt,
                                 std::optional<FCM::FCMListPtr> filtersOverride = std::nullopt,
                                 std::optional<uint32_t> sourceSlot = std::nullopt);

        uint32_t GetSymbolDuration(const SymbolContext& symbol,
                                   const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& symbolItem);

        GraphicPlayback ResolveGraphicPlayback(const SymbolContext& symbol, const LoopingContext& raw,
                                               const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& symbolItem,
                                               uint32_t offset);
    };
}
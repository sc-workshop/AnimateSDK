#include "LayerBuilder.h"

#include "animate/publisher/ResourcePublisher.h"

namespace Animate::Publisher {
    namespace {
        // Marks symbols and static groups generated while a mask layer is active.
        // The flag must be scoped to that layer only so normal siblings keep their
        // authored fill colors and do not inherit stencil-only rendering.
        class MaskContentScope {
        public:
            explicit MaskContentScope(SymbolContext& target, bool enabled) :
                symbol(target),
                previous(target.isMaskContent) {
                symbol.isMaskContent = enabled;
            }

            ~MaskContentScope() { symbol.isMaskContent = previous; }

            MaskContentScope(const MaskContentScope&) = delete;
            MaskContentScope& operator=(const MaskContentScope&) = delete;

        private:
            SymbolContext& symbol;
            bool previous;
        };
    }

    LayerBuilder::LayerBuilder(LayerBuilderContext& context, FCM::AutoPtr<DOM::ILayer2> layer, uint32_t duration,
                               ResourcePublisher& resources, SymbolContext& symbol) :
        m_context(context),
        m_symbol(symbol),
        m_duration(duration),
        m_layer(layer),
        m_resources(resources),
        frameBuilder(symbol, *this, context, resources) {
        FCM::AutoPtr<FCM::IFCMUnknown> unknownLayer;
        {
            FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);

            layer->GetLayerType(unknownLayer.m_Ptr);
            FCM::AutoPtr<DOM::Layer::ILayerNormal> normal_layer = unknownLayer;

            normal_layer->GetKeyFrames(m_keyframes.m_Ptr);
            m_keyframes->Count(m_keyframeCount);
        }

        // Position on the first source frame the baked playback asks for.
        if (context.iterator.Position() != 0 || context.iterator.CurrentFrame() != 0) {
            UpdateFrameTo(context.iterator.CurrentFrame());
        } else {
            UpdateFrame();
        }
        m_lastSourceFrame = context.iterator.CurrentFrame();

        FCM::AutoPtr<DOM::Layer::ILayerMask> maskLayer = unknownLayer;
        if (maskLayer) {
            FCM::FCMListPtr maskedLayers;
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                maskLayer->GetChildren(maskedLayers.m_Ptr);
            }

            maskContext = wk::CreateRef<MaskedLayerContext>();

            // Copy local iterator to masked layers context
            maskContext->context.iterator = context.iterator;

            SymbolGenerator::GetLayerBuilder(m_symbol,
                                             maskContext->context,
                                             maskedLayers,
                                             m_resources,
                                             maskContext->layers);
        }
    }

    void LayerBuilder::UpdateFrameTo(uint32_t target_frame) {
        uint32_t total_duration = 0;
        for (uint32_t i = 0; m_keyframeCount > i; i++) {
            FCM::AutoPtr<DOM::IFrame> frame = m_keyframes[i];
            uint32_t frame_duration = 0;
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                frame->GetDuration(frame_duration);
            }

            if (total_duration + frame_duration > target_frame) {
                m_keyframeIndex = i;
                UpdateFrame(target_frame - total_duration);
                break;
            }

            total_duration += frame_duration;
        }
    }

    void LayerBuilder::UpdateFrame(uint32_t offset) {
        FCM::AutoPtr<DOM::IFrame> frame = m_keyframes[m_keyframeIndex];
        frameBuilder.Update(frame, offset);
    }

    void LayerBuilder::AddModifier(SharedMovieclipWriter& writer, MaskedLayerState type) {
        ResourceReference reference = m_resources.AddModifier(type);

        DisplayObjectProperties properties;
        writer.AddFrameElement(reference, properties, u"", std::nullopt, std::nullopt);
    }

    void LayerBuilder::Next() {
        if (!m_context.iterator.Active())
            return;

        // A baked playback may repeat a source frame, wrap to the beginning or walk backwards.
        // Reposition the DOM reader whenever the source frame changes. A repeated source frame is
        // a hold (play-once/single-frame tails or a short loop range), so the current keyframe and
        // tween state must stay exactly where they are.
        const uint32_t sourceFrame = m_context.iterator.CurrentFrame();
        if (sourceFrame == m_lastSourceFrame)
            return;

        frameBuilder.Next();
        m_context.frameUpdated = true;
        UpdateFrameTo(sourceFrame);
        m_lastSourceFrame = sourceFrame;
    }

    void LayerBuilder::operator()(SharedMovieclipWriter& writer) {
        frameBuilder(writer);
    }

    bool LayerBuilder::ShouldReleaseStatic(const LayerBuilder& next_layer) const {
        // Mask content must be emitted between MASK_LAYER and MASKED_LAYERS modifiers.
        // Inheriting it into the next layer would fold the mask into a shared static
        // group written after the whole masked hierarchy.
        if (IsMaskLayer())
            return true;

        // Cant batch with masked layers
        if (next_layer.IsMaskLayer())
            return true;

        // Cant batch when layer is animated and may have different keyframes
        if (next_layer.frameBuilder.IsAnimated())
            return true;

        // Cant batch when layers frames has different properties
        if (frameBuilder != next_layer.frameBuilder)
            return true;

        // Cant batch when frame builder contains invalid for batching elements
        if (next_layer.frameBuilder.StaticElementsState() == FrameBuilder::StaticElementsState::Invalid)
            return true;

        // Success
        return false;
    }

    void LayerBuilder::ReleaseStatic() {
        frameBuilder.ReleaseStatic(std::u16string(u""));
    }

    bool LayerBuilder::IsStatic() const {
        if (m_keyframeCount > 1 && m_context.iterator.Duration() > 1)
            return false;

        if (IsMaskLayer())
            return false;

        return frameBuilder.IsStatic();
    }

    void LayerBuilder::ProcessLayerFrame(LayerBuilderContext& context, std::vector<LayerBuilder>& layers,
                                         SharedMovieclipWriter& writer, size_t layer_index, size_t next_layer_index,
                                         bool is_last_layer) {
        LayerBuilder& layer = layers[layer_index];
        if (layer) {
            if (!is_last_layer) {
                LayerBuilder& next_layer = layers[next_layer_index];
                if (layer.ShouldReleaseStatic(next_layer)) {
                    layer.ReleaseStatic();
                } else if (context.frameUpdated) {
                    next_layer.InheritStatic(layer);
                }
            }

            if (layer.IsHoldStatic()) {
                // Release static only in case if frame on some of layer builders is actually updated
                if (is_last_layer && context.frameUpdated) {
                    layer.ReleaseStatic();
                }
            }

            layer.frameBuilder.ApplyName(writer);
            layer(writer);
        }
    }

    void LayerBuilder::ProcessLayers(SymbolContext& context, LayerBuilderContext& build_context,
                                     std::vector<LayerBuilder>& layers, SharedMovieclipWriter& writer) {
        size_t layer_index = layers.size();
        for (size_t i = 0; layers.size() > i; i++) {
            size_t current_layer_index = --layer_index;
            size_t next_layer_index = layer_index - 1;

            LayerBuilder& current_layer = layers[current_layer_index];
            if (current_layer) {
                const bool is_mask_layer = current_layer.IsMaskLayer();
                // An empty mask keyframe is no mask at all in Animate. The masked children must
                // still render, but without MASK/MASKED modifiers that would hide them.
                const bool has_mask = is_mask_layer && current_layer.frameBuilder.FlushMask();
                bool last_layer = current_layer_index == 0;

                // Trying to find next layer index
                if (!last_layer) {
                    while (true) {
                        LayerBuilder& next_layer = layers[next_layer_index];

                        if (next_layer)
                            break;

                        if (next_layer_index == 0) {
                            last_layer = true;
                            break;
                        }

                        next_layer_index--;
                    }
                }

                // Notifying about mask layers
                if (has_mask)
                    current_layer.AddModifier(writer, MaskedLayerState::MASK_LAYER);

                // Mask content must be built as a stencil-only variant. The scoped flag
                // reaches nested symbols and inline static groups but cannot leak into
                // normal siblings.
                if (is_mask_layer) {
                    MaskContentScope scope(current_layer.m_symbol, true);
                    LayerBuilder::ProcessLayerFrame(build_context,
                                                    layers,
                                                    writer,
                                                    current_layer_index,
                                                    next_layer_index,
                                                    last_layer);
                } else {
                    LayerBuilder::ProcessLayerFrame(build_context,
                                                    layers,
                                                    writer,
                                                    current_layer_index,
                                                    next_layer_index,
                                                    last_layer);
                }

                if (is_mask_layer) {
                    // Masked children always render. Modifiers wrap them only when the mask
                    // keyframe actually has content on this frame.
                    if (has_mask)
                        current_layer.AddModifier(writer, MaskedLayerState::MASKED_LAYERS);
                    LayerBuilder::ProcessLayers(context,
                                                current_layer.maskContext->context,
                                                current_layer.maskContext->layers,
                                                writer);
                    if (has_mask)
                        current_layer.AddModifier(writer, MaskedLayerState::MASKED_LAYERS_END);
                }
            } else {
                if (current_layer.IsMaskLayer() && !current_layer.maskContext->layers.empty()) {
                    LayerBuilder::ProcessLayers(context,
                                                current_layer.maskContext->context,
                                                current_layer.maskContext->layers,
                                                writer);
                }
            }
        }
    }

    void LayerBuilder::BuildLayers(SymbolContext& symbol, LayerBuilderContext& build_context,
                                   std::vector<LayerBuilder>& layers, SharedMovieclipWriter& writer) {
        while (build_context.iterator.Active()) {
            LayerBuilder::ProcessLayers(symbol, build_context, layers, writer);

            // Update timeline context state
            for (auto& layer : layers) {
                if (layer.IsMaskLayer())
                    ++layer.maskContext->context.iterator;
            }
            ++build_context.iterator;

            // Update layers state
            build_context.frameUpdated = false;
            for (LayerBuilder& layer : layers) {
                if (layer) {
                    layer.Next();
                }

                if (layer.IsMaskLayer()) {
                    for (LayerBuilder& maskedLayer : layer.maskContext->layers) {
                        maskedLayer.Next();
                    }
                }
            }
            writer.Next();
        }
    }

    const std::optional<StaticElementsGroup> LayerBuilder::BuildStaticLayers(std::vector<LayerBuilder>& layers) {
        size_t layer_index = layers.size();
        for (size_t i = 0; layers.size() > i; i++) {
            size_t current_layer_index = --layer_index;
            size_t next_layer_index = layer_index - 1;
            bool lastLayer = current_layer_index == 0;

            LayerBuilder& current_layer = layers[current_layer_index];
            if (!lastLayer) {
                LayerBuilder& next_layer = layers[next_layer_index];
                next_layer.InheritStatic(current_layer);
            } else {
                return current_layer.frameBuilder.StaticElements();
            }
        }

        return std::nullopt;
    }
}
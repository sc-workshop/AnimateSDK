#include "SymbolGenerator.h"

#include "animate/publisher/ResourcePublisher.h"
#include "animate/publisher/symbol/SlicingContext.h"

namespace Animate::Publisher {
    void SymbolGenerator::GetLayerBuilder(SymbolContext& symbol, LayerBuilderContext& context, FCM::FCMListPtr& layers,
                                          ResourcePublisher& resources, std::vector<LayerBuilder>& result) {
        uint32_t layerCount = 0;
        {
            FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
            layers->Count(layerCount);
        }

        uint32_t totalLayersCount = 0;
        GetLayerCount(layers, totalLayersCount);
        result.reserve(totalLayersCount);

        for (uint32_t i = 0; layerCount > i; i++) {
            FCM::AutoPtr<DOM::ILayer2> layer;
            FCM::AutoPtr<FCM::IFCMUnknown> unknownLayer;
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                layer = layers[i];
                if (layer)
                    layer->GetLayerType(unknownLayer.m_Ptr);
            }

            if (!layer) {
                continue;
            }

            FCM::AutoPtr<DOM::Layer::ILayerNormal> normalLayer = unknownLayer;
            FCM::AutoPtr<DOM::Layer::ILayerGuide> guideLayer = unknownLayer;
            FCM::AutoPtr<DOM::Layer::ILayerFolder> folderLayer = unknownLayer;

            if (folderLayer) {
                FCM::FCMListPtr folderLayers;
                {
                    FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                    folderLayer->GetChildren(folderLayers.m_Ptr);
                }

                SymbolGenerator::GetLayerBuilder(symbol, context, folderLayers, resources, result);
                continue;
            } else if (guideLayer) {
                FCM::FCMListPtr guideChildren;
                {
                    FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                    guideLayer->GetChildren(guideChildren.m_Ptr);
                }

                SymbolGenerator::GetLayerBuilder(symbol, context, guideChildren, resources, result);
                continue;
            } else if (normalLayer) {
                uint32_t duration = 0;
                {
                    FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                    normalLayer->GetTotalDuration(duration);
                }
                if (duration <= 0)
                    continue;

                result.emplace_back(context, layer, duration, resources, symbol);
            }
        }
    }

    void SymbolGenerator::GetLayerCount(FCM::FCMListPtr& layers, uint32_t& count) {
        uint32_t layerCount = 0;
        {
            FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
            layers->Count(layerCount);
        }

        for (uint32_t i = 0; layerCount > i; i++) {
            FCM::AutoPtr<DOM::ILayer2> layer;
            FCM::AutoPtr<FCM::IFCMUnknown> unknownLayer;
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                layer = layers[i];
                if (layer)
                    layer->GetLayerType(unknownLayer.m_Ptr);
            }

            if (!layer) {
                continue;
            }

            FCM::AutoPtr<DOM::Layer::ILayerMask> maskedLayer = unknownLayer;
            FCM::AutoPtr<DOM::Layer::ILayerGuide> guideLayer = unknownLayer;
            FCM::AutoPtr<DOM::Layer::ILayerFolder> folderLayer = unknownLayer;

            FCM::FCMListPtr subLayers;
            if (folderLayer) {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                folderLayer->GetChildren(subLayers.m_Ptr);
            } else if (guideLayer) {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                guideLayer->GetChildren(subLayers.m_Ptr);
            } else if (maskedLayer) {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                maskedLayer->GetChildren(subLayers.m_Ptr);
                count++;
            } else {
                count++;
                continue;
            }

            if (subLayers)
                GetLayerCount(subLayers, count);
        }
    };

    wk::Ref<IDisplayObjectWriter> SymbolGenerator::Generate(SymbolContext& symbol,
                                                            FCM::AutoPtr<DOM::ITimeline1> timeline, bool required) {
        FCM::Result status;

        // Parsing layers data
        uint32_t duration = symbol.duration;
        if (duration == 0) {
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                status = timeline->GetMaxFrameCount(duration);
            }
            if (FCM_FAILURE_CODE(status) || duration == 0) {
                return nullptr;
            }
        }

        SlicingContext slice_scaling = SlicingContext(timeline);
        if (slice_scaling.IsEnabled()) {
            symbol.slicing = slice_scaling;
        }

        FCM::FCMListPtr layersList;
        {
            FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
            status = timeline->GetLayers(layersList.m_Ptr);
        }
        if (FCM_FAILURE_CODE(status) || !layersList) {
            return nullptr;
        }

        // Creating build context and creating builder wrapper
        LayerBuilderContext context;
        context.iterator = FrameIterator(symbol.looping, duration);
        if (!context.iterator.Active()) {
            return nullptr;
        }

        std::vector<LayerBuilder> layers;
        SymbolGenerator::GetLayerBuilder(symbol, context, layersList, m_resources, layers);

        // A baked playback has its own frame sequence. Collapsing it into a static shape would
        // lose loop/reverse/hold behaviour even when every source frame is visually identical.
        bool isStatic = (!required && symbol.linkage_name.empty()) && !symbol.slicing.IsEnabled() &&
                        !symbol.looping.HasPlayback(duration);
        if (isStatic) {
            for (LayerBuilder& layer : layers) {
                if (!layer.IsStatic()) {
                    isStatic = false;
                    break;
                }
            }
        }

        // Trying to guess if we can use that symbol as a static shape
        if (isStatic) {
            wk::Ref<SharedShapeWriter> shape = m_resources.m_writer.AddShape(symbol);
            const auto group = LayerBuilder::BuildStaticLayers(layers);
            if (group.has_value()) {
                shape->AddGroup(symbol, group.value());
            }

            return shape;
        } else {
            wk::Ref<SharedMovieclipWriter> movieclip = m_resources.m_writer.AddMovieclip(symbol);
            movieclip->InitializeTimeline(m_resources.document_fps, context.iterator.Duration());
            LayerBuilder::BuildLayers(symbol, context, layers, *movieclip);

            return movieclip;
        }
    }
}
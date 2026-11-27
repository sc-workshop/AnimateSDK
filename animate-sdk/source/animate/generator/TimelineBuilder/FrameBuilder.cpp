#include "FrameBuilder.h"

#include "LayerBuilder.h"
#include "animate/publisher/ResourcePublisher.h"
#include "animate/publisher/wheelchair/AdobeWheelchair.h"

#include <algorithm>
#include <format>
#include <memory>
#include <mutex>
#include <ranges>
#include <string>
#include <unordered_map>

namespace Animate::Publisher {
    namespace {
        using namespace Animate::DOM::FrameElement;

        /**
         * @brief The interfaces a frame element supports, probed once per element object.
         *
         * There is no "what kind of element is this" call in the DOM, so the builder has to ask
         * for every candidate interface ("guess who i am"). Each of those probes is a
         * QueryInterface plus a Release, and both take the process-wide host lock, so the same
         * element was costing ~20 host-lock acquisitions every time it appeared in a frame.
         * Elements are immutable during a publish and are revisited across the timeline builds
         * (4 568 builds for 2 119 names), so the answers are memoised per element object.
         *
         * The cache holds references, so a cached pointer stays valid even if the host drops its
         * own reference. It is cleared once per document, while the document is still open.
         */
        struct FrameElementInterfaces {
            explicit FrameElementInterfaces(const FCM::AutoPtr<IFrameDisplayElement>& element) :
                instance(element),
                filterable(element),
                classic_text(element),
                movie_clip(element),
                symbol_instance(element),
                shape(element),
                graphic(element),
                group(element) {}

            FCM::AutoPtr<IInstance> instance;
            FCM::AutoPtr<DOM::IFilterable> filterable;
            FCM::AutoPtr<IClassicText> classic_text;
            FCM::AutoPtr<IMovieClip> movie_clip;
            FCM::AutoPtr<ISymbolInstance> symbol_instance;
            FCM::AutoPtr<IShape> shape;
            FCM::AutoPtr<IGraphic> graphic;
            FCM::AutoPtr<IGroup> group;
        };

        std::mutex& ElementInterfaceMutex() {
            static std::mutex mutex;
            return mutex;
        }

        std::unordered_map<const void*, std::unique_ptr<FrameElementInterfaces>>& ElementInterfaceCache() {
            static std::unordered_map<const void*, std::unique_ptr<FrameElementInterfaces>> cache;
            return cache;
        }

        const FrameElementInterfaces& GetFrameElementInterfaces(const FCM::AutoPtr<IFrameDisplayElement>& element) {
            const void* key = element.m_Ptr;

            {
                std::lock_guard<std::mutex> lock(ElementInterfaceMutex());
                auto cached = ElementInterfaceCache().find(key);
                if (cached != ElementInterfaceCache().end())
                    return *cached->second;
            }

            // Probing takes the host lock, so it must not run while holding the cache mutex:
            // every other host call site takes those locks in the opposite order.
            auto built = std::make_unique<FrameElementInterfaces>(element);

            std::lock_guard<std::mutex> lock(ElementInterfaceMutex());
            auto inserted = ElementInterfaceCache().emplace(key, std::move(built));
            return *inserted.first->second;
        }

        // GetLibraryItem() resolves CLibraryItem::FindInLibrary() through the host vtable.
        // Plugin workers are not registered Animate background threads, so this queue only keeps
        // the read on one consistent host-call context; it does not claim main-thread
        // clone-state authority. Root preparation stays parallel.
        FCM::AutoPtr<DOM::ILibraryItem> GetLibraryItem(DOM::FrameElement::IInstance* instance) {
            FCM::AutoPtr<DOM::ILibraryItem> item;
            FCM::PluginModule::Instance().RunOnHostThread([&] {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                instance->GetLibraryItem(item.m_Ptr);
            });
            return item;
        }
    } // namespace

    void FrameBuilder::ClearInterfaceCache() {
        // Releasing the cached references is a host operation, so do it without the cache mutex
        // held: a destructor that calls back into the host would otherwise invert the lock order.
        std::unordered_map<const void*, std::unique_ptr<FrameElementInterfaces>> released;
        {
            std::lock_guard<std::mutex> lock(ElementInterfaceMutex());
            released.swap(ElementInterfaceCache());
        }
    }

    std::u16string FrameBuilder::GetInstanceName(DOM::FrameElement::ISymbolInstance* item) {
        // This workaround calls into native Animate code and reads host-owned strings. Without
        // the same per-call gate used by the DOM path, parallel root preparation could observe
        // a half-updated name string and turn a named instance into an unnamed one. That changes
        // the required flag and therefore the static/movieclip choice.
        FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);

        AdobeWheelchair& wheelchair = AdobeWheelchair::Instance();
        if (!wheelchair.CPicObj_IsButton || !wheelchair.CPicSprite_GetName)
            return u"";
        const char16_t* instanceName = 0;

        std::uintptr_t page;
        {
            std::uintptr_t wrapper = (std::uintptr_t) item;
            std::uintptr_t nativeWrapper = wrapper + 24;
            using GetObjectFN = void (*)(std::uintptr_t, std::uintptr_t&);
            GetObjectFN getObject = *(GetObjectFN*) (*(std::uintptr_t*) (nativeWrapper) + 32);
            getObject(nativeWrapper, page);
        }

        bool isButton;
        {
            using CPicObjIsButtonFN = bool (*)(std::uintptr_t);
            CPicObjIsButtonFN CPicObj_IsButton =
                *(CPicObjIsButtonFN*) (*(std::uintptr_t*) (page) + wheelchair.CPicObj_IsButton);
            isButton = CPicObj_IsButton(page);
        }

        if (isButton) {
            throw FCM::FCMPluginException(FCM::FCMPluginException::Reason::BUTTON_UNSUPPORTED);
        } else {
            // CPicSprite::GetName

            std::uintptr_t propertyInstance = page + wheelchair.CPicSprite_GetName;

            // CPropertyInstance::GetName

            // CString aka
            // std::basic_string<wchar_t,std::char_traits<wchar_t>,dvacore::allocator::STLAllocator<wchar_t>>*
            std::uintptr_t instanceNameString = propertyInstance + 24;

#if defined(_WINDOWS)
            // Checking for SBO
            size_t instanceNameLength = *(size_t*) (instanceNameString + 16);

            // Is local allocated
            if (instanceNameLength < 8) {
                instanceName = (const char16_t*) instanceNameString;
            }

            // Else take from heap
            else {
                instanceName = *(const char16_t**) instanceNameString;
            }

#elif defined(__APPLE__)
            uint8_t flags = *(uint8_t*) (instanceNameString);

            if (flags & 1) {
                // Long string. fields[1] is the host size field and fields[2] is the data.
                const uint64_t* fields = reinterpret_cast<const uint64_t*>(instanceNameString);
                instanceName = reinterpret_cast<const char16_t*>(fields[2]);
            } else {
                // Short string. The upper seven flag bits hold the length.
                instanceName = reinterpret_cast<const char16_t*>((uint8_t*) instanceNameString + 2);
            }
#endif
        }

        return std::u16string((const char16_t*) instanceName);
    }

    void FrameBuilder::Reset() {
        m_duration = 0;
        m_label.clear();
        m_static_elements.Clear();

        // Keep the outgoing frame long enough for a following single-frame keyframe to inherit
        // the source frame its graphics had reached.
        m_previousElements = m_elements;
        std::erase_if(m_elements, [](const FrameBuilderElement& element) { return element.framesCount == 0; });

        m_base_tween = nullptr;
        m_matrix_tweener = nullptr;
        m_color_tweener = nullptr;
        m_shape_tweener = nullptr;
    }

    void FrameBuilder::Update(FCM::AutoPtr<DOM::IFrame> frame, uint32_t offset) {
        FCM::PluginModule& context = FCM::PluginModule::Instance();
        Reset();

        m_position = offset;

        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);

            // Frame Label
            {
                DOM::KeyFrameLabelType labelType = DOM::KeyFrameLabelType::KEY_FRAME_LABEL_NONE;
                frame->GetLabelType(labelType);
                if (labelType == DOM::KeyFrameLabelType::KEY_FRAME_LABEL_NAME) {
                    m_label = context.falloc->GetString16(frame.m_Ptr, &DOM::IFrame::GetLabel);
                }
            }

            // Frame Duration
            frame->GetDuration(m_duration);

            // Animation Tween
            {
                frame->GetTween(m_base_tween.m_Ptr);
                if (m_base_tween) {
                    FCM::PIFCMDictionary tweenerDict;
                    m_base_tween->GetTweenedProperties(tweenerDict);

                    FCM::FCMGUID matrixGuid;
                    FCM::FCMGUID colorGuid;
                    FCM::FCMGUID shapeGuid;
                    FCM::FCMGUID filterGuid;

                    auto checkTweener = [&tweenerDict](FCM::String8Key key, FCM::FCMGUID& result) {
                        FCM::U_Int32 valueLen;
                        FCM::FCMDictRecTypeID type;

                        FCM::Result res = tweenerDict->GetInfo(key, type, valueLen);
                        if (FCM_FAILURE_CODE(res)) {
                            return false;
                        }

                        res = tweenerDict->Get(key, type, (FCM::PVoid) &result, valueLen);
                        if (FCM_FAILURE_CODE(res)) {
                            return false;
                        }

                        return true;
                    };

                    bool hasMatrixTweener = checkTweener(DOM::Service::Tween::kDOMGeometricProperty, matrixGuid);
                    bool hasColorTweener = checkTweener(DOM::Service::Tween::kDOMColorProperty, colorGuid);
                    bool hasShapeTweener = checkTweener(DOM::Service::Tween::kDOMShapeProperty, shapeGuid);
                    bool hasFilterTweener = checkTweener(DOM::Service::Tween::kDOMFilterProperty, filterGuid);

                    FCM::AutoPtr<DOM::Service::Tween::ITweenerService> TweenerService =
                        context.GetService<DOM::Service::Tween::ITweenerService>(DOM::Service::Tween::TWEENER_SERVICE);

                    FCM::AutoPtr<FCM::IFCMUnknown> unknownTweener;
                    if (hasMatrixTweener) {
                        TweenerService->GetTweener(matrixGuid, nullptr, unknownTweener.m_Ptr);
                        m_matrix_tweener = unknownTweener;
                    }
                    if (hasColorTweener) {
                        TweenerService->GetTweener(colorGuid, nullptr, unknownTweener.m_Ptr);
                        m_color_tweener = unknownTweener;
                    }
                    if (hasShapeTweener) {
                        TweenerService->GetTweener(shapeGuid, nullptr, unknownTweener.m_Ptr);
                        m_shape_tweener = unknownTweener;
                    }
                    if (hasFilterTweener) {
                        TweenerService->GetTweener(filterGuid, nullptr, unknownTweener.m_Ptr);
                        m_filter_tweener = unknownTweener;
                    }
                }
            }
        }

        // Update current frame
        m_frame = frame;

        // Update all frame children elements
        UpdateFrameElements(offset);

        // Update shape tweener if exists
        UpdateShapeTweener();
    }

    void FrameBuilder::UpdateFrameElements(uint32_t offset) {
        m_frame_elements = FCM::FCMListPtr();
        {
            FCM::PluginModule::HostGate host_gate(FCM::PluginModule::HostScope::Frames);
            m_frame->GetFrameElementsByType(DOM::FrameElement::IID_IFRAME_DISPLAY_ELEMENT, m_frame_elements.m_Ptr);
        }

        // Add child elements to processing queue
        DeclareFrameElements(m_frame_elements, std::nullopt, false, offset);
    }

    void FrameBuilder::UpdateShapeTweener() {
        if (!m_shape_tweener)
            return;

        m_static_elements.Clear();
        FCM::AutoPtr<DOM::FrameElement::IShape> filledShape = nullptr;
        {
            FCM::PluginModule::HostGate shape_gate(FCM::PluginModule::HostScope::Shape);
            m_shape_tweener->GetShape(m_base_tween, m_position, filledShape.m_Ptr);
        }

        if (filledShape) {
            // Remove all previous elements
            m_elements.clear();

            // Update states and add filled shape to queue
            m_static_state = FrameBuilder::StaticElementsState::Valid;
            m_static_elements.AddFilledElement(m_symbol, filledShape);
            m_builder.frameUpdated = true;
        }
    }

    void FrameBuilder::ReleaseFrameElement(SharedMovieclipWriter& writer, FrameBuilderElement& element) {
        FCM::AutoPtr<DOM::ILayer> rigging_layer = nullptr;
        FCM::BlendMode blend = element.blend_mode;
        bool visible = (bool) element.visible;
        std::optional<Matrix_t> matrix = element.matrix;
        std::optional<Color_t> color = element.color;

        FCM::BlendMode frame_blend;
        Color_t frame_color;
        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            m_layer_builder.m_layer->GetColorTransformAtFrame(m_builder.iterator, frame_color);
            m_layer_builder.m_layer->GetBlendModeAtFrame(m_builder.iterator, frame_blend);

            if (matrix.has_value()) {
                if (m_matrix_tweener) {
                    DOM::Utils::MATRIX2D transform_matrix;
                    m_matrix_tweener->GetGeometricTransform(m_base_tween, m_position, transform_matrix);

                    *matrix = *matrix * transform_matrix;
                }
            } else if (m_matrix_tweener) {
                matrix = DOM::Utils::MATRIX2D();
                m_matrix_tweener->GetGeometricTransform(m_base_tween, m_position, *matrix);
            }

            if (m_frame) {
                m_frame->GetRigParent(m_position, rigging_layer.m_Ptr);
            }

            if (rigging_layer) {
                DOM::Utils::RIG_PROPERTIES props;
                uint32_t position = m_builder.iterator;
                m_frame->GetRigProperties(position, props);
                matrix = *matrix * props.matrix;
            }

            // The color tweener is an FCM service. Its host path calls CPicFrame::FrameNum(),
            // which can call CPicLayer::UpdateFrames(), and GetKeyObject(), which lazily writes
            // an observer link into the frame. Both mutate document-owned state, so this call
            // needs the same Elements gate as the neighbouring tween reads.
            if (frame_color.Identity()) {
                if (m_color_tweener) {
                    color = DOM::Utils::COLOR_MATRIX();
                    m_color_tweener->GetColorMatrix(m_base_tween, m_position, *color);
                }
            } else {
                color = frame_color;
            }
        }

        if (frame_blend != FCM::BlendMode::NORMAL) {
            blend = frame_blend;
        }

        DisplayObjectProperties properties;
        properties.blend_mode = blend;
        properties.visible = visible;
        writer.AddFrameElement(element.reference, properties, element.name, matrix, color);
    }

    void FrameBuilder::operator()(SharedMovieclipWriter& writer) {
        uint32_t i = (uint32_t) m_elements.size();
        for (uint32_t elementIndex = 0; m_elements.size() > elementIndex; elementIndex++) {
            i--;

            FrameBuilderElement& element = m_elements[i];
            FCM::FCMListPtr filters;
            if (m_filter_tweener) {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                m_filter_tweener->GetFilters(m_base_tween, m_position, filters.m_Ptr);
            }

            if (m_filter_tweener && filters && element.sourceFrameElement) {
                // Re-Declare element with applied filters. Use the DOM element and keyframe
                // offset that originally produced this reference, otherwise a linked graphic
                // would be rebuilt from the wrong baked start. Preserve the live run state:
                // re-declaration must not restart a baked element's lifetime.
                const std::u16string name = element.name;
                const std::optional<Matrix_t> matrix = element.matrix;
                const std::optional<Color_t> color = element.color;
                const FCM::BlendMode blendMode = element.blend_mode;
                const FCM::Boolean visible = element.visible;
                const uint32_t framesCount = element.framesCount;
                const uint32_t linkedPosition = element.linkedPosition;
                const uint32_t linkedSpan = element.linkedSpan;
                const uint32_t linkedEndFrame = element.linkedEndFrame;

                DeclareFrameElement(element.sourceFrameElement,
                                    0,
                                    element,
                                    std::nullopt,
                                    element.declarationOffset,
                                    element.declaredPlayback,
                                    filters);

                element.name = name;
                element.matrix = matrix;
                element.color = color;
                element.blend_mode = blendMode;
                element.visible = visible;
                element.framesCount = framesCount;
                element.linkedPosition = linkedPosition;
                element.linkedSpan = linkedSpan;
                element.linkedEndFrame = linkedEndFrame;
            }

            // Single frame copy can be empty or invalid, so check reference and skip if it is null
            if (!element.reference)
                continue;

            // Release element to writer
            ReleaseFrameElement(writer, element);

            // Remember which source frame this graphic reached. A later keyframe with
            // loop="single frame" and no explicit firstFrame freezes here in Animate.
            if (element.symbol && element.declaredPlayback) {
                const uint32_t sourceDuration = element.symbol->duration != 0 ? element.symbol->duration : 1;
                element.lastPlaybackFrame =
                    FrameIterator(*element.declaredPlayback, sourceDuration).MapSourceFrame(m_position);
            }

            // Update element remaining frames counter
            if (element.framesCount != 0) {
                element.framesCount--;
            }
        }
    }

    void FrameBuilder::Next() {
        // Increase local keyframe position
        m_position++;

        // Update static elements, cleanup temporary shapes, etc
        m_static_elements.Update();

        // Update shape tweener if exists
        UpdateShapeTweener();
    }

    void FrameBuilder::InvalidateStaticState() {
        m_static_state = StaticElementsState::Invalid;
        m_static_elements.Clear();
    }

    void FrameBuilder::DeclareFrameElements(FCM::FCMListPtr frameElements, std::optional<Matrix_t> base_transform,
                                            bool reverse, uint32_t offset) {
        uint32_t frameElementsCount = 0;
        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            frameElements->Count(frameElementsCount);
        }
        m_elements.reserve(frameElementsCount);
        const uint32_t existingElementsCount = (uint32_t) m_elements.size();

        auto addElement = [&](uint32_t index) {
            FrameBuilderElement element;
            FCM::AutoPtr<DOM::FrameElement::IFrameDisplayElement> frameElement;
            {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                frameElement = frameElements[index];
            }
            DeclareFrameElement(frameElement,
                                existingElementsCount,
                                element,
                                base_transform,
                                offset,
                                std::nullopt,
                                std::nullopt,
                                index);

            if (element.reference)
                m_elements.push_back(element);
        };

        if (reverse) {
            uint32_t i = frameElementsCount - 1;
            for (uint32_t t = 0; frameElementsCount > t; t++) {
                addElement(i--);
            }
        } else {
            for (uint32_t i = 0; frameElementsCount > i; i++) {
                addElement(i);
            }
        }
    }

    void FrameBuilder::DeclareFrameElement(const FCM::AutoPtr<DOM::FrameElement::IFrameDisplayElement>& frameElement,
                                           uint32_t existingElementsCount, FrameBuilderElement& element,
                                           std::optional<Matrix_t> baseMatrix, uint32_t offset,
                                           std::optional<LoopingContext> playbackOverride,
                                           std::optional<FCM::FCMListPtr> filtersOverride,
                                           std::optional<uint32_t> sourceSlot) {
        using namespace Animate::DOM::FrameElement;
        using namespace FCM;

        PluginModule& context = PluginModule::Instance();

        element.sourceFrameElement = frameElement;
        element.declarationOffset = offset;
        if (sourceSlot)
            element.sourceSlot = sourceSlot;

        // Transform
        Matrix_t matrix;
        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            frameElement->GetMatrix(matrix);
        }

        // Multiply with base transform if exists (for nested symbols and extended writing)
        if (baseMatrix) {
            matrix += *baseMatrix;
        }

        // TODO: add base color multiply
        std::optional<Color_t> color;

        // Game "guess who i am". The probes are memoised per element object (they never change
        // during a publish), and the cached references outlive this call, so these are borrowed.
        const FrameElementInterfaces& interfaces = GetFrameElementInterfaces(frameElement);
        IInstance* libraryElement = interfaces.instance;
        DOM::IFilterable* filterableElement = interfaces.filterable;
        IClassicText* textfieldElement = interfaces.classic_text;
        IMovieClip* movieClipElement = interfaces.movie_clip;
        ISymbolInstance* symbolInstanceItem = interfaces.symbol_instance;
        IShape* filledShapeItem = interfaces.shape;
        IGraphic* graphicItem = interfaces.graphic;
        IGroup* groupedElemenets = interfaces.group;

        std::optional<FCMListPtr> filters = filtersOverride;
        if (filterableElement && !filtersOverride.has_value()) {
            filters = FCMListPtr();
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            filterableElement->GetGraphicFilters(filters->m_Ptr);
        }

        auto is_required = [&element]() { return !element.name.empty(); };

        auto release_static = [&](const std::u16string& name) {
            if (m_static_state == FrameBuilder::StaticElementsState::Invalid) {
                ReleaseStatic(name);
                InvalidateStaticState();
                return true;
            }

            return false;
        };

        // Symbol
        if (libraryElement) {
            AutoPtr<DOM::ILibraryItem> libraryItem = GetLibraryItem(libraryElement);
            SymbolContext symbol(libraryItem);

            AutoPtr<DOM::LibraryItem::IMediaItem> mediaItem = libraryItem;
            AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem = libraryItem;

            symbol.isMaskContent = m_symbol.isMaskContent;
            if (symbolInstanceItem) {
                color = Color_t();
                {
                    FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                    symbolInstanceItem->GetColorMatrix(*color);
                }

                if (!movieClipElement)
                    element.name = GetInstanceName(symbolInstanceItem);
            }

            if (movieClipElement) {
                // Instance name
                {
                    FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                    element.name =
                        context.falloc->GetString16(movieClipElement, &DOM::FrameElement::IMovieClip::GetName);

                    movieClipElement->GetBlendMode(element.blend_mode);
                    movieClipElement->IsVisible(element.visible);
                }
            }

            if (mediaItem) {
                AutoPtr<IFCMUnknown> mediaInfo;
                {
                    FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                    mediaItem->GetMediaInfo(mediaInfo.m_Ptr);
                }

                AutoPtr<DOM::MediaInfo::IBitmapInfo> bitmapMedia = mediaInfo;
                m_static_elements.AddElement<BitmapElement>(m_symbol, mediaItem, matrix);
                if (!release_static(element.name)) {
                    m_static_state = StaticElementsState::Valid;
                }

                return;
            }

            bool bakedGraphic = false;
            if (graphicItem) {
                LoopingContext raw(graphicItem);
                const uint64_t currentPosition = m_builder.iterator.Position();

                // Animate keeps a graphic on the frame it had reached when the timeline switches
                // to "single frame" without an explicit firstFrame. The XFL omits firstFrame in
                // that case, so inherit it from the outgoing graphic on the same layer slot.
                if (raw.GetMode() == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME && raw.GetStartFrame() == 0) {
                    const auto previous =
                        std::ranges::find_if(m_previousElements, [&](const FrameBuilderElement& other) {
                            if (!other.symbol || other.lastPlaybackFrame == LoopingContext::kUnspecifiedFrame)
                                return false;
                            return other.symbol->name == symbol.name && other.symbol->type == symbol.type &&
                                   other.symbol->linkage_name == symbol.linkage_name;
                        });
                    if (previous != m_previousElements.end()) {
                        raw = LoopingContext(LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME,
                                             previous->lastPlaybackFrame,
                                             LoopingContext::kUnspecifiedFrame,
                                             LoopingContext::kUnspecifiedFrame);
                    }
                }

                // A graphic can be placed again on a later keyframe of any type. Link by baked
                // output position, not by authored start frame: that also covers a parent playback
                // which begins part-way through this keyframe.
                const bool hasPlaybackIdentity = raw.GetMode() != LoopingContext::LoopMode::ANIMATION_LOOP ||
                                                 raw.GetStartFrame() != 0 || raw.HasEndFrame() || offset != 0;
                if (hasPlaybackIdentity) {
                    const auto searchBegin = m_elements.begin();
                    const auto searchEnd = searchBegin + existingElementsCount;
                    auto existing = std::ranges::find_if(searchBegin, searchEnd, [&](const FrameBuilderElement& other) {
                        if (!other.symbol.has_value() || other.framesCount == 0 ||
                            other.linkedPosition == LoopingContext::kUnspecifiedFrame || other.name != element.name)
                            return false;
                        // Same symbol and name can still be two different DOM instances.
                        // Never merge their live baked runs or the later one loses its matrix.
                        if (element.sourceSlot && other.sourceSlot != element.sourceSlot)
                            return false;
                        if (other.symbol->name != symbol.name || other.symbol->type != symbol.type ||
                            other.symbol->linkage_name != symbol.linkage_name ||
                            other.symbol->looping.GetMode() != raw.GetMode() ||
                            other.linkedEndFrame != raw.GetEndFrame())
                            return false;

                        const uint64_t endPosition = (uint64_t) other.linkedPosition + other.linkedSpan;
                        return currentPosition > other.linkedPosition && currentPosition < endPosition;
                    });

                    if (existing != searchEnd) {
                        existing->matrix = matrix;
                        existing->color = color;
                        return;
                    }
                }

                LoopingContext resolvedPlayback;
                uint32_t resolvedFrameCount;
                uint32_t resolvedVisibleSpan;
                if (playbackOverride) {
                    // Filter tween re-declaration. Keep the playback resolved from the original
                    // keyframe: rescanning from the current keyframe would shorten the range.
                    resolvedPlayback = *playbackOverride;
                    resolvedFrameCount = element.declaredFrameCount;
                    resolvedVisibleSpan = element.declaredVisibleSpan;
                } else {
                    GraphicPlayback playback = ResolveGraphicPlayback(symbol, raw, symbolItem, offset);
                    resolvedPlayback = playback.looping;
                    resolvedFrameCount = playback.bakedFrameCount;
                    resolvedVisibleSpan = playback.visibleSpan;
                    element.declaredPlayback = resolvedPlayback;
                    element.declaredFrameCount = resolvedFrameCount;
                    element.declaredVisibleSpan = resolvedVisibleSpan;
                }

                symbol.looping = resolvedPlayback;
                element.framesCount = resolvedVisibleSpan;

                // A graphic that lives longer than one output frame needs link state even when its
                // raw playback is plain (loop/start 0/no end). Without it, the next frame of the
                // same keyframe cannot find the live element and appends a second instance.
                const bool linkable = hasPlaybackIdentity || resolvedVisibleSpan > 1;
                if (linkable) {
                    element.linkedPosition = (uint32_t) currentPosition;
                    element.linkedSpan = resolvedVisibleSpan;
                    element.linkedEndFrame = raw.GetEndFrame();
                }
                bakedGraphic = true;
            }

            // A symbol instance breaks the current static run. Flush queued vector
            // fills into their own group first. InvalidateStaticState() only clears
            // and would silently drop fills that share this frame with a baked graphic.
            ReleaseStatic(element.name);
            element.symbol = std::move(symbol);
            InvalidateStaticState();
            element.reference = m_resources.AddLibraryItem(*element.symbol, libraryItem, is_required());
            if (bakedGraphic && !element.reference)
                element.framesCount = 0;
        }

        // Textfield
        else if (textfieldElement) {
            InvalidateStaticState();

            element.reference = m_resources.AddTextField(m_symbol, interfaces.classic_text, filters);
            if (element.reference) {
                AutoPtr<ITextBehaviour> textfieldElementBehaviour;
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                textfieldElement->GetTextBehaviour(textfieldElementBehaviour.m_Ptr);

                AutoPtr<IModifiableTextBehaviour> modifiableTextfieldBehaviour = textfieldElementBehaviour;
                if (modifiableTextfieldBehaviour) {
                    element.name = context.falloc->GetString16(modifiableTextfieldBehaviour.m_Ptr,
                                                               &IModifiableTextBehaviour::GetInstanceName);
                }
            }
        }

        // Fills / Stroke
        else if (filledShapeItem) {
            m_static_elements.AddFilledElement(m_symbol, interfaces.shape, matrix);

            if (!release_static(element.name)) {
                m_static_state = StaticElementsState::Valid;
            }
            return;
        }

        // Groups
        else if (groupedElemenets) {
            FCMListPtr groupElements;
            {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                groupedElemenets->GetMembers(groupElements.m_Ptr);
            }

            DeclareFrameElements(groupElements, matrix, true);
            return;
        }

        else {
            context.Trace("Unknown resource in library. Make sure symbols don't contain unsupported elements.");
            return;
        }

        // Just in case if keyframe has both element types
        release_static(u"");

        if (!element.reference) {
            return;
        }

        element.matrix = matrix;
        element.color = color;
        m_keyframe_static_state = StaticElementsState::Invalid;
    }

    uint32_t FrameBuilder::GetSymbolDuration(const SymbolContext& symbol,
                                             const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& symbolItem) {
        if (symbol.duration != 0)
            return symbol.duration;
        if (!symbolItem)
            return 1;

        FCM::AutoPtr<DOM::ITimeline> timeline;
        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            symbolItem->GetTimeLine(timeline.m_Ptr);
        }

        uint32_t duration = 0;
        if (timeline) {
            FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
            timeline->GetMaxFrameCount(duration);
        }

        return duration != 0 ? duration : 1;
    }

    FrameBuilder::GraphicPlayback FrameBuilder::ResolveGraphicPlayback(
        const SymbolContext& symbol, const LoopingContext& raw,
        const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& symbolItem, uint32_t offset) {
        const uint32_t sourceDuration = GetSymbolDuration(symbol, symbolItem);
        const uint32_t rawStart = raw.GetStartFrame();
        const LoopingContext::LoopMode mode = raw.GetMode();

        // A single-frame graphic holds its authored first frame for the whole keyframe. Adding the
        // keyframe offset would drift it to a different frame when sampled from a baked parent.
        const uint64_t unwrappedStart = mode == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME
                                            ? (uint64_t) rawStart
                                            : (uint64_t) rawStart + offset;
        uint32_t start = unwrappedStart >= sourceDuration ? sourceDuration - 1 : (uint32_t) unwrappedStart;

        const bool hasEnd = raw.HasEndFrame();

        uint32_t end = hasEnd ? std::min(raw.GetEndFrame(), sourceDuration) : sourceDuration;
        if (mode == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME)
            end = start + 1;
        if (end <= start)
            end = std::min(start + 1, sourceDuration);
        if (end <= start) {
            start = 0;
            end = sourceDuration;
        }

        // A single-frame bake freezes the entire subtree at one source frame. Nested graphics
        // must not keep their own animation inside it: bake them at the frame they reach in that
        // one parent frame, as single-frame symbols too.
        if (m_symbol.looping.GetMode() == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME) {
            LoopingContext frozen(LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME, start, start + 1, 1);
            return {frozen, 1, 1};
        }

        // The graphic is visible for the exposed part of the current keyframe plus any
        // consecutive keyframes that keep advancing the same instance. That run is the number of
        // frames the baked symbol must provide, independent of its own source timeline length.
        const uint32_t exposedDuration = offset < m_duration ? m_duration - offset : 1;
        uint32_t span = std::max<uint32_t>(exposedDuration, 1);
        const uint64_t expectedStart = (uint64_t) rawStart + offset;

        for (uint32_t i = m_layer_builder.m_keyframeIndex + 1; m_layer_builder.m_keyframeCount > i; i++) {
            FCM::AutoPtr<DOM::IFrame> frame;
            uint32_t frameDuration = 0;
            {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                frame = m_layer_builder.m_keyframes[i];
                frame->GetDuration(frameDuration);
            }
            frameDuration = std::max<uint32_t>(frameDuration, 1);

            FCM::FCMListPtr frameElements;
            {
                FCM::PluginModule::HostGate host_gate(FCM::PluginModule::HostScope::Frames);
                frame->GetFrameElementsByType(DOM::FrameElement::IID_IFRAME_DISPLAY_ELEMENT, frameElements.m_Ptr);
            }

            uint32_t frameElementsCount = 0;
            {
                FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                frameElements->Count(frameElementsCount);
            }

            bool matched = false;
            for (uint32_t t = 0; frameElementsCount > t; t++) {
                FCM::AutoPtr<DOM::FrameElement::IFrameDisplayElement> frameElement;
                {
                    FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
                    frameElement = frameElements[t];
                }

                if (!frameElement)
                    continue;

                const FrameElementInterfaces& interfaces = GetFrameElementInterfaces(frameElement);
                if (!interfaces.instance || !interfaces.graphic)
                    continue;

                FCM::AutoPtr<DOM::ILibraryItem> item = GetLibraryItem(interfaces.instance.m_Ptr);

                SymbolContext other(item);
                if (other.name != symbol.name || other.type != symbol.type || other.linkage_name != symbol.linkage_name)
                    continue;

                const LoopingContext next(interfaces.graphic);
                // A single-frame graphic holds its authored first frame for the whole keyframe.
                // A later keyframe with a different first frame is a different baked symbol,
                // even though its start numerically follows the previous one.
                const bool startMatches = mode == LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME
                                              ? (uint64_t) next.GetStartFrame() == rawStart
                                              : (uint64_t) next.GetStartFrame() == expectedStart + span;
                if (next.GetMode() != mode || !startMatches || next.HasEndFrame() != raw.HasEndFrame() ||
                    (raw.HasEndFrame() && next.GetEndFrame() != raw.GetEndFrame()))
                    continue;

                span += frameDuration;
                matched = true;
                break;
            }

            if (!matched)
                break;
        }

        if (!hasEnd && mode != LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME) {
            const uint64_t computedEnd = (uint64_t) start + span;
            end = computedEnd >= sourceDuration ? sourceDuration : (uint32_t) computedEnd;
            if (end <= start)
                end = sourceDuration;
        }

        // Looping modes only need one cycle in the baked child. The parent keeps the element for
        // the whole on-stage span and the player loops the child itself. Play-once modes need the
        // hold frames materialised, so their child timeline is the on-stage span.
        uint32_t bakedFrameCount = span;
        switch (mode) {
            case LoopingContext::LoopMode::ANIMATION_LOOP:
            case LoopingContext::LoopMode::ANIMATION_PLAY_REVERSE:
            case LoopingContext::LoopMode::ANIMATION_SINGLE_FRAME:
                bakedFrameCount = end > start ? end - start : 1;
                break;
            case LoopingContext::LoopMode::ANIMATION_PLAY_ONCE:
            case LoopingContext::LoopMode::ANIMATION_PLAY_REVERSE_ONCE:
                bakedFrameCount = span;
                break;
        }

        LoopingContext playback(mode, start, end, bakedFrameCount);

        // Keep ordinary full-length looped graphics on the normal symbol so they dedupe with
        // exported roots and with other plain instances of the same library item.
        if (mode == LoopingContext::LoopMode::ANIMATION_LOOP && start == 0 && end == sourceDuration &&
            bakedFrameCount == sourceDuration)
            playback = LoopingContext();

        return {playback, bakedFrameCount, span};
    }

    bool FrameBuilder::operator==(const FrameBuilder& builder) const {
        Color_t color_a;
        Color_t color_b;
        FCM::BlendMode blend_a;
        FCM::BlendMode blend_b;
        {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);
            m_layer_builder.m_layer->GetColorTransformAtFrame(m_builder.iterator, color_a);
            builder.m_layer_builder.m_layer->GetColorTransformAtFrame(m_builder.iterator, color_b);
            m_layer_builder.m_layer->GetBlendModeAtFrame(m_builder.iterator, blend_a);
            builder.m_layer_builder.m_layer->GetBlendModeAtFrame(m_builder.iterator, blend_b);
        }

        // Comparing color transforms of frames
        constexpr size_t colorMatrixSize = sizeof(color_a.colorArray) / sizeof(FCM::Float);
        for (size_t i = 0; colorMatrixSize > i; i++) {
            if (color_a.colorArray[i] != color_b.colorArray[i])
                return false;
        }

        // Comparing frame blend modes
        if (blend_a != blend_b)
            return false;

        return true;
    }

    void FrameBuilder::ReleaseStatic(const std::u16string& name) {
        if (m_static_elements.Empty())
            return;

        ResourceReference reference = m_resources.AddGroup(m_symbol, m_static_elements);
        if (!reference)
            return;

        auto existing =
            std::find_if(m_elements.begin(), m_elements.end(), [&reference, &name](const FrameBuilderElement& element) {
                return element.reference == reference && element.name == name && element.isVector;
            });

        // Add only if there is no such element already
        if (existing == m_elements.end()) {
            FrameBuilderElement& element = m_elements.emplace_back();
            element.reference = reference;
            element.name = name;
            element.isVector = true;
        }
    }

    void FrameBuilder::InheritStatic(const FrameBuilder& frame) {
        m_static_elements += frame.StaticElements();

        // Remove all already inherited elements
        std::erase_if(m_elements, [](const FrameBuilderElement& element) { return element.isVector; });
    }

    bool FrameBuilder::IsStatic() const {
        if (m_keyframe_static_state != StaticElementsState::Valid)
            return false;

        if (IsAnimated())
            return false;

        return true;
    }

    bool FrameBuilder::IsAnimated() const {
        // Checking for transformation tween
        if (m_color_tweener || m_matrix_tweener)
            return true;

        return false;
    }
}

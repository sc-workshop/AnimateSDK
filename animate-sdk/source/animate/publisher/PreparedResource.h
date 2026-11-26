#pragma once

#include "ResourcePublisher.h"

#include <atomic>
#include <future>
#include <mutex>
#include <vector>

namespace Animate::Publisher {
    /**
     * @brief One recorded call of the extraction recursion.
     *
     * Requests are stored per symbol and replayed in recorded order during commit, which
     * reproduces the original depth-first order regardless of how threads interleaved.
     */
    struct ResourcePublisher::PreparedRequest {
        enum class Kind : uint8_t {
            Symbol = 0,
            Resource,
            Modifier
        };

        PreparedRequest(Kind kind, PreparedSymbol* symbol, PreparedResource* resource,
                        PreparedModifier* modifier = nullptr, SymbolCacheKey payloadKey = {},
                        SymbolCacheKey callKey = {}, bool callRequired = false) :
            kind(kind),
            symbol(symbol),
            resource(resource),
            modifier(modifier),
            payloadKey(payloadKey),
            callKey(callKey),
            callRequired(callRequired) {}

        // Replay already knows the call-site identity. Passing it explicitly stops
        // RecordRequest() from replacing it with the deduplicated owner's context.
        PreparedRequest(Kind kind, PreparedSymbol* symbol, PreparedResource* resource, PreparedModifier* modifier,
                        SymbolCacheKey payloadKey, SymbolCacheKey callKey, const std::u16string& callName,
                        const std::string& callLinkage, const LoopingContext& callPlayback, bool callIsMaskContent,
                        bool callRequired) :
            kind(kind),
            symbol(symbol),
            resource(resource),
            modifier(modifier),
            payloadKey(payloadKey),
            callKey(callKey),
            callName(callName),
            callLinkage(callLinkage),
            callPlayback(callPlayback),
            callIsMaskContent(callIsMaskContent),
            callRequired(callRequired),
            callMetadataFromCache(true) {}

        Kind kind = Kind::Resource;
        PreparedSymbol* symbol = nullptr;
        PreparedResource* resource = nullptr;
        PreparedModifier* modifier = nullptr;

        // Cache entry that owns the captured writer. The child pointer normally wins when
        // DescribeRequest() runs. This stays as the fallback for modifiers and replayed calls.
        SymbolCacheKey payloadKey{};

        // Call-site metadata captured before dedup. Serialized into CachedRequest and used to
        // restore name, linkage, playback, mask content and required state on replay.
        SymbolCacheKey callKey{};
        std::u16string callName;
        std::string callLinkage;
        LoopingContext callPlayback;
        bool callIsMaskContent = false;
        bool callRequired = false;

        // True when the metadata above came from a cached request and must survive
        // RecordRequest(). Fresh builds derive it from the requested object's context.
        bool callMetadataFromCache = false;
    };

    /**
     * @brief A finalized-on-commit output object (shape, textfield or movieclip).
     */
    struct ResourcePublisher::PreparedResource {
        enum class Category : uint8_t {
            Inline = 0,
            Symbol
        };

        explicit PreparedResource(const SymbolContext& context) :
            context(std::make_unique<SymbolContext>(context)) {}

        /**
         * @brief Owned copy of the symbol context.
         *
         * Declared before the writer so the writer, which keeps a reference to it, is destroyed
         * first. The caller's context is long gone when commit happens.
         */
        std::unique_ptr<SymbolContext> context;

        // Guards writer/hash. Symbols can be rebuilt on the thread that first needs a
        // non-static representation, while another thread may still be inspecting the old one.
        mutable std::mutex writerMutex;

        wk::Ref<IDisplayObjectWriter> writer;

        // Compared against the per-type library during commit. Computed during prepare for
        // everything except movieclips, which hash their children ids and therefore must wait
        // until the commit recorded those ids.
        std::size_t hash = 0;

        // Content of the initial (required=false) build. Kept immutable so a call site that
        // does not require the object gets the same answer no matter when it runs relative
        // to a rebuild.
        bool hasContent = false;

        // Aggregated with OR over every call site. It is not "whichever thread arrived first":
        // that would make the static/movieclip choice depend on thread scheduling. Atomic because
        // late references can arrive while the owning worker is still building the symbol.
        std::atomic<uint8_t> required{0};
        bool committed = false;

        uint16_t provisional = ResourceReference::Null;
        uint16_t id = ResourceReference::Null;

        // Set when this object's final writer state can be stored in the symbol cache.
        SymbolCacheKey cacheKey{};

        // True when the current writer came from the cache. Such writers are already
        // captured; recapturing every hit during commit dominated warm publishes.
        bool cacheLoaded = false;

        bool cacheable = false;
        Category category = Category::Inline;

        /**
         * @brief Reports whether this object can be referenced by a call site.
         *
         * A call that does not require a reference cannot use a contentless object, because
         * the writer would refuse to emit it. Mirrors the old FinalizeWriter null return.
         */
        bool CanReference(bool callRequired) const {
            std::lock_guard<std::mutex> lock(writerMutex);
            return writer && (callRequired || hasContent);
        }
    };

    /**
     * @brief A library symbol, with the ordered list of requests it made while preparing.
     */
    struct ResourcePublisher::PreparedSymbol : ResourcePublisher::PreparedResource {
        explicit PreparedSymbol(const SymbolContext& context) :
            ResourcePublisher::PreparedResource(context) {
            category = Category::Symbol;
        }

        std::vector<PreparedRequest> requests;

        // Serializes rebuilds triggered by a late "required" reference
        std::mutex generationMutex;

        // Whether the current writer was generated with required == true. Kept separate from
        // PreparedResource::required, which aggregates every call site and is what gets cached.
        // Rebuilds check it outside m_prepareMutex, so it must be atomic as well.
        std::atomic<uint8_t> writerRequired{0};

        // Recursion guard: true while this symbol's own requests are being replayed
        bool visiting = false;
    };

    /**
     * @brief An output object that is not a library symbol (shape, textfield, bitmap shape).
     */
    struct ResourcePublisher::PreparedInline : ResourcePublisher::PreparedResource {
        explicit PreparedInline(const SymbolContext& context) :
            ResourcePublisher::PreparedResource(context) {}
    };

    /**
     * @brief A masked layer state, deduplicated by type across the whole export.
     */
    struct ResourcePublisher::PreparedModifier {
        MaskedLayerState type = MaskedLayerState::MASK_LAYER;
        uint16_t provisional = ResourceReference::Null;
        uint16_t id = ResourceReference::Null;
        bool committed = false;
    };
}

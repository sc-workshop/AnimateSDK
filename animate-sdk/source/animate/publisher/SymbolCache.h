#pragma once

#include "animate/publisher/ResourceReference.h"
#include "animate/publisher/symbol/SymbolContext.h"
#include "animate/writer/IDisplayObjectWriter.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Animate::Publisher {
    using SymbolCacheKey = std::array<uint8_t, 8>;

    enum class MaskedLayerState : uint8_t {
        MASK_LAYER = 0,
        MASKED_LAYERS,
        MASKED_LAYERS_END
    };

    struct CachedSymbolRequest {
        enum class Kind : uint8_t {
            Symbol = 0,
            Resource,
            Modifier
        };

        Kind kind = Kind::Resource;
        // Payload identity. This is the cache entry that owns the captured writer.
        SymbolCacheKey key{};
        // Call-site identity. Derived from the requesting symbol and request ordinal, so a
        // deduped owner cannot overwrite the name/looping/mask of the instance that requested it.
        SymbolCacheKey callKey{};
        std::u16string name;
        std::string linkage;
        // Baked playback identity. Needed when a cached child payload is missing and the
        // symbol has to be rebuilt from the document with the same loop range and mode.
        LoopingContext playback;
        // Mask stencil identity. SymbolContext equality and cache keys include this bit,
        // so replay must restore it or warm publishes claim different symbols.
        bool isMaskContent = false;
        MaskedLayerState modifier = MaskedLayerState::MASK_LAYER;
        // Requirement of this call site, not of the deduplicated payload owner. CachedSymbolPayload::required
        // holds the owner's aggregated requirement.
        bool required = false;

        // Provisional id of the referenced object in the publish that captured the payload.
        // Cached replays remap it to the current publish's provisional id before commit.
        uint16_t provisional = ResourceReference::Null;
    };

    struct CachedSymbolPayload {
        WriterType type = WriterType::Graphic;
        bool hasContent = false;
        bool required = false;
        std::u16string name;
        std::string linkage;
        // Owner identity. Call sites may point at a deduplicated owner; replay must rebuild
        // the owner from its own metadata, not from whichever call site loaded it first.
        LoopingContext playback;
        bool isMaskContent = false;
        std::vector<CachedSymbolRequest> requests;
        // Opaque writer state. Serialised by the plugin that implements the cache.
        std::vector<std::byte> data;
    };

    /// @brief One export root restored from a warmed document cache without loading its FLA.
    struct CachedSymbolRoot {
        SymbolCacheKey key{};
        CachedSymbolPayload payload;
    };

    class ISymbolCacheProvider {
    public:
        virtual ~ISymbolCacheProvider() = default;

        virtual bool IsEnabled() const = 0;

        virtual SymbolCacheKey KeyForSymbol(const SymbolContext& symbol) const = 0;
        virtual SymbolCacheKey DeriveKey(const SymbolCacheKey& owner, uint32_t ordinal) const = 0;

        virtual bool TryLoad(const SymbolCacheKey& key, CachedSymbolPayload& payload) const = 0;
        virtual bool Store(const SymbolCacheKey& key, const CachedSymbolPayload& payload) = 0;

        virtual bool RestoreWriter(const CachedSymbolPayload& payload, SymbolContext& context,
                                   wk::Ref<IDisplayObjectWriter>& writer) const = 0;
        virtual bool CaptureWriter(const IDisplayObjectWriter& writer, CachedSymbolPayload& payload) const = 0;
    };
}

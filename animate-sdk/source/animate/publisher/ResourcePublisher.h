#pragma once

#include "AnimateCore.h"
#include "AnimateDOM.h"
#include "AnimateGenerator.h"
#include "ResourceReference.h"
#include "animate/publisher/PublisherDiagnostics.h"
#include "animate/publisher/SymbolCache.h"
#include "animate/publisher/symbol/SymbolContext.h"

#include <atomic>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace Animate::Publisher {
    /**
     * @brief Extracts library resources in parallel and commits them in a deterministic order.
     *
     * Extraction is split into two phases:
     *  - Phase A (prepare) builds every export root symbol on a worker thread. All expensive work
     *    (DOM reads, tween evaluation, rasterization, text layout) happens here. Resource ids are
     *    provisional and come from a global atomic counter, so nothing touches the output file.
     *  - Phase B (commit) replays the recorded depth-first request order on the publishing thread,
     *    allocates real ids, applies library deduplication and appends to the output file.
     *
     * Replay order is exactly the call order of the single-threaded implementation, so the
     * produced file stays byte-identical.
     */
    class ResourcePublisher {
    public:
        PublisherDiagnostics diagnostics;

        void PublishDocument(FCM::AutoPtr<DOM::IFLADocument> document);

        /// @brief Replays cached export roots without loading their source document.
        /// Returns false if any root cannot be restored from the cache.
        bool PublishCachedRoots(const std::vector<CachedSymbolRoot>& roots);

        /// @brief Cache keys recorded for the last `PublishDocument` call, in export order.
        std::vector<SymbolCacheKey> RootCacheKeys() const { return m_rootCacheKeys; }

    private:
        // Prepare-phase implementation types
        struct PreparedRequest;
        struct PreparedResource;
        struct PreparedSymbol;
        struct PreparedInline;
        struct PreparedModifier;

        /**
         * @brief Get-or-create slot for a shared resource.
         *
         * The first thread to insert the claim builds the resource, all others wait on the future
         * without holding any lock.
         */
        struct ResourceClaim {
            PreparedResource* resource = nullptr;
            std::shared_future<PreparedResource*> future;
        };

        // Inline content is only interchangeable when it belongs to the same symbol context.
        // Hashing writer bytes alone let two differently named symbols share one resource;
        // the winner depended on which context was prepared first, so a warm replay could
        // commit a different subtree than the cold publish that captured the cache.
        struct InlineClaimKey {
            SymbolContext context;
            std::size_t hash = 0;

            bool operator==(const InlineClaimKey& other) const {
                return hash == other.hash && context == other.context;
            }
        };

        struct InlineClaimKeyHash {
            std::size_t operator()(const InlineClaimKey& key) const {
                const std::size_t contextHash = std::hash<SymbolContext>{}(key.context);
                return contextHash ^ (key.hash + 0x9E3779B97F4A7C15ULL + (contextHash << 6) + (contextHash >> 2));
            }
        };

    private:
        static void GetExportSymbols(FCM::FCMListPtr libraryItems, std::vector<SymbolContext>& paths,
                                     std::unordered_map<std::u16string, FCM::AutoPtr<DOM::ILibraryItem>>& itemsByName);

        /**
         * @brief Stack of symbols whose request list is currently receiving requests.
         *
         * Thread local on purpose: every thread owns the symbols it builds and only appends to
         * their request lists, so recording needs no synchronization.
         */
        static std::vector<PreparedSymbol*>& Sink();

    private:
        // Phase A - preparation (parallel)
        void CheckCancellation();
        PreparedSymbol* PrepareRoot(SymbolContext& symbol);

        PreparedSymbol* PrepareSymbol(SymbolContext& symbol, const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item,
                                      bool required);
        PreparedSymbol* PrepareCachedSymbol(const CachedSymbolRequest& request, bool required);
        PreparedSymbol* PrepareReplayedSymbol(const CachedSymbolRequest& request, bool required);
        PreparedResource* BuildSymbol(PreparedSymbol& prepared, const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item,
                                      bool required, bool initial);
        void RebuildSymbolIfRequired(PreparedSymbol& prepared, const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item);
        ResourceReference PrepareMediaSymbol(SymbolContext& symbol,
                                             const FCM::AutoPtr<DOM::LibraryItem::IMediaItem>& media_item,
                                             bool required);
        PreparedResource* PrepareResource(std::unique_ptr<PreparedResource> resource, bool deduplicate);
        uint16_t AllocateProvisional();
        void RecordRequest(const PreparedRequest& request);

        // Persistent symbol cache helpers
        ISymbolCacheProvider* SymbolCache() const;
        SymbolCacheKey NextRequestKey() const;
        CachedSymbolRequest DescribeRequest(const PreparedRequest& request) const;
        bool ApplyCachedPayload(PreparedSymbol& prepared, const SymbolCacheKey& payloadKey,
                                const CachedSymbolPayload& payload, bool required);
        PreparedResource* PrepareCachedResource(const CachedSymbolRequest& request, bool required);
        bool CaptureCachedResource(PreparedResource& resource, CachedSymbolPayload& payload) const;
        void StoreCachedResource(const SymbolCacheKey& key, const CachedSymbolPayload& payload);

        // Phase B - commit (serial)
        uint16_t CommitSymbol(PreparedSymbol& symbol);
        uint16_t CommitResource(PreparedResource& resource);
        void CommitRequests(PreparedSymbol& symbol);
        uint16_t CommitModifier(PreparedModifier& modifier);

    private:
        using Library = std::unordered_map<std::size_t, uint16_t, DisplayObjectWriterHasher>;

        // Symbol context + Shape/TextField content hash -> prepared resource
        std::unordered_map<InlineClaimKey, ResourceClaim, InlineClaimKeyHash> m_inlineClaims[3];

        // Symbol context -> prepared symbol
        std::unordered_map<SymbolContext, ResourceClaim> m_symbolClaims;

        // Cache key -> replayed inline resource, shared by identical cached requests.
        std::map<SymbolCacheKey, PreparedResource*> m_cachedResourceClaims;

        // Cache key -> replayed symbol prepared without loading its source document.
        std::map<SymbolCacheKey, PreparedSymbol*> m_cachedSymbolClaims;

        // Masked layer state -> prepared modifier
        std::unordered_map<MaskedLayerState, PreparedModifier*> m_modifierCache;

        // Library item lookup used when replaying cached symbol references without host reads.
        std::unordered_map<std::u16string, FCM::AutoPtr<DOM::ILibraryItem>> m_itemsByName;

        std::mutex m_prepareMutex;

        std::vector<std::unique_ptr<PreparedResource>> m_prepared;
        std::vector<std::unique_ptr<PreparedSymbol>> m_symbols;
        std::vector<std::unique_ptr<PreparedModifier>> m_modifiers;
        std::vector<SymbolCacheKey> m_rootCacheKeys;

        // Independent of m_id so provisional ids can never be mistaken for final ones
        std::atomic<uint32_t> m_provisional = 0;

        // Provisional -> final id, filled during commit in commit order
        std::unordered_map<uint16_t, uint16_t> m_idRemap;

        Library m_textFields;
        Library m_graphics;
        Library m_movieClips;

        uint16_t m_id = 0;

    public:
        SharedWriter& m_writer;

        SymbolGenerator symbolGenerator;
        uint32_t document_fps = 30;

        /// @brief Cooperative cancellation hook, called at safe points between symbols.
        /// The callback may throw whatever exception the host wants to unwind the publish with.
        std::function<void()> cancellationPoint;

        /// @brief Prepare-phase progress: (completed roots, total roots) for the current document.
        std::function<void(size_t, size_t)> prepareProgress;

        /// @brief Called once before the ordered serial commit of prepared roots.
        std::function<void(size_t)> commitStarted;

    public:
        // Both defined out of line so incomplete prepare-phase types never need to be
        // constructed or destroyed in translation units that only include this header.
        explicit ResourcePublisher(SharedWriter& writer);
        ~ResourcePublisher();

        /**
         * @brief Special junk function for cases when publishing into external file with existing items
         * @param Id offset
         */
        void SetIdOffset(uint16_t id);

        /**
         * @brief Adds library item into file
         * @param symbol Symbol context
         * @param item Native library item
         * @param required When True, function is required to return non-null symbol reference
         * @return Id reference to item
         */
        ResourceReference AddLibraryItem(SymbolContext& symbol, const FCM::AutoPtr<DOM::ILibraryItem>& item,
                                         bool required = false);

        /**
         * @brief Adds modifier (a.k.a masked layer state) into file
         * @param type Masked layer state
         * @return Id reference to item
         */
        ResourceReference AddModifier(MaskedLayerState type);

        /**
         * @brief Adds text field into file
         * @param symbol Symbol context
         * @param field Native text field
         * @param filters Array of filters, for special settings setup
         * @return Id reference to item
         */
        ResourceReference AddTextField(SymbolContext& symbol,
                                       const FCM::AutoPtr<DOM::FrameElement::IClassicText>& field,
                                       const std::optional<FCM::FCMListPtr>& filters = std::nullopt);

        /**
         * @brief Adds a group of sprites and/or filled shapes
         * @param symbol Symbol context
         * @param elements Group of static elements
         * @param required When True, function is required to return non-null symbol reference
         * @return Id reference to item
         */
        ResourceReference AddGroup(SymbolContext& symbol, const StaticElementsGroup& elements, bool required = false);

        /**
         * @brief Finalizes and closes file writer
         */
        void Finalize();
    };
}

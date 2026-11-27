#include "ResourcePublisher.h"

#include "PreparedResource.h"
#include "animate/generator/TimelineBuilder/FrameBuilder.h"
#include "core/parallel/bs_thread_pool.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace Animate::Publisher {
    namespace {
        // Thrown by sibling preparation tasks once one root has failed, so they unwind instead of
        // making the publishing thread wait for a full pass over every remaining symbol.
        struct PreparationAborted : std::exception {};

        bool IsPreparationAborted(const std::exception_ptr& error) {
            if (!error)
                return false;
            try {
                std::rethrow_exception(error);
            } catch (const PreparationAborted&) {
                return true;
            } catch (...) {
                return false;
            }
        }

        struct CancellationPointGuard {
            std::function<void()>& target;
            std::function<void()> saved;

            explicit CancellationPointGuard(std::function<void()>& point) :
                target(point),
                saved(point) {}

            ~CancellationPointGuard() { target = std::move(saved); }
        };

        std::string SymbolName(const SymbolContext& symbol) {
            return FCM::Locale::ToUtf8(symbol.name);
        }

        SymbolContext::SymbolType FromWriterType(WriterType type) {
            switch (type) {
                case WriterType::MovieClip:
                    return SymbolContext::SymbolType::MovieClip;
                case WriterType::Graphic:
                    return SymbolContext::SymbolType::Graphic;
                default:
                    return SymbolContext::SymbolType::Unknown;
            }
        }

    }

    ResourcePublisher::ResourcePublisher(SharedWriter& writer) :
        m_writer(writer),
        symbolGenerator(*this) {
    }

    ResourcePublisher::~ResourcePublisher() = default;

    void ResourcePublisher::PublishDocument(FCM::AutoPtr<DOM::IFLADocument> document) {
        // Host calls with thread affinity (bitmap export) are marshalled back here.
        FCM::PluginModule::Instance().SetPublishThread();
        diagnostics.Reset();

        // Library item metadata is memoised by host pointer; drop anything from an earlier run.
        SymbolContext::ClearCache();
        m_itemsByName.clear();

        // The frame-element interface probes are also memoised by host pointer, and they hold
        // references to host objects. They must be dropped while the document is still open, so
        // this runs on every exit path, including a failed publish.
        struct ElementCacheGuard {
            ~ElementCacheGuard() { FrameBuilder::ClearInterfaceCache(); }
        } elementCacheGuard;

        {
            FCM::Double framerate;
            document->GetFrameRate(framerate);
            document_fps = (uint32_t) std::ceil(framerate);
        }

        // Parsing library items
        const auto libraryStart = std::chrono::steady_clock::now();
        FCM::FCMListPtr libraryItems;
        document->GetLibraryItems(libraryItems.m_Ptr);

        // Getting items with linkage names
        std::vector<SymbolContext> symbols;
        GetExportSymbols(libraryItems, symbols, m_itemsByName);
        m_writer.SetExportedSymbols(symbols);
        m_rootCacheKeys.clear();
        m_rootCacheKeys.resize(symbols.size());
        diagnostics.Report(
            std::format("GetExportSymbols={} roots={}", diagnostics.Elapsed(libraryStart), symbols.size()));

        // Provisional ids stay monotonic for the whole publishing session. They share a namespace
        // with final ids only by accident, the remap table is the only consumer.
        if (m_provisional == 0)
            m_provisional = m_id;

        std::vector<PreparedSymbol*> roots(symbols.size(), nullptr);
        std::vector<std::exception_ptr> errors(symbols.size());
        std::atomic<size_t> preparedRoots{0};
        std::atomic<bool> abortPreparation{false};

        auto recordError = [&](size_t index) {
            errors[index] = std::current_exception();
            abortPreparation.store(true, std::memory_order_release);
        };

        if (prepareProgress)
            prepareProgress(0, symbols.size());

        {
            // Only the prepare phase uses the abort-aware hook. Commit must keep the host's
            // original cancellation callback so a user cancel still unwinds as a cancellation.
            CancellationPointGuard cancellationGuard(cancellationPoint);
            std::function<void()> userCancellationPoint = cancellationGuard.saved;
            cancellationPoint = [&] {
                if (abortPreparation.load(std::memory_order_acquire))
                    throw PreparationAborted();
                if (userCancellationPoint)
                    userCancellationPoint();
            };

            if (cancellationPoint)
                cancellationPoint();

            // Warm-up: build the first root on the publishing thread. This forces first-use plugin
            // loading and DOM class registration in FCM before any worker thread touches it.
            if (!symbols.empty()) {
                if (cancellationPoint)
                    cancellationPoint();
                const auto rootStart = std::chrono::steady_clock::now();
                diagnostics.Report("root-start=0 name=" + SymbolName(symbols[0]));
                try {
                    roots[0] = PrepareRoot(symbols[0]);
                } catch (...) {
                    recordError(0);
                }
                diagnostics.Report(
                    std::format("root-done=0 {} ok={}", diagnostics.Elapsed(rootStart), roots[0] ? 1 : 0));
                preparedRoots.fetch_add(1);
                if (prepareProgress)
                    prepareProgress(preparedRoots.load(), symbols.size());
            }

            // Diagnostic escape hatch: run every root on the publishing thread. Useful for
            // proving whether a host failure is caused by worker-thread affinity.
            const char* serialFlag = std::getenv("ANIMATE_SDK_FORCE_SERIAL_PREPARE");
            const bool forceSerial =
                serialFlag && (std::string(serialFlag) == "1" || std::string(serialFlag) == "true");

            // Extract every remaining root in parallel. One job per root symbol, recursion inside
            // the job stays serial, exactly like the original implementation.
            if (symbols.size() > 1 && !forceSerial) {
                // Measured on a 12-core machine: 4 workers is the fastest configuration. More
                // workers only add host-mutex queueing - 8 workers was ~30 % slower than 4 - so
                // the default is capped.
                uint32_t threadCount = std::thread::hardware_concurrency();
                threadCount = threadCount > 1 ? threadCount - 1 : 1;
                threadCount = std::min<uint32_t>(threadCount, 4);

                BS::thread_pool pool(threadCount);
                for (size_t i = 1; symbols.size() > i; i++) {
                    pool.detach_task([&, i]() {
                        const auto rootStart = std::chrono::steady_clock::now();
                        diagnostics.Report(std::format("root-start={} name={}", i, SymbolName(symbols[i])));
                        try {
                            if (cancellationPoint)
                                cancellationPoint();
                            roots[i] = PrepareRoot(symbols[i]);
                        } catch (...) {
                            recordError(i);
                        }
                        diagnostics.Report(
                            std::format("root-done={} {} ok={}", i, diagnostics.Elapsed(rootStart), roots[i] ? 1 : 0));
                        preparedRoots.fetch_add(1);
                        if (prepareProgress)
                            prepareProgress(preparedRoots.load(), symbols.size());
                    });
                }

                // Workers may queue thread-affine host calls. Keep draining them while the pool
                // finishes; a final drain catches tasks queued just before the last worker exited.
                while (!pool.wait_for(std::chrono::milliseconds(10)))
                    FCM::PluginModule::Instance().PumpPublishThreadTasks();
                FCM::PluginModule::Instance().PumpPublishThreadTasks();
            } else {
                for (size_t i = 1; symbols.size() > i; i++) {
                    const auto rootStart = std::chrono::steady_clock::now();
                    diagnostics.Report(std::format("root-start={} name={}", i, SymbolName(symbols[i])));
                    try {
                        roots[i] = PrepareRoot(symbols[i]);
                    } catch (...) {
                        recordError(i);
                    }
                    diagnostics.Report(
                        std::format("root-done={} {} ok={}", i, diagnostics.Elapsed(rootStart), roots[i] ? 1 : 0));
                    preparedRoots.fetch_add(1);
                    if (prepareProgress)
                        prepareProgress(preparedRoots.load(), symbols.size());
                }
            }
        }

        // Commit everything on this thread in the recorded depth-first order.
        if (commitStarted)
            commitStarted(symbols.size());
        for (size_t i = 0; symbols.size() > i; i++) {
            if (cancellationPoint)
                cancellationPoint();
            if (errors[i]) {
                if (IsPreparationAborted(errors[i]))
                    continue;
                std::rethrow_exception(errors[i]);
            }

            PreparedSymbol* root = roots[i];
            if (!root) {
                throw FCM::FCMPluginException(symbols[i].library_item,
                                              FCM::FCMPluginException::Reason::SYMBOL_EXPORT_FAIL);
            }

            const auto commitRootStart = std::chrono::steady_clock::now();
            ResourceReference ref(CommitSymbol(*root));
            diagnostics.Report(std::format("commit-root={} name={} {}",
                                           i,
                                           SymbolName(symbols[i]),
                                           diagnostics.Elapsed(commitRootStart)));
            if (!ref) {
                throw FCM::FCMPluginException(symbols[i].library_item,
                                              FCM::FCMPluginException::Reason::SYMBOL_EXPORT_FAIL);
            }

            if (root && root->cacheable && root->cacheKey != SymbolCacheKey{})
                m_rootCacheKeys[i] = root->cacheKey;
        }

        // Clear document library cache to avoid collision between different documents
        m_symbolClaims.clear();
        m_cachedResourceClaims.clear();
        m_cachedSymbolClaims.clear();
    }

    bool ResourcePublisher::PublishCachedRoots(const std::vector<CachedSymbolRoot>& roots) {
        FCM::PluginModule::Instance().SetPublishThread();

        std::vector<std::unique_ptr<PreparedSymbol>> preparedRoots;
        preparedRoots.reserve(roots.size());
        m_rootCacheKeys.clear();
        m_rootCacheKeys.reserve(roots.size());

        // Prepare every root before committing any of them. A single missing payload must not
        // emit a partially replayed document.
        for (const CachedSymbolRoot& root : roots) {
            if (cancellationPoint)
                cancellationPoint();

            SymbolContext context(root.payload.name, FromWriterType(root.payload.type));
            context.linkage_name = root.payload.linkage;
            context.looping = root.payload.playback;
            context.isMaskContent = root.payload.isMaskContent;
            auto prepared = std::make_unique<PreparedSymbol>(context);
            prepared->required.store(true);
            prepared->writerRequired.store(true);
            PreparedSymbol* raw = prepared.get();

            if (!ApplyCachedPayload(*raw, root.key, root.payload, true)) {
                diagnostics.ReportError(std::format("cached-root-failed name={} requests={}",
                                                    SymbolName(context),
                                                    root.payload.requests.size()));
                return false;
            }
            raw->cacheLoaded = true;
            preparedRoots.push_back(std::move(prepared));
            m_rootCacheKeys.push_back(root.key);
        }

        for (std::unique_ptr<PreparedSymbol>& root : preparedRoots) {
            if (!CommitSymbol(*root)) {
                diagnostics.ReportError("cached-root-commit-failed name=" + SymbolName(*root->context));
                return false;
            }
        }

        m_cachedSymbolClaims.clear();
        m_cachedResourceClaims.clear();
        return true;
    }

    void ResourcePublisher::CheckCancellation() {
        if (cancellationPoint)
            cancellationPoint();
    }

    void ResourcePublisher::GetExportSymbols(
        FCM::FCMListPtr libraryItems, std::vector<SymbolContext>& result,
        std::unordered_map<std::u16string, FCM::AutoPtr<DOM::ILibraryItem>>& itemsByName) {
        uint32_t itemCount = 0;
        libraryItems->Count(itemCount);

        uint32_t itemIndex = itemCount;
        for (uint32_t i = 0; i < itemCount; i++) {
            FCM::AutoPtr<DOM::ILibraryItem> item = libraryItems[--itemIndex];

            FCM::AutoPtr<DOM::LibraryItem::IFolderItem> folderItem = item;
            if (folderItem) {
                FCM::FCMListPtr childrens;
                folderItem->GetChildren(childrens.m_Ptr);

                GetExportSymbols(childrens, result, itemsByName);
            } else {
                FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem = item;
                if (!symbolItem)
                    continue;

                FCM::AutoPtr<FCM::IFCMDictionary> dict;

                FCM::Result status = item->GetProperties(dict.m_Ptr);
                if (FCM_FAILURE_CODE(status) || dict == nullptr)
                    continue;

                FCM::U_Int32 valueLen = 0;
                FCM::FCMDictRecTypeID type;
                status = dict->GetInfo(kLibProp_LinkageClass_DictKey, type, valueLen);
                if (FCM_FAILURE_CODE(status) || type != FCM::FCMDictRecTypeID::StringRep8 || valueLen == 0)
                    continue;

                result.emplace_back(item);
                itemsByName.emplace(result.back().name, item);
            }
        }
    }

    void ResourcePublisher::SetIdOffset(uint16_t offset) {
        m_id += offset;
    }

    std::vector<ResourcePublisher::PreparedSymbol*>& ResourcePublisher::Sink() {
        static thread_local std::vector<PreparedSymbol*> stack;
        return stack;
    }

    uint16_t ResourcePublisher::AllocateProvisional() {
        return (uint16_t) m_provisional++;
    }

    ISymbolCacheProvider* ResourcePublisher::SymbolCache() const {
        return m_writer.SymbolCache();
    }

    SymbolCacheKey ResourcePublisher::NextRequestKey() const {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled())
            return {};

        const std::vector<PreparedSymbol*>& sink = Sink();
        if (sink.empty() || !sink.back()->cacheable)
            return {};

        return cache->DeriveKey(sink.back()->cacheKey, static_cast<uint32_t>(sink.back()->requests.size()));
    }

    CachedSymbolRequest ResourcePublisher::DescribeRequest(const PreparedRequest& request) const {
        CachedSymbolRequest result;
        result.key = request.payloadKey;
        result.callKey = request.callKey;

        // Metadata belongs to the call site. The owner below only says which cached writer
        // holds the bytes; it must not overwrite the requesting symbol's identity.
        result.name = request.callName;
        result.linkage = request.callLinkage;
        result.playback = request.callPlayback;
        result.isMaskContent = request.callIsMaskContent;

        switch (request.kind) {
            case PreparedRequest::Kind::Symbol:
                result.kind = CachedSymbolRequest::Kind::Symbol;
                if (request.symbol && request.symbol->context) {
                    // A library symbol can be prepared many times with different per-instance
                    // contexts; those variants dedupe to one writer whose payload lives under
                    // the owner's key. Keep both identities separate so replay can load the
                    // owner writer while rebuilding the original call-site context.
                    result.key = request.symbol->cacheKey;
                    result.required = request.callRequired;
                    result.provisional = request.symbol->provisional;
                }
                break;

            case PreparedRequest::Kind::Resource:
                result.kind = CachedSymbolRequest::Kind::Resource;
                if (request.resource && request.resource->context) {
                    result.key = request.resource->cacheKey;
                    result.required = request.callRequired;
                    result.provisional = request.resource->provisional;
                }
                break;

            case PreparedRequest::Kind::Modifier:
                result.kind = CachedSymbolRequest::Kind::Modifier;
                if (request.modifier) {
                    result.modifier = request.modifier->type;
                    result.provisional = request.modifier->provisional;
                }
                break;
        }

        return result;
    }

    void ResourcePublisher::RecordRequest(const PreparedRequest& request) {
        std::vector<PreparedSymbol*>& sink = Sink();
        if (sink.empty())
            return;

        PreparedRequest stored = request;
        if (stored.callKey == SymbolCacheKey{})
            stored.callKey = NextRequestKey();

        // Replayed calls carry their original call-site metadata. Replacing it with the
        // deduplicated owner's context made a cached child mutate on every warm publish.
        if (!stored.callMetadataFromCache) {
            const SymbolContext* callSite = sink.back()->context.get();
            if (request.kind == PreparedRequest::Kind::Symbol && request.symbol && request.symbol->context)
                callSite = request.symbol->context.get();
            else if (request.kind == PreparedRequest::Kind::Resource && request.resource && request.resource->context)
                callSite = request.resource->context.get();

            if (callSite) {
                stored.callName = callSite->name;
                stored.callLinkage = callSite->linkage_name;
                stored.callPlayback = callSite->looping;
                stored.callIsMaskContent = callSite->isMaskContent;
            }
        }

        sink.back()->requests.push_back(stored);
    }

    ResourcePublisher::PreparedResource* ResourcePublisher::PrepareCachedResource(const CachedSymbolRequest& request,
                                                                                  bool required) {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled())
            return nullptr;

        const SymbolCacheKey payloadKey = request.key;
        if (payloadKey == SymbolCacheKey{})
            return nullptr;

        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);
            auto existing = m_cachedResourceClaims.find(payloadKey);
            if (existing != m_cachedResourceClaims.end()) {
                existing->second->required.fetch_or(required);
                return existing->second;
            }
        }

        CachedSymbolPayload payload;
        if (!cache->TryLoad(request.key, payload) ||
            (payload.type != WriterType::Graphic && payload.type != WriterType::TextField)) {
            return nullptr;
        }

        SymbolContext::SymbolType type = payload.type == WriterType::Graphic ? SymbolContext::SymbolType::Graphic
                                                                             : SymbolContext::SymbolType::Unknown;
        // Inline dedupe belongs to the captured owner. Request metadata is recorded separately
        // and must not change which writer the cold build would have shared.
        auto resource = std::make_unique<PreparedInline>(SymbolContext(payload.name, type));
        resource->context->linkage_name = payload.linkage;
        resource->context->looping = payload.playback;
        resource->context->isMaskContent = payload.isMaskContent;
        resource->required.store(required || payload.required);
        resource->hasContent = payload.hasContent;
        resource->cacheKey = payloadKey;
        resource->cacheable = true;

        wk::Ref<IDisplayObjectWriter> writer;
        if (!cache->RestoreWriter(payload, *resource->context, writer))
            return nullptr;

        resource->writer = writer;
        resource->hash = writer->HashCode();

        // Cold builds deduplicate inline shapes/textfields by {context, hash}. Replay must
        // apply the same rule: request.key is a parent-local ordinal, so two parents that
        // recorded the same authored shape under different ordinals would otherwise create two
        // writers and commit the subtree twice.
        ResourceClaim claim;
        bool owner = false;
        std::shared_ptr<std::promise<PreparedResource*>> promise;
        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);
            auto& claims = m_inlineClaims[(size_t) writer->Type()];
            const InlineClaimKey inlineKey{*resource->context, resource->hash};
            auto existing = claims.find(inlineKey);
            if (existing != claims.end()) {
                claim = existing->second;
                claim.resource->required.fetch_or(required);
            } else {
                claim.resource = resource.get();
                promise = std::make_shared<std::promise<PreparedResource*>>();
                claim.future = promise->get_future().share();
                claims.emplace(inlineKey, claim);
                m_prepared.push_back(std::move(resource));
                claim.resource->provisional = AllocateProvisional();
                owner = true;
            }
            m_cachedResourceClaims.emplace(payloadKey, claim.resource);
        }

        if (!owner)
            return claim.future.valid() ? claim.future.get() : claim.resource;

        promise->set_value(claim.resource);
        return claim.resource;
    }

    bool ResourcePublisher::ApplyCachedPayload(PreparedSymbol& prepared, const SymbolCacheKey& payloadKey,
                                               const CachedSymbolPayload& payload, bool required) {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled())
            return false;
        if (payloadKey == SymbolCacheKey{})
            return false;

        wk::Ref<IDisplayObjectWriter> writer;
        if (!diagnostics.Measure(PublisherDiagnostics::Stage::Restore,
                                 [&] { return cache->RestoreWriter(payload, *prepared.context, writer); }))
            return false;

        {
            std::lock_guard<std::mutex> lock(prepared.writerMutex);
            prepared.writer = writer;
            prepared.hash = writer->Type() == WriterType::MovieClip ? 0 : writer->HashCode();
            prepared.hasContent = payload.hasContent;
            prepared.required.fetch_or(required || payload.required);
            prepared.writerRequired.store(required || payload.required);
        }

        // Objects dedupe by payload owner, exactly as in a fresh build. Call-site metadata is
        // carried in each request; it must not split objects that cold would have shared.
        prepared.cacheKey = payloadKey;
        prepared.cacheable = true;
        if (prepared.provisional == ResourceReference::Null)
            prepared.provisional = AllocateProvisional();

        struct SinkGuard {
            std::vector<PreparedSymbol*>& stack;

            explicit SinkGuard(PreparedSymbol& symbol) :
                stack(Sink()) {
                stack.push_back(&symbol);
            }

            ~SinkGuard() { stack.pop_back(); }
        } sinkGuard(prepared);

        // Replayed children get fresh provisional ids. The cached writer still carries the
        // provisional ids from the publish that captured it, so translate them before the
        // normal commit remap runs.
        std::unordered_map<uint16_t, uint16_t> provisionalRemap;
        bool replayComplete = true;

        size_t failedRequestIndex = 0;
        for (size_t requestIndex = 0; requestIndex < payload.requests.size(); ++requestIndex) {
            const CachedSymbolRequest& request = payload.requests[requestIndex];
            const bool requestRequired = request.required;
            switch (request.kind) {
                case CachedSymbolRequest::Kind::Symbol: {
                    PreparedSymbol* child = PrepareReplayedSymbol(request, requestRequired);
                    if (!child)
                        child = PrepareCachedSymbol(request, requestRequired);
                    if (!child) {
                        failedRequestIndex = requestIndex;
                        replayComplete = false;
                        break;
                    }
                    if (request.provisional != ResourceReference::Null)
                        provisionalRemap[request.provisional] = child->provisional;
                    if (child->CanReference(requestRequired)) {
                        RecordRequest(PreparedRequest{PreparedRequest::Kind::Symbol,
                                                      child,
                                                      nullptr,
                                                      nullptr,
                                                      request.key,
                                                      request.callKey,
                                                      request.name,
                                                      request.linkage,
                                                      request.playback,
                                                      request.isMaskContent,
                                                      request.required});
                    }
                    break;
                }

                case CachedSymbolRequest::Kind::Resource: {
                    PreparedResource* child = PrepareCachedResource(request, requestRequired);
                    if (!child) {
                        failedRequestIndex = requestIndex;
                        replayComplete = false;
                        break;
                    }
                    if (request.provisional != ResourceReference::Null)
                        provisionalRemap[request.provisional] = child->provisional;
                    if (child->CanReference(requestRequired)) {
                        RecordRequest(PreparedRequest{PreparedRequest::Kind::Resource,
                                                      nullptr,
                                                      child,
                                                      nullptr,
                                                      request.key,
                                                      request.callKey,
                                                      request.name,
                                                      request.linkage,
                                                      request.playback,
                                                      request.isMaskContent,
                                                      request.required});
                    }
                    break;
                }

                case CachedSymbolRequest::Kind::Modifier: {
                    const ResourceReference reference = AddModifier(request.modifier);
                    if (request.provisional != ResourceReference::Null)
                        provisionalRemap[request.provisional] = reference.GetId();
                    break;
                }
            }

            if (!replayComplete)
                break;
        }

        // A cached parent is useless unless every child can be replayed. Fall back to a fresh
        // build instead of emitting stale provisional ids.
        if (!replayComplete) {
            const CachedSymbolRequest& failed = payload.requests[failedRequestIndex];
            diagnostics.Report(std::format("cached-request-failed name={} index={} kind={} child={}",
                                           SymbolName(*prepared.context),
                                           failedRequestIndex,
                                           static_cast<int>(failed.kind),
                                           FCM::Locale::ToUtf8(failed.name)));
            return false;
        }

        // Remap only the ids here. Instance-table rebuild belongs to the single commit-time
        // remap; doing it twice corrupted cached movieclip frame element indices.
        diagnostics.Measure(PublisherDiagnostics::Stage::ReplayRemap, [&] {
            writer->ApplyResourceRemap(provisionalRemap, false);
            return true;
        });
        return true;
    }

    ResourcePublisher::PreparedSymbol* ResourcePublisher::PrepareCachedSymbol(const CachedSymbolRequest& request,
                                                                              bool required) {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled())
            return nullptr;

        auto item = m_itemsByName.find(request.name);
        if (item == m_itemsByName.end())
            return nullptr;

        FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem = item->second;
        if (!symbolItem)
            return nullptr;

        // Reuse the normal claim/cache path so replayed symbols get the same
        // required aggregation and fallback-to-host behavior as fresh builds.
        SymbolContext context(symbolItem);
        context.looping = request.playback;
        context.isMaskContent = request.isMaskContent;
        return PrepareSymbol(context, symbolItem, required);
    }

    ResourcePublisher::PreparedSymbol* ResourcePublisher::PrepareReplayedSymbol(const CachedSymbolRequest& request,
                                                                                bool required) {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled())
            return nullptr;

        const SymbolCacheKey payloadKey = request.key;
        if (payloadKey == SymbolCacheKey{})
            return nullptr;

        PreparedSymbol* existing = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);
            auto found = m_cachedSymbolClaims.find(payloadKey);
            if (found != m_cachedSymbolClaims.end())
                existing = found->second;
        }
        if (existing) {
            existing->required.fetch_or(required);
            if (required && !existing->writerRequired.load()) {
                auto item = m_itemsByName.find(existing->context->name);
                if (item != m_itemsByName.end()) {
                    FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem = item->second;
                    if (symbolItem)
                        RebuildSymbolIfRequired(*existing, symbolItem);
                }
            }
            return existing;
        }

        CachedSymbolPayload payload;
        if (!cache->TryLoad(request.key, payload))
            return nullptr;

        // Replaying a payload captured from a non-required call site would keep its static
        // writer even when this call site needs a reference. Use the normal fresh path so
        // required propagation and recorded requests match a cold build.
        if (required && !payload.required)
            return PrepareCachedSymbol(request, required);

        // A call site may point at a deduplicated owner. Rebuild that owner from its payload
        // identity; the call-site identity remains on the request stored below.
        SymbolContext context(payload.name, FromWriterType(payload.type));
        context.linkage_name = payload.linkage;
        context.looping = payload.playback;
        context.isMaskContent = payload.isMaskContent;

        // Cold builds dedupe library symbols by SymbolContext. Replay must use the same claim
        // map, otherwise two parents that recorded the same symbol under different payload
        // keys create separate owners and commit the subtree twice.
        bool reuseExisting = false;
        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);
            reuseExisting = m_symbolClaims.find(context) != m_symbolClaims.end();
        }
        if (reuseExisting)
            return PrepareCachedSymbol(request, required);

        auto prepared = std::make_unique<PreparedSymbol>(context);
        prepared->required.store(required || payload.required);
        prepared->writerRequired.store(required || payload.required);

        ResourceClaim claim;
        claim.resource = prepared.get();
        std::shared_ptr<std::promise<PreparedResource*>> promise;
        bool owner = false;
        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);
            auto [it, inserted] = m_symbolClaims.emplace(context, claim);
            if (inserted) {
                promise = std::make_shared<std::promise<PreparedResource*>>();
                it->second.future = promise->get_future().share();
                claim = it->second;
                m_symbols.push_back(std::move(prepared));
                owner = true;
            } else {
                claim = it->second;
                claim.resource->required.fetch_or(required);
            }
            m_cachedSymbolClaims.emplace(payloadKey, static_cast<PreparedSymbol*>(claim.resource));
        }

        if (!owner) {
            PreparedSymbol* raw = claim.future.valid() ? static_cast<PreparedSymbol*>(claim.future.get())
                                                       : static_cast<PreparedSymbol*>(claim.resource);
            if (raw && required && !raw->writerRequired.load()) {
                auto item = m_itemsByName.find(raw->context->name);
                if (item != m_itemsByName.end()) {
                    FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem = item->second;
                    if (symbolItem)
                        RebuildSymbolIfRequired(*raw, symbolItem);
                }
            }
            return raw;
        }

        PreparedSymbol* raw = static_cast<PreparedSymbol*>(claim.resource);
        if (!ApplyCachedPayload(*raw, request.key, payload, required)) {
            promise->set_value(nullptr);
            return nullptr;
        }

        raw->cacheLoaded = true;
        promise->set_value(raw);
        return raw;
    }

    ResourcePublisher::PreparedSymbol* ResourcePublisher::PrepareRoot(SymbolContext& symbol) {
        CheckCancellation();
        FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> item = symbol.library_item;
        if (!item) {
            throw FCM::FCMPluginException(symbol, FCM::FCMPluginException::Reason::UNKNOWN_LIBRARY_ITEM);
        }

        return PrepareSymbol(symbol, item, true);
    }

    ResourcePublisher::PreparedSymbol* ResourcePublisher::PrepareSymbol(
        SymbolContext& symbol, const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item, bool required) {
        CheckCancellation();
        ResourceClaim claim;
        bool owner = false;
        std::shared_ptr<std::promise<PreparedResource*>> promise;

        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);

            auto cached = m_symbolClaims.find(symbol);
            if (cached != m_symbolClaims.end()) {
                claim = cached->second;

                // "Required" is a property of every call site, not of the thread that won the
                // claim. Aggregate it so the static/movieclip choice is order independent.
                claim.resource->required.fetch_or(required);
            } else {
                auto prepared = std::make_unique<PreparedSymbol>(symbol);
                prepared->required.store(required);
                prepared->writerRequired.store(false);

                PreparedSymbol* raw = prepared.get();
                m_symbols.push_back(std::move(prepared));

                promise = std::make_shared<std::promise<PreparedResource*>>();
                claim.resource = raw;
                claim.future = promise->get_future().share();
                m_symbolClaims.emplace(symbol, claim);

                owner = true;
            }
        }

        // Another thread owns this symbol, wait for it without holding any lock
        if (!owner) {
            // A thread that owns the host mutex must never block here: the owning thread needs
            // that same mutex to finish the symbol. Fail fast instead of hanging.
            if (FCM::HostLifetimeLock::Depth() != 0) {
                throw std::runtime_error("Waiting on symbol '" + FCM::Locale::ToUtf8(symbol.name) +
                                         "' while holding the host mutex");
            }

            if (claim.future.wait_for(std::chrono::minutes(10)) != std::future_status::ready) {
                throw std::runtime_error("Symbol preparation deadlock: " + FCM::Locale::ToUtf8(symbol.name));
            }

            PreparedResource* existing = claim.future.get();
            PreparedSymbol* prepared = static_cast<PreparedSymbol*>(existing);
            if (!prepared)
                return nullptr;

            // The owner may have built a static shape before this call site (which needs a
            // movieclip) was reached. Rebuild once with the aggregated flag.
            if (required)
                RebuildSymbolIfRequired(*prepared, item);

            return prepared;
        }

        PreparedSymbol* prepared = static_cast<PreparedSymbol*>(claim.resource);
        const std::string name = SymbolName(symbol);

        ISymbolCacheProvider* cache = SymbolCache();
        if (cache && cache->IsEnabled()) {
            const auto keyStart = std::chrono::steady_clock::now();
            diagnostics.Report(std::format("symbol-key-start name={}", name));
            const SymbolCacheKey key =
                diagnostics.Measure(PublisherDiagnostics::Stage::Key, [&] { return cache->KeyForSymbol(symbol); });
            diagnostics.Report(std::format("symbol-key-done name={} {}", name, diagnostics.Elapsed(keyStart)));

            // Reuse this key in BuildSymbol(); KeyForSymbol() hashes the XFL symbol subtree and
            // must not run twice for the same claim.
            prepared->cacheKey = key;
            prepared->cacheable = true;

            CachedSymbolPayload payload;
            const auto loadStart = std::chrono::steady_clock::now();
            diagnostics.Report(std::format("symbol-load-start name={}", name));
            const bool loaded = cache->TryLoad(key, payload);
            diagnostics.Report(std::format("symbol-load-done name={} {} hit={} requests={}",
                                           name,
                                           diagnostics.Elapsed(loadStart),
                                           loaded ? 1 : 0,
                                           payload.requests.size()));

            if (loaded && (!required || payload.required)) {
                const auto replayStart = std::chrono::steady_clock::now();
                diagnostics.Report(
                    std::format("symbol-replay-start name={} requests={}", name, payload.requests.size()));
                const bool replayed = diagnostics.Measure(PublisherDiagnostics::Stage::Replay, [&] {
                    return ApplyCachedPayload(*prepared, key, payload, required);
                });
                diagnostics.Report(std::format("symbol-replay-done name={} {} ok={}",
                                               name,
                                               diagnostics.Elapsed(replayStart),
                                               replayed ? 1 : 0));
                if (replayed) {
                    // A replayed reference addresses the same payload key. Register this
                    // object so PrepareReplayedSymbol() reuses it instead of creating a second
                    // owner and committing the same subtree again.
                    {
                        std::lock_guard<std::mutex> lock(m_prepareMutex);
                        m_cachedSymbolClaims.emplace(key, prepared);
                    }
                    prepared->cacheLoaded = true;
                    promise->set_value(prepared);
                    return prepared;
                }
            }
        }

        // A failed replay may have recorded a prefix of requests. A fresh build records the
        // whole subtree again, so discard the partial list first.
        prepared->requests.clear();

        PreparedResource* result = nullptr;
        try {
            // Build with this call site's requirement. Rebuilding a static shape as a movieclip
            // later doubled the entire build for every named graphic instance. Aggregated
            // "required" from later call sites is still handled below.
            const auto buildStart = std::chrono::steady_clock::now();
            diagnostics.Report(std::format("symbol-build-start name={} mask={} required={}",
                                           name,
                                           symbol.isMaskContent ? 1 : 0,
                                           required ? 1 : 0));
            result = diagnostics.Measure(PublisherDiagnostics::Stage::FreshBuild,
                                         [&] { return BuildSymbol(*prepared, item, required, true); });
            int writerType = -1;
            {
                std::lock_guard<std::mutex> lock(prepared->writerMutex);
                if (prepared->writer)
                    writerType = static_cast<int>(prepared->writer->Type());
            }
            diagnostics.Report(std::format("symbol-build-done name={} mask={} required={} type={} {}",
                                           name,
                                           symbol.isMaskContent ? 1 : 0,
                                           required ? 1 : 0,
                                           writerType,
                                           diagnostics.Elapsed(buildStart)));

            bool needsRebuild;
            {
                std::lock_guard<std::mutex> lock(m_prepareMutex);
                needsRebuild = prepared->required.load() && !prepared->writerRequired.load();
            }

            // A required reference may have arrived between claim insertion and this point
            if (needsRebuild)
                RebuildSymbolIfRequired(*prepared, item);
        } catch (...) {
            promise->set_exception(std::current_exception());
            throw;
        }

        promise->set_value(result);
        return static_cast<PreparedSymbol*>(result);
    }

    ResourcePublisher::PreparedResource* ResourcePublisher::BuildSymbol(
        PreparedSymbol& prepared, const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item, bool required,
        bool initial) {
        CheckCancellation();

        struct SinkGuard {
            std::vector<PreparedSymbol*>& stack;

            explicit SinkGuard(PreparedSymbol& symbol) :
                stack(Sink()) {
                stack.push_back(&symbol);
            }

            ~SinkGuard() { stack.pop_back(); }
        } sinkGuard(prepared);

        // There is deliberately no build-wide gate here. Host calls are serialised by the
        // per-call HostGate, and the whole host (calls *and* object lifetimes) shares one
        // mutex. Holding that mutex for a whole build would deadlock: a build waits for
        // symbols other workers own, and those workers need the same mutex to finish.
        try {
            const std::string name = SymbolName(*prepared.context);

            // Cache identity must exist before Generate(): inline resources derive their
            // keys from the owning symbol through NextRequestKey() while the timeline is
            // being built. Computing it afterwards left those request keys all zero and
            // made cached root replay fail.
            if (ISymbolCacheProvider* cache = SymbolCache(); cache && cache->IsEnabled()) {
                // PrepareSymbol() may already have derived this key for the load attempt. Hashing
                // the XFL symbol subtree twice per build was pure overhead on cold publishes.
                if (!prepared.cacheable || prepared.cacheKey == SymbolCacheKey{}) {
                    const auto cacheKeyStart = std::chrono::steady_clock::now();
                    prepared.cacheKey = diagnostics.Measure(PublisherDiagnostics::Stage::Key,
                                                            [&] { return cache->KeyForSymbol(*prepared.context); });
                    prepared.cacheable = true;
                    diagnostics.Report(std::format("build-key name={} {}", name, diagnostics.Elapsed(cacheKeyStart)));
                }
            } else {
                prepared.cacheKey = SymbolCacheKey{};
                prepared.cacheable = false;
            }

            FCM::AutoPtr<DOM::ITimeline> timeline;
            const auto timelineStart = std::chrono::steady_clock::now();
            {
                FCM::PluginModule::HostGate structure_gate(FCM::PluginModule::HostScope::Structure);
                item->GetTimeLine(timeline.m_Ptr);
            }
            diagnostics.Report(std::format("build-timeline name={} {}", name, diagnostics.Elapsed(timelineStart)));

            const auto generateStart = std::chrono::steady_clock::now();
            wk::Ref<IDisplayObjectWriter> writer = symbolGenerator.Generate(*prepared.context, timeline, required);
            diagnostics.Report(std::format("build-generate name={} {}", name, diagnostics.Elapsed(generateStart)));

            if (!writer) {
                {
                    std::lock_guard<std::mutex> lock(prepared.writerMutex);
                    prepared.writer = nullptr;
                    prepared.hash = 0;
                    prepared.hasContent = false;
                }
                prepared.required.store(true);
                prepared.writerRequired.store(true);
                return nullptr;
            }

            const auto finalizeStart = std::chrono::steady_clock::now();
            writer->PreFinalize();

            // Movieclips hash their children ids, which are only final after commit
            std::size_t hash = writer->Type() != WriterType::MovieClip ? writer->HashCode() : 0;
            bool hasContent = writer->HasContent();
            diagnostics.Report(std::format("build-prefinalize name={} {}", name, diagnostics.Elapsed(finalizeStart)));
            {
                std::lock_guard<std::mutex> lock(prepared.writerMutex);
                prepared.writer = writer;
                prepared.hash = hash;
                if (initial)
                    prepared.hasContent = hasContent;
            }

            if (prepared.provisional == ResourceReference::Null)
                prepared.provisional = AllocateProvisional();

            // "required" only affects generation when the static-shape conversion was possible
            prepared.required.fetch_or(required);
            prepared.writerRequired.store(required || writer->Type() != WriterType::Graphic ||
                                          !prepared.context->linkage_name.empty() ||
                                          prepared.context->slicing.IsEnabled());
        } catch (...) {
            throw;
        }

        return &prepared;
    }

    void ResourcePublisher::RebuildSymbolIfRequired(PreparedSymbol& prepared,
                                                    const FCM::AutoPtr<DOM::LibraryItem::ISymbolItem>& item) {
        std::lock_guard<std::mutex> lock(prepared.generationMutex);

        if (prepared.writerRequired.load())
            return;

        // The first writer is discarded entirely, so its recorded requests must go too.
        // Otherwise the commit would replay a subtree that is no longer part of the file.
        prepared.requests.clear();

        const auto rebuildStart = std::chrono::steady_clock::now();
        diagnostics.Report(std::format("symbol-rebuild-start name={}", SymbolName(*prepared.context)));
        diagnostics.Measure(PublisherDiagnostics::Stage::FreshBuild,
                            [&] { return BuildSymbol(prepared, item, true, false); });
        diagnostics.Report(std::format("symbol-rebuild-done name={} {}",
                                       SymbolName(*prepared.context),
                                       diagnostics.Elapsed(rebuildStart)));
        prepared.cacheLoaded = false;
    }

    ResourceReference ResourcePublisher::AddLibraryItem(SymbolContext& symbol,
                                                        const FCM::AutoPtr<DOM::ILibraryItem>& item, bool required) {
        CheckCancellation();
        FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbol_item = item;

        if (symbol_item) {
            PreparedSymbol* prepared = PrepareSymbol(symbol, symbol_item, required);
            if (!prepared)
                return ResourceReference();

            // A non-required call site cannot reference a contentless object, because Finalize
            // would refuse to emit it. Evaluated per call site, so the result never depends on
            // which thread prepared the symbol.
            if (!prepared->CanReference(required))
                return ResourceReference();

            RecordRequest(PreparedRequest{PreparedRequest::Kind::Symbol, prepared, nullptr, nullptr, {}, {}, required});
            return ResourceReference(prepared->provisional);
        }

        FCM::AutoPtr<DOM::LibraryItem::IMediaItem> media_item = item;
        if (media_item)
            return PrepareMediaSymbol(symbol, media_item, required);

        throw FCM::FCMPluginException(symbol, FCM::FCMPluginException::Reason::UNKNOWN_LIBRARY_ITEM);
    }

    ResourceReference ResourcePublisher::PrepareMediaSymbol(
        SymbolContext& symbol, const FCM::AutoPtr<DOM::LibraryItem::IMediaItem>& media_item, bool required) {
        CheckCancellation();
        FCM::AutoPtr<FCM::IFCMUnknown> unknownMedia;
        {
            FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);
            media_item->GetMediaInfo(unknownMedia.m_Ptr);
        }

        FCM::AutoPtr<DOM::MediaInfo::IBitmapInfo> bitmap = unknownMedia;
        if (!bitmap)
            return ResourceReference();

        const SymbolCacheKey requestKey = NextRequestKey();
        auto resource = std::make_unique<PreparedInline>(symbol);
        resource->required.store(required);
        resource->cacheKey = requestKey;
        resource->cacheable = requestKey != SymbolCacheKey{};

        wk::Ref<SharedShapeWriter> writer = m_writer.AddShape(*resource->context);
        resource->writer = writer;

        BitmapElement element(*resource->context, media_item, DOM::Utils::MATRIX2D());
        writer->AddGraphic(element);

        PreparedResource* prepared = PrepareResource(std::move(resource), true);
        if (!prepared || !prepared->CanReference(required))
            return ResourceReference();

        RecordRequest(PreparedRequest{PreparedRequest::Kind::Resource, nullptr, prepared, nullptr, {}, {}, required});
        return ResourceReference(prepared->provisional);
    }

    ResourceReference ResourcePublisher::AddModifier(MaskedLayerState type) {
        CheckCancellation();
        PreparedModifier* modifier = nullptr;

        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);

            auto cached = m_modifierCache.find(type);
            if (cached != m_modifierCache.end()) {
                modifier = cached->second;
            } else {
                auto prepared = std::make_unique<PreparedModifier>();
                prepared->type = type;
                prepared->provisional = AllocateProvisional();

                modifier = prepared.get();
                m_modifiers.push_back(std::move(prepared));
                m_modifierCache.emplace(type, modifier);
            }
        }

        RecordRequest(PreparedRequest{PreparedRequest::Kind::Modifier, nullptr, nullptr, modifier, {}, {}, true});
        return ResourceReference(modifier->provisional);
    }

    ResourceReference ResourcePublisher::AddTextField(
        SymbolContext& symbol, const FCM::AutoPtr<DOM::FrameElement::IClassicText>& textfieldData,
        const std::optional<FCM::FCMListPtr>& filters) {
        const SymbolCacheKey requestKey = NextRequestKey();
        auto resource = std::make_unique<PreparedInline>(symbol);
        resource->cacheKey = requestKey;
        resource->cacheable = requestKey != SymbolCacheKey{};

        wk::Ref<SharedTextFieldWriter> writer = m_writer.AddTextField(*resource->context);
        resource->writer = writer;

        TextFieldGenerator::Generate(writer, textfieldData);

        if (filters.has_value()) {
            FCM::PluginModule::HostGate elements_gate(FCM::PluginModule::HostScope::Elements);

            uint32_t filterCount = 0;
            filters.value()->Count(filterCount);

            for (uint32_t i = 0; filterCount > i; i++) {
                FCM::IFCMUnknown* filterUnknown = (*filters.value())[i];
                FCM::AutoPtr<DOM::GraphicFilter::IGlowFilter> glowFilter = filterUnknown;
                FCM::AutoPtr<DOM::GraphicFilter::IDropShadowFilter> shadowFilter = filterUnknown;

                if (glowFilter) {
                    GlowFilter filter;
                    glowFilter->IsEnabled((FCM::Boolean&) filter.enabled);
                    glowFilter->GetInnerShadow((FCM::Boolean&) filter.inner_shadow);
                    glowFilter->GetKnockout((FCM::Boolean&) filter.knockout);
                    glowFilter->GetStrength(filter.strength);
                    glowFilter->GetQuality(filter.quality);
                    glowFilter->GetBlurX(filter.blurX);
                    glowFilter->GetBlurY(filter.blurY);
                    glowFilter->GetShadowColor(filter.color);
                    glowFilter->GetStrength(filter.strength);

                    writer->SetGlowFilter(filter);
                } else if (shadowFilter) {
                    DropShadowFilter filter;
                    shadowFilter->IsEnabled((FCM::Boolean&) filter.enabled);
                    shadowFilter->GetBlurX(filter.blurX);
                    shadowFilter->GetBlurY(filter.blurY);
                    shadowFilter->GetStrength(filter.strength);
                    shadowFilter->GetShadowColor(filter.color);
                    shadowFilter->GetQuality(filter.quality);

                    shadowFilter->GetAngle(filter.angle);
                    shadowFilter->GetDistance(filter.distance);
                    shadowFilter->GetInnerShadow((FCM::Boolean&) filter.inner_shadow);
                    shadowFilter->GetKnockout((FCM::Boolean&) filter.knockout);

                    writer->SetDropShadowFilter(filter);
                }
            }
        }

        PreparedResource* prepared = PrepareResource(std::move(resource), true);
        if (!prepared || !prepared->CanReference(true))
            return ResourceReference();

        RecordRequest(PreparedRequest{PreparedRequest::Kind::Resource, nullptr, prepared, nullptr, {}, {}, true});
        return ResourceReference(prepared->provisional);
    }

    ResourceReference ResourcePublisher::AddGroup(SymbolContext& symbol, const StaticElementsGroup& elements,
                                                  bool required) {
        const SymbolCacheKey requestKey = NextRequestKey();
        SymbolContext context(symbol.name, SymbolContext::SymbolType::Graphic);
        context.isMaskContent = symbol.isMaskContent;

        auto resource = std::make_unique<PreparedInline>(context);
        resource->required.store(required);
        resource->cacheKey = requestKey;
        resource->cacheable = requestKey != SymbolCacheKey{};

        wk::Ref<SharedShapeWriter> writer = m_writer.AddShape(*resource->context);
        resource->writer = writer;

        writer->AddGroup(symbol, elements);

        PreparedResource* prepared = PrepareResource(std::move(resource), true);
        if (!prepared || !prepared->CanReference(required))
            return ResourceReference();

        RecordRequest(PreparedRequest{PreparedRequest::Kind::Resource, nullptr, prepared, nullptr, {}, {}, required});
        return ResourceReference(prepared->provisional);
    }

    ResourcePublisher::PreparedResource* ResourcePublisher::PrepareResource(std::unique_ptr<PreparedResource> resource,
                                                                            bool deduplicate) {
        resource->writer->PreFinalize();

        WriterType type = resource->writer->Type();
        if (type != WriterType::MovieClip)
            resource->hash = resource->writer->HashCode();
        resource->hasContent = resource->writer->HasContent();

        // Movieclips can only be deduplicated by content after their children got final ids
        if (!deduplicate || type == WriterType::MovieClip) {
            resource->provisional = AllocateProvisional();

            PreparedResource* raw = resource.get();
            {
                std::lock_guard<std::mutex> lock(m_prepareMutex);
                m_prepared.push_back(std::move(resource));
                if (raw->cacheable && raw->cacheKey != SymbolCacheKey{})
                    m_cachedResourceClaims.emplace(raw->cacheKey, raw);
            }

            return raw;
        }

        ResourceClaim claim;
        bool owner = false;
        std::shared_ptr<std::promise<PreparedResource*>> promise;

        {
            std::lock_guard<std::mutex> lock(m_prepareMutex);

            auto& claims = m_inlineClaims[(size_t) type];
            const InlineClaimKey key{*resource->context, resource->hash};
            auto cached = claims.find(key);
            if (cached != claims.end()) {
                claim = cached->second;

                // Same aggregate rule as library symbols
                claim.resource->required.fetch_or(resource->required.load());
            } else {
                PreparedResource* raw = resource.get();
                m_prepared.push_back(std::move(resource));

                promise = std::make_shared<std::promise<PreparedResource*>>();
                claim.resource = raw;
                claim.future = promise->get_future().share();
                claims.emplace(InlineClaimKey{*raw->context, raw->hash}, claim);

                raw->provisional = AllocateProvisional();
                owner = true;
            }
        }

        // Identical content is already being prepared, share its reference
        if (!owner)
            return claim.future.get();

        promise->set_value(claim.resource);
        return claim.resource;
    }

    bool ResourcePublisher::CaptureCachedResource(PreparedResource& resource, CachedSymbolPayload& payload) const {
        ISymbolCacheProvider* cache = SymbolCache();
        if (!cache || !cache->IsEnabled() || !resource.cacheable || !resource.writer || !resource.context)
            return false;

        payload = CachedSymbolPayload{};
        payload.type = resource.writer->Type();
        payload.hasContent = resource.hasContent;
        payload.required = resource.required.load();
        payload.name = resource.context->name;
        payload.linkage = resource.context->linkage_name;
        payload.playback = resource.context->looping;
        payload.isMaskContent = resource.context->isMaskContent;

        if (resource.category == PreparedResource::Category::Symbol) {
            const auto& symbol = static_cast<const PreparedSymbol&>(resource);
            payload.requests.reserve(symbol.requests.size());
            for (const PreparedRequest& request : symbol.requests) {
                CachedSymbolRequest described = DescribeRequest(request);
                payload.requests.push_back(std::move(described));
            }
        }

        return cache->CaptureWriter(*resource.writer, payload);
    }

    void ResourcePublisher::StoreCachedResource(const SymbolCacheKey& key, const CachedSymbolPayload& payload) {
        if (ISymbolCacheProvider* cache = SymbolCache(); cache && cache->IsEnabled()) {
            cache->Store(key, payload);
        }
    }

    uint16_t ResourcePublisher::CommitSymbol(PreparedSymbol& symbol) {
        if (symbol.committed)
            return symbol.id;

        // A symbol that requests itself is either an invalid document or a mutual reference.
        // The original implementation recursed until it overflowed the stack.
        if (symbol.visiting)
            return ResourceReference::Null;

        symbol.visiting = true;
        CommitRequests(symbol);
        symbol.visiting = false;

        return CommitResource(symbol);
    }

    void ResourcePublisher::CommitRequests(PreparedSymbol& symbol) {
        for (const PreparedRequest& request : symbol.requests) {
            switch (request.kind) {
                case PreparedRequest::Kind::Symbol:
                    CommitSymbol(*request.symbol);
                    break;
                case PreparedRequest::Kind::Resource:
                    CommitResource(*request.resource);
                    break;
                case PreparedRequest::Kind::Modifier:
                    CommitModifier(*request.modifier);
                    break;
                default:
                    break;
            }
        }
    }

    uint16_t ResourcePublisher::CommitModifier(PreparedModifier& modifier) {
        if (modifier.committed)
            return modifier.id;

        modifier.committed = true;
        modifier.id = m_id++;

        m_writer.AddModifier(ResourceReference(modifier.id), modifier.type);
        m_idRemap[modifier.provisional] = modifier.id;

        return modifier.id;
    }

    uint16_t ResourcePublisher::CommitResource(PreparedResource& resource) {
        if (resource.committed)
            return resource.id;

        resource.committed = true;

        if (!resource.writer) {
            resource.id = ResourceReference::Null;
            return resource.id;
        }

        // Capture before remap/finalize: the stored writer keeps provisional child ids and
        // local transform indices, so a later publish can replay the same commit steps.
        // Restored writers already have a payload in the cache; recapturing them made warm
        // publishes much slower than cold ones.
        std::optional<CachedSymbolPayload> cachedPayload;
        if (resource.cacheable && !resource.cacheLoaded) {
            CachedSymbolPayload payload;
            if (diagnostics.Measure(PublisherDiagnostics::Stage::CommitCapture,
                                    [&] { return CaptureCachedResource(resource, payload); }))
                cachedPayload.emplace(std::move(payload));
        }

        // Children were committed before this resource, so their final ids are known by now
        diagnostics.Measure(PublisherDiagnostics::Stage::CommitRemap, [&] {
            resource.writer->ApplyResourceRemap(m_idRemap);
            return true;
        });

        Library* targetLibrary = nullptr;
        switch (resource.writer->Type()) {
            case WriterType::Graphic:
                targetLibrary = &m_graphics;
                break;
            case WriterType::MovieClip:
                targetLibrary = &m_movieClips;
                break;
            case WriterType::TextField:
                targetLibrary = &m_textFields;
                break;
        }

        uint16_t identifier = m_id++;
        std::size_t hash = resource.writer->HashCode();
        auto library_pair = targetLibrary->find(hash);
        bool in_library = library_pair != targetLibrary->end();
        if (in_library) {
            identifier = library_pair->second;
        }

        bool writer_success = diagnostics.Measure(PublisherDiagnostics::Stage::CommitFinalize, [&] {
            return resource.writer->Finalize(identifier, resource.required.load(), !in_library);
        });
        if (!writer_success && !in_library) {
            m_id--;
        }

        if (writer_success)
            targetLibrary->try_emplace(hash, identifier);

        // Deduplicated writers still need a standalone payload: replay addresses them by
        // resource.cacheKey. Finalize returns false for a deduplicated movieclip with no linkage,
        // but its payload is still needed for every call-site key that referenced this writer.
        if (cachedPayload)
            StoreCachedResource(resource.cacheKey, *cachedPayload);

        resource.id = writer_success || in_library ? identifier : ResourceReference::Null;

        if (resource.provisional != ResourceReference::Null)
            m_idRemap[resource.provisional] = resource.id;

        return resource.id;
    }

    void ResourcePublisher::Finalize() {
        m_writer.Finalize();
    }
}

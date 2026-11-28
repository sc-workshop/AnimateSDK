#include "SymbolContext.h"

#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Animate::Publisher {
    namespace {
        struct LibraryItemMetadata {
            // The cache is keyed by the host wrapper pointer. Keep the wrapper alive for as
            // long as the entry exists: otherwise a released wrapper can be reused for a
            // different library item and the next SymbolContext inherits its metadata.
            FCM::AutoPtr<DOM::ILibraryItem> keepAlive;
            std::u16string name;
            std::string linkage_name;
            SymbolContext::SymbolType type = SymbolContext::SymbolType::Unknown;
            uint32_t duration = 0;
        };

        // Constructing a SymbolContext happens once per frame-element occurrence, so the same
        // library item is asked for its name, type and linkage thousands of times per publish.
        // Those are three separate host calls (and host calls are the serialised bottleneck),
        // while the answers never change during a publish. Memoise them per item.
        std::mutex& MetadataMutex() {
            static std::mutex mutex;
            return mutex;
        }

        std::unordered_map<const void*, LibraryItemMetadata>& Metadata() {
            static std::unordered_map<const void*, LibraryItemMetadata> metadata;
            return metadata;
        }

        SymbolContext::SymbolType ParseSymbolType(const std::string& value) {
            if (value == "MovieClip")
                return SymbolContext::SymbolType::MovieClip;
            if (value == "Graphic")
                return SymbolContext::SymbolType::Graphic;
            return SymbolContext::SymbolType::Unknown;
        }

        /**
         * @brief Reads a string entry out of a host dictionary into a buffer with headroom.
         *
         * The `Get` helper in IFCMDictionary.h sizes a `std::string` from `GetInfo` and lets the
         * host write straight into it. The host writes one byte more than `GetInfo` reports for
         * some entries, and when the string is small enough to live inside the string object
         * that extra byte lands on the /RTC1 stack guard of the neighbouring local (observed as
         * "Stack around the variable 'library_gate' was corrupted"). Copy through a heap buffer
         * with slack instead, so a host-side overrun cannot reach the stack frame, and handle a
         * zero length without the `valueLen - 1` underflow of the original helper.
         */
        std::string ReadDictionaryString(FCM::IFCMDictionary* properties, FCM::CStringRep8 key) {
            FCM::FCMDictRecTypeID type = FCM::FCMDictRecTypeID::Invalid;
            FCM::U_Int32 length = 0;
            if (FCM_FAILURE_CODE(properties->GetInfo(key, type, length)))
                return {};
            if (type != FCM::FCMDictRecTypeID::StringRep8 || length == 0)
                return {};

            std::vector<char> buffer((size_t) length + 16, '\0');
            FCM::U_Int32 written = length;
            if (FCM_FAILURE_CODE(properties->Get(key, type, (FCM::PVoid) buffer.data(), written)))
                return {};

            // The reported length includes the null terminator.
            size_t size = written > 0 ? (size_t) written - 1 : 0;
            if (size > buffer.size())
                size = buffer.size();
            return std::string(buffer.data(), size);
        }

        LibraryItemMetadata QueryMetadata(const FCM::AutoPtr<DOM::ILibraryItem>& item) {
            FCM::PluginModule& context = FCM::PluginModule::Instance();

            LibraryItemMetadata metadata;
            context.RunOnHostThread([&] {
                // One gate for the whole query: the host is only entered once. Library names and
                // durations are host-derived and are kept on the publish-entry host-call context
                // so every worker observes the same snapshot during a run.
                FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);

                metadata.name = context.falloc->GetString16(item.m_Ptr, &DOM::ILibraryItem::GetName);

                FCM::AutoPtr<FCM::IFCMDictionary> properties;
                item->GetProperties(properties.m_Ptr);
                if (properties) {
                    metadata.type = ParseSymbolType(ReadDictionaryString(properties, kLibProp_SymbolType_DictKey));
                    metadata.linkage_name = ReadDictionaryString(properties, kLibProp_LinkageClass_DictKey);
                }

                FCM::AutoPtr<DOM::LibraryItem::ISymbolItem> symbolItem(item);
                if (symbolItem) {
                    FCM::AutoPtr<DOM::ITimeline> timeline;
                    symbolItem->GetTimeLine(timeline.m_Ptr);
                    if (timeline)
                        timeline->GetMaxFrameCount(metadata.duration);
                }
            });

            return metadata;
        }
    }

    SymbolContext::SymbolContext(const FCM::AutoPtr<DOM::ILibraryItem>& item) :
        library_item(item) {
        const void* key = item.m_Ptr;

        if (key) {
            bool hit = false;
            {
                std::lock_guard<std::mutex> lock(MetadataMutex());
                auto cached = Metadata().find(key);
                if (cached != Metadata().end()) {
                    name = cached->second.name;
                    linkage_name = cached->second.linkage_name;
                    type = cached->second.type;
                    duration = cached->second.duration;
                    hit = true;
                }
            }
            if (hit)
                return;
        }

        // Do not hold the metadata mutex across a host call: another thread may already hold a
        // host gate and be waiting here, which would invert the lock order and deadlock.
        const LibraryItemMetadata metadata = QueryMetadata(item);
        name = metadata.name;
        linkage_name = metadata.linkage_name;
        type = metadata.type;
        duration = metadata.duration;

        if (key) {
            LibraryItemMetadata entry = metadata;
            entry.keepAlive = item;
            std::lock_guard<std::mutex> lock(MetadataMutex());
            Metadata().emplace(key, std::move(entry));
        }
    }

    SymbolContext::SymbolContext(const std::u16string& name, SymbolType type) :
        name(name),
        type(type) {
    }

    void SymbolContext::ClearCache() {
        // Releasing the retained host wrappers calls into Animate, so do it after dropping the
        // cache mutex. This runs once per document while that document is still open.
        std::unordered_map<const void*, LibraryItemMetadata> released;
        {
            std::lock_guard<std::mutex> lock(MetadataMutex());
            released.swap(Metadata());
        }
    }

    std::u16string SymbolContext::GetName(FCM::AutoPtr<DOM::ILibraryItem> symbol) {
        FCM::PluginModule& context = FCM::PluginModule::Instance();
        FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);

        return context.falloc->GetString16(symbol.m_Ptr, &DOM::ILibraryItem::GetName);
    }

    SymbolContext::SymbolType SymbolContext::GetType(FCM::AutoPtr<DOM::ILibraryItem> symbol) {
        FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);

        FCM::AutoPtr<FCM::IFCMDictionary> properties;
        symbol->GetProperties(properties.m_Ptr);
        if (!properties)
            return SymbolType::Unknown;

        std::string symbolTypeName = "";
        properties->Get(kLibProp_SymbolType_DictKey, symbolTypeName);

        return ParseSymbolType(symbolTypeName);
    }

    bool SymbolContext::operator==(const SymbolContext& other) const {
        // Authored identity only: the host may resolve a duplicate-name copy to a different
        // wrapper pointer, but that must not create a distinct symbol claim.
        return name == other.name && linkage_name == other.linkage_name && type == other.type &&
               looping.GetMode() == other.looping.GetMode() &&
               looping.GetStartFrame() == other.looping.GetStartFrame() &&
               looping.GetEndFrame() == other.looping.GetEndFrame() &&
               looping.GetFrameCount() == other.looping.GetFrameCount() && isMaskContent == other.isMaskContent;
    }

    std::string SymbolContext::GetLinkage(FCM::AutoPtr<DOM::ILibraryItem> symbol) {
        FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);

        FCM::AutoPtr<FCM::IFCMDictionary> dict;
        FCM::Result status = symbol->GetProperties(dict.m_Ptr);

        std::string result;
        if (!FCM_FAILURE_CODE(status) && dict != nullptr) {
            dict->Get(kLibProp_LinkageClass_DictKey, result);
        }

        return result;
    }
}

#include "BitmapElement.h"

#include <format>
#include <functional>
#include <thread>

namespace Animate::Publisher {
    BitmapElement::BitmapElement(SymbolContext& symbol, FCM::AutoPtr<DOM::LibraryItem::IMediaItem> media_item,
                                 const DOM::Utils::MATRIX2D& matrix) :
        StaticElement(symbol),
        m_media_item(media_item) {
        FCM::PluginModule& context = FCM::PluginModule::Instance();

        m_matrix = matrix;
        FCM::AutoPtr<DOM::ILibraryItem> library_item = media_item;

        {
            FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);
            m_name = context.falloc->GetString16(library_item.m_Ptr, &DOM::ILibraryItem::GetName);
        }
    }

    void BitmapElement::ExportImage(std::filesystem::path path) const {
        FCM::PluginModule& context = FCM::PluginModule::Instance();

        // IBitmapExportService is thread-affine: the same cached service pointer fails with
        // FCM_DOM_ERR_INTERNAL when touched from a preparation worker. Marshal just this call
        // back to the publishing thread; all other extraction work remains parallel.
        context.RunOnPublishThread([this, path, &context] {
            FCM::PluginModule::HostGate library_gate(FCM::PluginModule::HostScope::Library);

            auto service = context.GetService<DOM::Service::Image::IBitmapExportService>(DOM::FLA_BITMAP_SERVICE);

            // The shared temp name may survive an earlier failed publish. Animate's exporter
            // can return FCM_DOM_ERR_INTERNAL when the target file already exists.
            std::error_code ignored;
            std::filesystem::remove(path, ignored);

            FCM::Result res = service->ExportToFile(m_media_item, (FCM::CStringRep16) path.u16string().c_str(), 100);

            if (FCM_FAILURE_CODE(res)) {
                throw FCM::FCMPluginException(FCM::FCMPluginException::Reason::BITMAP_EXPORT_FAILED,
                                              std::format("Failed to export bitmap '{}' to '{}' (FCM result 0x{:x}, "
                                                          "thread 0x{:x}, publish thread 0x{:x})",
                                                          FCM::Locale::ToUtf8(m_name),
                                                          path.string(),
                                                          static_cast<unsigned long long>(res),
                                                          std::hash<std::thread::id>{}(std::this_thread::get_id()),
                                                          context.PublishThreadHash()));
            }
        });
    }

    const std::u16string& BitmapElement::Name() const {
        return m_name;
    }
}
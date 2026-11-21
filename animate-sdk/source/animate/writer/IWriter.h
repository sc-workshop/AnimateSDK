#pragma once

#include "IGraphicWriter.h"
#include "IMovieclipWriter.h"
#include "ITextFieldWriter.h"
#include "animate/publisher/ResourceReference.h"
#include "animate/publisher/SymbolCache.h"
#include "core/memory/ref.h"

namespace Animate::Publisher {
    class SymbolContext;

    class SharedWriter {
    public:
        virtual ~SharedWriter() = default;

    public:
        virtual void SetExportedSymbols(const std::vector<SymbolContext>& /*symbols*/) {};

        /// @brief Optional persistent symbol-payload cache supplied by the publisher.
        virtual ISymbolCacheProvider* SymbolCache() const { return nullptr; }

    public:
        virtual wk::Ref<SharedMovieclipWriter> AddMovieclip(SymbolContext& symbol) = 0;
        virtual wk::Ref<SharedShapeWriter> AddShape(SymbolContext& symbol) = 0;
        virtual wk::Ref<SharedTextFieldWriter> AddTextField(SymbolContext& symbol) = 0;

        virtual void AddModifier(ResourceReference ref, MaskedLayerState type) = 0;

        virtual void Finalize() = 0;
    };
}
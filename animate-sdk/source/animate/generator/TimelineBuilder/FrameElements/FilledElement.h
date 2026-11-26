#pragma once

#include "AnimateDOM.h"
#include "AnimateService.h"
#include "FilledElement/Region.h"
#include "StaticElement.h"

#include <optional>
#include <vector>

// ----------------------------------------------
// --------------- Mini Docs --------------------
// - Filled Element hierarchy: ------------------
// ---- Fill[]/Stoke[]: -------------------------	// FilledElementRegion
// -------- Type: (Solid, Bitmap, Gradient) -----
// -------- Contour/Holes[]: --------------------	// FilledElementPath
// ------------ Point Holder: (Count, GetSegment )  // FilledElementPathSegment
// ---------------- Point Iterator --------------	// FilledElementPathLineSegment, FilledElementPathCubicSegment,
// FilledElementPathQuadSegment
// ----------------------------------------------

namespace Animate::Publisher {
    class SymbolContext;

    class FilledElement : public StaticElement {
    public:
        using Contour = std::vector<FilledElementRegion>;

    public:
        FilledElement(SymbolContext& symbol, const FCM::AutoPtr<DOM::FrameElement::IShape>& shape,
                      const std::optional<DOM::Utils::MATRIX2D> matrix = std::nullopt);

    public:
        bool operator==(const FilledElement& other) const;

        bool operator!=(const FilledElement& other) const { return !operator==(other); }

    public:
        DOM::Utils::RECT Bound() const;
        void Transform(const DOM::Utils::MATRIX2D& matrix);

        // Builds fill regions through the public region generator service. Hidden raw-shape
        // adapters use this so host-owned geometry is never decoded with guessed offsets.
        static Contour BuildFilledRegions(SymbolContext& symbol, DOM::FrameElement::PIShape shape);

        // Kept for hidden raw-shape adapters. Region generation copies host-backed
        // data; the source interface is retained only as a separate lifetime handle.
        const FCM::AutoPtr<DOM::FrameElement::IShape>& GetShape() const { return m_shape; }

    public:
        Contour fill;
        Contour stroke;

        virtual bool IsFilledArea() const { return true; }

    private:
        static void AddRegions(SymbolContext& symbol, FCM::FCMListPtr regions,
                               std::vector<FilledElementRegion>& elements);

        FCM::AutoPtr<DOM::FrameElement::IShape> m_shape;
    };
}

#pragma once

#include "AnimateDOM.h"
#include "AnimateService.h"
#include "CubicSegment.h"
#include "LineSegment.h"
#include "Point.h"
#include "QuadSegment.h"
#include "Segment.h"
#include "core/memory/ref.h"

#include <vector>

namespace Animate::Publisher {

    class FilledElementPath {
    public:
        FilledElementPath();
        FilledElementPath(FCM::AutoPtr<DOM::Service::Shape::IPath> path);

        // Used by hidden raw-shape adapters that reconstruct source segments directly.
        void AddSegment(const DOM::Utils::SEGMENT& segment);

    public:
        bool operator==(const FilledElementPath& other) const;

        bool operator!=(const FilledElementPath& other) const { return !operator==(other); }

    public:
        const FilledElementPathSegment& GetSegment(size_t index) const;
        FilledElementPathSegment& GetSegment(size_t index);
        void Rasterize(std::vector<Point2D>& points) const;
        size_t Count() const;
        void Transform(const DOM::Utils::MATRIX2D&);

    private:
        std::vector<wk::Ref<FilledElementPathSegment>> m_segments;

        template <typename T, class... Args>
        T& CreateSegment(Args... args) {
            wk::Ref<T> object = wk::CreateRef<T>(args...);
            m_segments.push_back(object);
            return *object;
        }
    };

}
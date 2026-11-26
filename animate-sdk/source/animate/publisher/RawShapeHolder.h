#pragma once

#include "animate/core/common/FCMPluginInterface.h"

struct RawShape {};
struct Shape {};
struct ShapeContour {};
struct ShapeEdgeHalf {};
struct ShapeFill {};
struct FixedPoint {};
struct ShapeLine {};
struct CPicShape {};
struct CPicObj {};

namespace Animate {
    namespace DOM {
        constexpr const FCM::FCMIID IID_IRawShapeHolder = {0x13b32c57,
                                                           0xb6f2,
                                                           0x4f32,
                                                           {0x9d, 0xd8, 0x32, 0xcd, 0xfc, 0xa0, 0x57, 0xdb}};
    }

    namespace DOM {
        class IRawShapeHolder : public FCM::VirtualClass<IID_IRawShapeHolder> {
        public:
            virtual FCM::Result _FCMCALL SetRawShapeWrapper(RawShape* wrapper) = 0;
            virtual FCM::Result _FCMCALL GetRawShapeWrapper(RawShape** wrapper) = 0;
        };
    }

    using PIRawShapeHolder = IRawShapeHolder*;
}

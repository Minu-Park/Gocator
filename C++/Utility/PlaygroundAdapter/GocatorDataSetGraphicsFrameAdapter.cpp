#include "GocatorDataSetGraphicsFrameAdapter.h"

#include <GoPxLSdk/GoDataSet.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpImage.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpMsgDef.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpPixelFormat.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpProfileBase.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpProfilePointCloud.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpProfileUniform.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpStamp.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpSurfaceBase.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpSurfacePointCloud.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpSurfaceUniform.h>
#include <kApi/Data/kArray1.h>
#include <kApi/Data/kArray2.h>
#include <kApi/kApiDef.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{
constexpr double kNullSample = static_cast<double>((std::numeric_limits<std::int16_t>::min)());

using ImageReason = GocatorImageRejection::Reason;

/** Routes anomaly evidence to the fixed-capacity per-frame record. */
struct AnomalySink
{
    GocatorFrameAnomalies* list = nullptr;
    std::uint32_t partCount = 0;

    void range(GocatorRangeRejection evidence) const noexcept
    {
        evidence.partCount = partCount;
        if (list) list->add(evidence);
    }

    void image(const GocatorImageRejection& evidence) const noexcept
    {
        if (evidence.reason != ImageReason::None && list) list->add(evidence);
    }
};

struct StampInfo
{
    std::uint64_t frameIndex = 0;
    std::uint64_t timestampTicks = 0;
    std::int64_t encoder = 0;
    bool valid = false;
};

[[nodiscard]] std::optional<int> positiveInt(const k32u value) noexcept
{
    if (value == 0U || value > static_cast<k32u>(std::numeric_limits<int>::max()))
    {
        return std::nullopt;
    }

    return static_cast<int>(value);
}

[[nodiscard]] std::string frameId(const GoPxLSdk::GoGdpMsg& msg, const StampInfo& stamp)
{
    if (stamp.valid)
    {
        return std::to_string(stamp.frameIndex);
    }

    return std::to_string(msg.DataSetId());
}

[[nodiscard]] std::uint8_t intensityBitsFromItemSize(const kSize itemSize) noexcept
{
    if (itemSize == sizeof(k8u))
    {
        return 8U;
    }
    if (itemSize == sizeof(k16u))
    {
        return 16U;
    }

    return 0U;
}

/**
 * Borrowed, bounds-checked view of one SDK array. `bytes` never exceeds what the SDK buffer holds,
 * so a reader that stays within `bytes` can never read past the buffer end.
 */
struct SourceBytes
{
    const std::uint8_t* data = nullptr;
    std::size_t bytes = 0;
    std::size_t rowBytes = 0;
    std::size_t rows = 0;
    std::size_t columns = 0;
    std::size_t itemSize = 0;
    std::size_t dataSize = 0;
    ImageReason failure = ImageReason::MissingBytes;

    [[nodiscard]] bool valid() const noexcept { return data != nullptr && bytes != 0U; }

    /** Whole rows that are fully backed by readable bytes. */
    [[nodiscard]] std::size_t backedRows() const noexcept
    {
        return rowBytes == 0U ? 0U : (std::min)(rows, bytes / rowBytes);
    }
};

[[nodiscard]] SourceBytes describeSource(const void* data, const std::size_t rows,
                                         const std::size_t columns, const std::size_t itemSize,
                                         const std::size_t dataSize) noexcept
{
    SourceBytes source;
    source.itemSize = itemSize;
    source.rows = rows;
    source.columns = columns;
    source.dataSize = dataSize;
    if (data == nullptr || itemSize == 0U || rows == 0U || columns == 0U || dataSize == 0U)
    {
        return source;
    }
    if (columns > (std::numeric_limits<std::size_t>::max)() / itemSize)
    {
        source.failure = ImageReason::ExtentOverflow;
        return source;
    }
    const std::size_t rowBytes = columns * itemSize;
    if (rows > (std::numeric_limits<std::size_t>::max)() / rowBytes)
    {
        source.failure = ImageReason::ExtentOverflow;
        return source;
    }
    source.rowBytes = rowBytes;
    source.bytes = (std::min)(dataSize, rowBytes * rows);
    source.data = static_cast<const std::uint8_t*>(data);
    return source;
}

[[nodiscard]] SourceBytes sourceOf2D(const kArray2 array) noexcept
{
    if (array == kNULL) return {};
    return describeSource(kArray2_Data(array), kArray2_Length(array, 0), kArray2_Length(array, 1),
        kArray2_ItemSize(array), kArray2_DataSize(array));
}

[[nodiscard]] SourceBytes sourceOf1D(const kArray1 array) noexcept
{
    if (array == kNULL) return {};
    return describeSource(kArray1_Data(array), 1U, kArray1_Length(array),
        kArray1_ItemSize(array), kArray1_DataSize(array));
}

/** Describes the actual SDK array view, not the original transport packet layout. */
[[nodiscard]] GraphicsSamplePartLayout originalArrayPart(
    const SourceBytes& bytes, const bool profile, const GraphicsSampleByteOrder order)
{
    GraphicsSamplePartLayout part;
    part.byteOrder = order;
    part.bitOrder = GraphicsSampleBitOrder::NotApplicable;
    part.kind = profile ? GraphicsSampleStorageKind::Array : GraphicsSampleStorageKind::Raster;
    if (profile)
        part.extent = GraphicsSampleExtent{bytes.columns, std::nullopt};
    else {
        // Only declare affine rows when their last row is backed by the SDK view.
        if (bytes.backedRows()) {
            part.extent = GraphicsSampleExtent{bytes.columns, bytes.backedRows()};
            part.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded,
                static_cast<std::uint64_t>(bytes.rowBytes) * 8U};
        }
    }
    return part;
}

[[nodiscard]] GraphicsSampleByteOrder nativeArrayOrder() noexcept
{
    const std::uint16_t one = 1U;
    return *reinterpret_cast<const std::uint8_t*>(&one) == 1U
        ? GraphicsSampleByteOrder::LittleEndian : GraphicsSampleByteOrder::BigEndian;
}

[[nodiscard]] StampInfo readStamp(const GoPxLSdk::GoDataSet& dataSet)
{
    for (std::size_t index = 0; index < dataSet.Count(); ++index)
    {
        const GoPxLSdk::GoGdpMsg& msg = dataSet.GdpMsgAt(index);
        if (msg.Type() == GoPxLSdk::MessageType::STAMP)
        {
            const auto& stamp = static_cast<const GoPxLSdk::GoGdpStamp&>(msg);
            return {static_cast<std::uint64_t>(stamp.FrameIndex()),
                static_cast<std::uint64_t>(stamp.Timestamp()),
                static_cast<std::int64_t>(stamp.Encoder()), true};
        }
    }

    return {};
}

/** Exposure time of a message in nanoseconds; zero for a message that reports none. */
[[nodiscard]] double exposureNanoseconds(const GoPxLSdk::GoGdpMsg& message)
{
    switch (message.Type())
    {
    case GoPxLSdk::MessageType::IMAGE:
        return static_cast<const GoPxLSdk::GoGdpImage&>(message).Exposure();
    case GoPxLSdk::MessageType::UNIFORM_SURFACE:
    case GoPxLSdk::MessageType::SURFACE_POINT_CLOUD:
        return static_cast<const GoPxLSdk::GoGdpSurfaceBase&>(message).Exposure();
    case GoPxLSdk::MessageType::UNIFORM_PROFILE:
    case GoPxLSdk::MessageType::PROFILE_POINT_CLOUD:
        return static_cast<const GoPxLSdk::GoGdpProfileBase&>(message).Exposure();
    default:
        return 0.0;
    }
}

void applyCapture(GraphicsCaptureInfo& capture, const GoPxLSdk::GoGdpMsg& message,
                  const StampInfo& stamp, const gocator::SensorIdentity& sensor)
{
    if (stamp.valid)
    {
        // The SDK headers state no unit for the stamp timestamp, so the tick rate stays unknown.
        capture.time = {stamp.timestampTicks, 0U, GraphicsClock::Device};
        capture.attributes.setInteger(GraphicsAttributeName::EncoderValue, stamp.encoder);
    }
    capture.camera.vendor = "LMI Technologies";
    capture.camera.model = sensor.model;
    capture.camera.serialNumber = sensor.serialNumber;
    const double exposure = exposureNanoseconds(message);
    if (std::isfinite(exposure) && exposure > 0.0)
        capture.attributes.setReal(GraphicsAttributeName::ExposureTime, exposure / 1000.0, "us");
}

/** Keep the GoPxL accessor values, not an inferred pixel-to-mm mapping. The C++ SDK
 * does not expose presence bits or a measurement-unit flag for image resolution/offset.
 * Its default invalid k64F_NULL values and an all-zero scale/offset are not calibration. Flips and column-based storage are
 * also recorded as reported accessor states, not applied as a second transformation.
 */
void applyImageSpatialFacts(GraphicsCaptureInfo& capture, const GoPxLSdk::GoGdpImage& image)
{
    auto& attributes = capture.attributes;
    attributes.setBoolean("gocator.imageFlippedX", image.FlippedX());
    attributes.setBoolean("gocator.imageFlippedY", image.FlippedY());
    attributes.setBoolean("gocator.imageColumnBased", image.ColumnBased());
    attributes.setInteger("gocator.imageSpaceType", image.SpaceType());
    const auto resolution = image.Resolution();
    const auto offset = image.Offset();
    const auto valid = [](const double value) { return std::isfinite(value) && !k64f_IsNull(value); };
    const auto real = [&](const char* name, const double value) {
        if (valid(value)) attributes.setReal(name, value);
    };
    const auto nonzero = [&](const double value) { return valid(value) && value != 0.0; };
    if (nonzero(resolution.x) || nonzero(resolution.y) || nonzero(offset.x) || nonzero(offset.y)) {
        real("gocator.imageResolutionX", resolution.x);
        real("gocator.imageResolutionY", resolution.y);
        real("gocator.imageOffsetX", offset.x);
        real("gocator.imageOffsetY", offset.y);
    }
    // SpaceType=image has no defined transform-application semantics in GoGdpMsg.h.
    // Retain the exact matrix when present, without applying it or assigning units.
    attributes.setBoolean("gocator.imageHasTransform", image.HasTransform());
    if (image.HasTransform()) {
        const auto& t = image.Transform();
        real("gocator.imageTransformXX", t.XX());
        real("gocator.imageTransformXY", t.XY());
        real("gocator.imageTransformXZ", t.XZ());
        real("gocator.imageTransformXT", t.XT());
        real("gocator.imageTransformYX", t.YX());
        real("gocator.imageTransformYY", t.YY());
        real("gocator.imageTransformYZ", t.YZ());
        real("gocator.imageTransformYT", t.YT());
        real("gocator.imageTransformZX", t.ZX());
        real("gocator.imageTransformZY", t.ZY());
        real("gocator.imageTransformZZ", t.ZZ());
        real("gocator.imageTransformZT", t.ZT());
    }
}

/** Bytes that the arrays of a message must have for the size it declares, and how many of them arrived. */
struct Delivery
{
    std::uint64_t received = 0;
    std::uint64_t expected = 0;

    /** Adds an array that was delivered. Without a declared @p height, or if the size is too large, its own size counts. */
    void add(const SourceBytes& source, const std::size_t minimumRowBytes, const std::optional<int> height) noexcept
    {
        if (!source.valid()) return;
        constexpr auto limit = static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) / 4U;
        std::uint64_t rowBytes = (std::max)(source.rowBytes, minimumRowBytes);
        std::uint64_t rows = height ? static_cast<std::uint64_t>(*height) : source.rows;
        if (rowBytes > limit / rows) {
            rowBytes = source.rowBytes;
            rows = source.rows;
        }
        expected += rowBytes * rows;
        received += (std::min)(static_cast<std::uint64_t>(source.bytes), source.rowBytes * rows);
    }

    /** Sets the attributes that the Plugin SDK defines for an incomplete frame, unless everything arrived. */
    void mark(GraphicsCaptureInfo& capture) const
    {
        if (received >= expected) return;
        capture.attributes.setBoolean("incomplete", true);
        capture.attributes.setInteger("receivedBytes", static_cast<std::int64_t>(received), "B");
        capture.attributes.setInteger("expectedBytes", static_cast<std::int64_t>(expected), "B");
    }
};

/** The bundled GoGdpPixelFormat.h declares these numeric PFNC/GEV formats.
 * Keep unlisted IDs and legacy kPixelFormat IDs in the vendor namespace. */
[[nodiscard]] std::optional<GraphicsFormatIdentity> reportedImageFormat(
    const GoPxLSdk::GoGdpPixelFormat::FormatType format)
{
    using Gdp = GoPxLSdk::GoGdpPixelFormat;
    const auto code = static_cast<std::uint32_t>(format);
    switch (format) {
    case Gdp::Null_Format: return std::nullopt;
    case Gdp::Mono8:
    case Gdp::Mono10:
    case Gdp::Mono10p:
    case Gdp::Mono12:
    case Gdp::Mono12p:
    case Gdp::Mono14:
    case Gdp::Mono16:
    case Gdp::BayerGR8:
    case Gdp::BayerRG8:
    case Gdp::BayerGB8:
    case Gdp::BayerBG8:
    case Gdp::BayerGR10:
    case Gdp::BayerRG10:
    case Gdp::BayerGB10:
    case Gdp::BayerBG10:
    case Gdp::BayerGR12:
    case Gdp::BayerRG12:
    case Gdp::BayerGB12:
    case Gdp::BayerBG12:
    case Gdp::BayerGR10p:
    case Gdp::BayerRG10p:
    case Gdp::BayerGB10p:
    case Gdp::BayerBG10p:
    case Gdp::BayerGR12p:
    case Gdp::BayerRG12p:
    case Gdp::BayerGB12p:
    case Gdp::BayerBG12p:
    case Gdp::BayerGR16:
    case Gdp::BayerRG16:
    case Gdp::BayerGB16:
    case Gdp::BayerBG16:
    case Gdp::Rgb8:
    case Gdp::Bgr8:
    case Gdp::Rgb10:
    case Gdp::Bgr10:
    case Gdp::Rgb12:
    case Gdp::Bgr12:
    case Gdp::Rgb14:
    case Gdp::Bgr14:
    case Gdp::Rgb16:
    case Gdp::Bgr16:
    case Gdp::Rgba8:
    case Gdp::Bgra8:
    case Gdp::Rgba10:
    case Gdp::Bgra10:
    case Gdp::Rgba12:
    case Gdp::Bgra12:
    case Gdp::Rgba14:
    case Gdp::Bgra14:
    case Gdp::Rgba16:
    case Gdp::Bgra16:
    case Gdp::Yuv411:
    case Gdp::Yuv422:
    case Gdp::Yuv444:
    case Gdp::Yuv422_8:
    case Gdp::YCbCr8_CbYCr:
    case Gdp::YCbCr422_8:
    case Gdp::YCbCr411_8_CbYYCrYY:
    case Gdp::YCbCr601_8_CbYCr:
    case Gdp::YCbCr601_422_8:
    case Gdp::YCbCr601_411_8_CbYYCrYY:
    case Gdp::YCbCr709_8_CbYCr:
    case Gdp::YCbCr709_422_8:
    case Gdp::YCbCr709_411_8_CbYYCrYY:
    case Gdp::YCbCr422_8_CbYCrY:
    case Gdp::YCbCr601_422_8_CbYCrY:
    case Gdp::YCbCr709_422_8_CbYCrY:
    case Gdp::YCbCr411_8:
    case Gdp::YCbCr8:
        return GraphicsFormatIdentity{GraphicsFormatAuthority::Pfnc, code, std::nullopt, {}};
    case Gdp::Mono12Packed:
    case Gdp::BayerGR12Packed:
    case Gdp::BayerRG12Packed:
    case Gdp::BayerGB12Packed:
    case Gdp::BayerBG12Packed:
        return GraphicsFormatIdentity{GraphicsFormatAuthority::GigEVision, code, std::nullopt, {}};
    default:
        return GraphicsFormatIdentity{GraphicsFormatAuthority::Vendor, code, std::nullopt,
            "LMI.GoPxL.GDP.PixelFormat"};
    }
}

/** Legacy vendor layout equivalence is explicit, not a fabricated reported ID. */
[[nodiscard]] std::optional<GraphicsFormatIdentity> legacyStandardImageLayout(
    const GoPxLSdk::GoGdpPixelFormat::FormatType format, const kCfa filter)
{
    using Gdp = GoPxLSdk::GoGdpPixelFormat;
    Gdp::FormatType standard;
    switch (format) {
    case Gdp::Greyscale_8BPP: standard = Gdp::Mono8; break;
    case Gdp::Greyscale_16BPP: standard = Gdp::Mono16; break;
    case Gdp::BGR_8BPC: standard = Gdp::Bgr8; break;
    case Gdp::CFA_8BPP:
        // GoGdpImage::ColorFilter() documents these exact four phases.
        switch (filter) {
        case 1: standard = Gdp::BayerBG8; break;
        case 2: standard = Gdp::BayerGB8; break;
        case 3: standard = Gdp::BayerRG8; break;
        case 4: standard = Gdp::BayerGR8; break;
        default: return std::nullopt;
        }
        break;
    default: return std::nullopt;
    }
    return GraphicsFormatIdentity{GraphicsFormatAuthority::Pfnc,
        static_cast<std::uint32_t>(standard), std::nullopt, {}};
}

/** Byte order belongs to the SDK representation, not the presentation mapping.
 * GoGdpPixelFormat declares unpacked 16-bit words; a k16u SDK array exposes
 * native typed words. An opaque byte array on a word format does not establish
 * byte order (LSB alignment alone is not endian evidence).
 */
[[nodiscard]] GraphicsSampleByteOrder gdpImageByteOrder(const GoPxLSdk::GoGdpImage& image)
{
    using Gdp = GoPxLSdk::GoGdpPixelFormat;
    using Order = GraphicsSampleByteOrder;
    switch (image.PixelFormat()) {
    case Gdp::Greyscale_16BPP:
    case Gdp::Mono10: case Gdp::Mono12: case Gdp::Mono14: case Gdp::Mono16:
    case Gdp::BayerGR10: case Gdp::BayerRG10: case Gdp::BayerGB10: case Gdp::BayerBG10:
    case Gdp::BayerGR12: case Gdp::BayerRG12: case Gdp::BayerGB12: case Gdp::BayerBG12:
    case Gdp::BayerGR16: case Gdp::BayerRG16: case Gdp::BayerGB16: case Gdp::BayerBG16:
    case Gdp::Rgb10: case Gdp::Bgr10: case Gdp::Rgb12: case Gdp::Bgr12:
    case Gdp::Rgb14: case Gdp::Bgr14: case Gdp::Rgb16: case Gdp::Bgr16:
    case Gdp::Rgba10: case Gdp::Bgra10: case Gdp::Rgba12: case Gdp::Bgra12:
    case Gdp::Rgba14: case Gdp::Bgra14: case Gdp::Rgba16: case Gdp::Bgra16:
        return image.Pixels() != kNULL && kArray2_ItemType(image.Pixels()) == kTypeOf(k16u)
            ? nativeArrayOrder() : Order::Unspecified;
    case Gdp::Greyscale_8BPP: case Gdp::CFA_8BPP: case Gdp::BGRX_8BPC: case Gdp::BGR_8BPC:
    case Gdp::Mono8:
    case Gdp::BayerGR8: case Gdp::BayerRG8: case Gdp::BayerGB8: case Gdp::BayerBG8:
    case Gdp::Rgb8: case Gdp::Bgr8: case Gdp::Rgba8: case Gdp::Bgra8:
    case Gdp::Yuv411: case Gdp::Yuv422: case Gdp::Yuv444: case Gdp::Yuv422_8:
    case Gdp::YCbCr8_CbYCr: case Gdp::YCbCr422_8: case Gdp::YCbCr411_8_CbYYCrYY:
    case Gdp::YCbCr601_8_CbYCr: case Gdp::YCbCr601_422_8: case Gdp::YCbCr601_411_8_CbYYCrYY:
    case Gdp::YCbCr709_8_CbYCr: case Gdp::YCbCr709_422_8: case Gdp::YCbCr709_411_8_CbYYCrYY:
    case Gdp::YCbCr422_8_CbYCrY: case Gdp::YCbCr601_422_8_CbYCrY: case Gdp::YCbCr709_422_8_CbYCrY:
    case Gdp::YCbCr411_8: case Gdp::YCbCr8:
        return Order::NotApplicable;
    default:
        return Order::Unspecified;
    }
}

/** Most fitted parts of one kind (image-like or range) published from one dataset. */
constexpr std::size_t kMaxParts = 8;

/** Original image part and the image resource that refers to it when its channels can be read. */
struct ImagePlan
{
    std::uint32_t reportedWidth = 0;
    std::uint32_t reportedHeight = 0;
    std::uint64_t reportedFormat = 0;
    std::uint64_t frameSequence = 0;
    std::size_t reportedStride = 0;
    std::size_t effectiveStride = 0;
    std::size_t minimumRowBytes = 0;
    std::size_t readableBytes = 0;
    std::size_t requiredBytes = 0;
    std::size_t arrayItemBytes = 0;
    bool rawOnly = true;
    Delivery delivery;
    GraphicsSampleComponentLayout layout;
    GraphicsSamplePartSource partSource;
};

[[nodiscard]] GocatorImageRejection evidenceFromLayout(
    const ImagePlan& plan, const ImageReason reason) noexcept
{
    GocatorImageRejection evidence;
    evidence.reason = reason;
    evidence.width = plan.reportedWidth;
    evidence.height = plan.reportedHeight;
    evidence.frameSequence = plan.frameSequence;
    evidence.pixelFormat = plan.reportedFormat;
    evidence.reportedStride = plan.reportedStride;
    evidence.effectiveStride = plan.effectiveStride;
    evidence.minimumRowBytes = plan.minimumRowBytes;
    evidence.readableBytes = plan.readableBytes;
    evidence.requiredBytes = plan.requiredBytes;
    return evidence;
}

[[nodiscard]] GocatorImageRejection evidenceFromImage(
    const GoPxLSdk::GoGdpImage& image, const StampInfo& stamp,
    const ImageReason reason, const SourceBytes& source) noexcept
{
    GocatorImageRejection evidence;
    evidence.reason = reason;
    evidence.width = image.Width();
    evidence.height = image.Height();
    evidence.frameSequence = stamp.valid ? stamp.frameIndex : image.DataSetId();
    evidence.pixelFormat = static_cast<std::uint64_t>(image.PixelFormat());
    evidence.readableBytes = source.dataSize;
    evidence.reportedStride = source.rowBytes;
    evidence.effectiveStride = source.rowBytes;
    return evidence;
}

/** The reported identity, physical part and native bytes of one GDP image. */
[[nodiscard]] GraphicsSampleComponentLayout baseImageLayout(
    const GoPxLSdk::GoGdpImage& image, const SourceBytes& source)
{
    GraphicsSampleComponentLayout layout;
    layout.format = reportedImageFormat(image.PixelFormat());
    layout.standardLayoutFormat = legacyStandardImageLayout(image.PixelFormat(), image.ColorFilter());
    layout.source.containerId = image.DataSetId();
    layout.source.componentId = image.GdpId();
    layout.source.componentType = static_cast<std::uint64_t>(image.Type());
    auto physical = originalArrayPart(source, false, gdpImageByteOrder(image));
    physical.source.reportedWidth = image.Width();
    physical.source.reportedHeight = image.Height();
    // Keep reported packed order unspecified unless the SDK contract establishes it.
    physical.bitOrder = GraphicsSampleBitOrder::Unspecified;
    layout.parts.push_back(physical);
    return layout;
}

/**
 * Describes one GDP image and fits its image resource. The delivered bytes stay as
 * they are; a format that cannot be read keeps its original component without an image.
 */
[[nodiscard]] std::optional<ImagePlan> fitImage(
    const GoPxLSdk::GoGdpImage& image, const StampInfo& stamp, const AnomalySink& sink)
{
    const SourceBytes source = sourceOf2D(image.Pixels());
    const std::uint64_t sequence = stamp.valid ? stamp.frameIndex : image.DataSetId();
    ImageReason reasons[8]{};
    std::size_t reasonCount = 0;
    const auto note = [&](const ImageReason reason) {
        if (reasonCount < 8U) reasons[reasonCount++] = reason;
    };
    const auto finish = [&](std::optional<ImagePlan> plan) -> std::optional<ImagePlan> {
        for (std::size_t index = 0; index < reasonCount; ++index) {
            sink.image(plan ? evidenceFromLayout(*plan, reasons[index])
                            : evidenceFromImage(image, stamp, reasons[index], source));
        }
        return plan;
    };

    const auto width = positiveInt(image.Width());
    const auto height = positiveInt(image.Height());
    GraphicsSampleComponentLayout sourceLayout;
    if (source.valid()) sourceLayout = baseImageLayout(image, source);

    const auto rawPlan = [&]() -> std::optional<ImagePlan> {
        const std::size_t intMax = static_cast<std::size_t>((std::numeric_limits<int>::max)());
        if (!source.valid() || source.rowBytes > intMax || source.rows > intMax) {
            note(ImageReason::ExtentOverflow);
            return finish(std::nullopt);
        }
        ImagePlan plan;
        plan.reportedWidth = image.Width();
        plan.reportedHeight = image.Height();
        plan.reportedFormat = static_cast<std::uint64_t>(image.PixelFormat());
        plan.frameSequence = sequence;
        plan.reportedStride = source.rowBytes;
        plan.effectiveStride = source.rowBytes;
        plan.minimumRowBytes = source.rowBytes;
        plan.readableBytes = source.dataSize;
        plan.requiredBytes = source.rowBytes * source.rows;
        plan.arrayItemBytes = source.itemSize;
        plan.rawOnly = true;
        plan.delivery.add(source, source.rowBytes, height);
        plan.layout = std::move(sourceLayout);
        plan.partSource = {source.data, source.bytes};
        return finish(std::move(plan));
    };

    if (!width || !height) note(ImageReason::InvalidDimensions);
    if (!source.valid()) {
        note(source.failure);
        return finish(std::nullopt);
    }
    if (!width || !height) return rawPlan();

    // An incomplete payload keeps its declared grid; samples beyond the readable bytes are invalid.
    auto& physical = sourceLayout.parts.front();
    physical.extent = GraphicsSampleExtent{static_cast<std::uint64_t>(*width),
        static_cast<std::uint64_t>(*height)};
    physical.kind = GraphicsSampleStorageKind::Raster;
    physical.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded,
        static_cast<std::uint64_t>(source.rowBytes) * 8U};
    sourceLayout.extent = physical.extent;

    const GraphicsChannelLayout channels = graphicsChannelLayout(sourceLayout);
    if (channels.channels.empty()) {
        note(ImageReason::UnsupportedFormat);
        return rawPlan();
    }

    const double pixelBytes = GoPxLSdk::GoGdpPixelFormat::PixelBytes(image.PixelFormat());
    const double declaredPixelBytes = std::ceil(pixelBytes);
    const bool pixelBytesUsable = std::isfinite(pixelBytes) && pixelBytes > 0.0
        && declaredPixelBytes <= static_cast<double>((std::numeric_limits<k32u>::max)());
    if (!pixelBytesUsable || image.PixelSize() != static_cast<k32u>(declaredPixelBytes))
        note(ImageReason::InvalidStride);

    std::size_t minimumRowBytes = 0;
    if (pixelBytesUsable) {
        const double sdkRowBytesExact = static_cast<double>(*width) * pixelBytes;
        if (!std::isfinite(sdkRowBytesExact)
            || sdkRowBytesExact > static_cast<double>((std::numeric_limits<std::size_t>::max)())) {
            note(ImageReason::ExtentOverflow);
            return rawPlan();
        }
        minimumRowBytes = static_cast<std::size_t>(std::ceil(sdkRowBytesExact));
    }
    if (minimumRowBytes == 0U) {
        note(ImageReason::ExtentOverflow);
        return rawPlan();
    }

    const bool shortStride = source.rowBytes < minimumRowBytes;
    if (shortStride) note(ImageReason::StrideBelowMinimum);
    const std::size_t stride = (std::max)(source.rowBytes, minimumRowBytes);
    if (*height > (std::numeric_limits<std::size_t>::max)() / stride) {
        note(ImageReason::ExtentOverflow);
        return rawPlan();
    }
    if (source.backedRows() < static_cast<std::size_t>(*height))
        note(ImageReason::TruncatedBytes);
    bool oddWidth = false;
    for (const auto& channel : channels.channels)
        if (channel.columnsPerSample > 1U
            && static_cast<std::uint64_t>(*width) % channel.columnsPerSample != 0U)
            oddWidth = true;
    if (oddWidth) {
        note(ImageReason::OddWidth);
        return rawPlan();
    }
    if (channels.problem != nullptr && !shortStride)
        note(ImageReason::UnsupportedFormat);

    ImagePlan plan;
    plan.reportedWidth = image.Width();
    plan.reportedHeight = image.Height();
    plan.reportedFormat = static_cast<std::uint64_t>(image.PixelFormat());
    plan.frameSequence = sequence;
    plan.reportedStride = source.rowBytes;
    plan.effectiveStride = stride;
    plan.minimumRowBytes = minimumRowBytes;
    plan.readableBytes = source.dataSize;
    plan.requiredBytes = stride * static_cast<std::size_t>(*height);
    plan.arrayItemBytes = source.itemSize;
    plan.rawOnly = channels.problem != nullptr;
    plan.delivery.add(source, stride, height);
    plan.layout = std::move(sourceLayout);
    plan.partSource = {source.data, source.bytes};
    return finish(std::move(plan));
}

/** Borrowed SDK views and calibration of one range message. */
using RangeReason = GocatorRangeRejection::Reason;
struct RangeInput
{
    enum class Codec { UniformSurface, SurfacePointCloud, UniformProfile, ProfilePointCloud };

    Codec codec = Codec::UniformSurface;
    std::optional<int> declaredWidth;
    std::optional<int> declaredHeight;
    SourceBytes samples;
    std::size_t expectedItemSize = 0;
    /** True when a sample grid larger than the declared size is itself an anomaly. */
    bool strictExtent = false;
    bool profile = false;
    SourceBytes intensity;
    kPoint3d64f resolution{};
    kPoint3d64f offset{};
};

/** Geometry and channel locations of a fitted range resource. */
struct RangeGeometry
{
    int width = 0;
    int height = 0;
    bool hasX = false;
    bool hasY = false;
    bool computedY = false;
    bool hasIntensity = false;
    std::uint32_t xChannel = 0;
    std::uint32_t yChannel = 0;
    std::uint32_t zChannel = 0;
    std::uint32_t intensityChannel = 0;
    std::uint8_t intensityBits = 0;
};

/** Visit the complete original XYZ/XZ tuples that lie in the fitted grid. A short
 * row cannot borrow bytes from the next row; an absent tail is never visited.
 * The callback may stop the scan. Values are native SDK words, not derived floats.
 */
template <typename Visit>
bool visitPointTuples(const RangeInput& input, const RangeGeometry& geometry, Visit&& visit)
{
    static_assert(sizeof(kPoint3d16s) == 3U * sizeof(std::int16_t));
    static_assert(sizeof(kPoint16s) == 2U * sizeof(std::int16_t));
    const auto& source = input.samples;
    const auto width = static_cast<std::size_t>(geometry.width);
    const auto height = static_cast<std::size_t>(geometry.height);
    for (std::size_t row = 0; row < (std::min)(height, source.rows); ++row) {
        const auto start = row * source.rowBytes;
        if (start >= source.bytes) break;
        const auto available = (std::min)(source.rowBytes, source.bytes - start);
        const auto columns = (std::min)(width, available / source.itemSize);
        for (std::size_t column = 0; column < columns; ++column) {
            std::int16_t codes[3]{};
            std::memcpy(codes, source.data + start + column * source.itemSize, source.itemSize);
            const bool placed = codes[geometry.xChannel] != kNullSample
                && (!geometry.hasY || codes[geometry.yChannel] != kNullSample);
            const bool heightPresent = codes[geometry.zChannel] != kNullSample;
            if (visit(row * width + column, placed, heightPresent)) return true;
        }
    }
    return false;
}

/** Original range arrays and an optional fitted range geometry. */
struct RangePartPlan
{
    std::optional<RangeGeometry> range;
    RangeInput original;
    /** The Range shares it with the original, whose arrays it refers to. */
    Delivery delivery;
};

[[nodiscard]] RangePartPlan planRange(
    const RangeInput& input, const AnomalySink& sink, const std::uint32_t partIndex)
{
    RangePartPlan plan;
    plan.original = input;
    for (const auto* const array : {&input.samples, &input.intensity})
        plan.delivery.add(*array, static_cast<std::size_t>(input.declaredWidth.value_or(0)) * array->itemSize,
                          input.declaredHeight);
    const auto note = [&](const RangeReason reason, const std::size_t width, const std::size_t height) {
        GocatorRangeRejection evidence;
        evidence.reason = reason;
        evidence.part = static_cast<std::uint32_t>(partIndex);
        evidence.width = static_cast<std::uint32_t>(width);
        evidence.height = static_cast<std::uint32_t>(height);
        sink.range(evidence);
    };
    const bool declaredOk = input.declaredWidth && input.declaredHeight;
    const std::size_t declaredWidth = static_cast<std::size_t>(input.declaredWidth.value_or(0));
    const std::size_t declaredHeight = static_cast<std::size_t>(input.declaredHeight.value_or(0));
    if (!declaredOk) note(RangeReason::InvalidDimensions, declaredWidth, declaredHeight);
    if (!input.samples.valid()) {
        note(RangeReason::MissingData, declaredWidth, declaredHeight);
        return plan;
    }
    if (input.samples.itemSize != input.expectedItemSize) {
        note(RangeReason::UnsupportedFormat, declaredWidth, declaredHeight);
        return plan;
    }

    const std::size_t columns = input.samples.columns;
    const std::size_t rows = input.samples.backedRows();
    const std::uint8_t intensityBits = input.intensity.valid()
        ? intensityBitsFromItemSize(input.intensity.itemSize) : 0U;
    const std::size_t intensityRows = input.intensity.backedRows();
    const std::size_t intensityColumns = input.intensity.columns;

    struct Fit
    {
        std::size_t width = 0;
        std::size_t height = 0;
    };
    RangeReason lastFailure = RangeReason::InvalidDimensions;
    const auto attempt = [&](const std::size_t width, const std::size_t height) -> std::optional<Fit> {
        const std::size_t intMax = static_cast<std::size_t>((std::numeric_limits<int>::max)());
        if (width == 0U || height == 0U || width > intMax || height > intMax) {
            lastFailure = RangeReason::InvalidDimensions;
            return std::nullopt;
        }
        if (height > intMax / width) { // A RangeFrame counts its samples in an int.
            lastFailure = RangeReason::SizeLimitExceeded;
            return std::nullopt;
        }
        return Fit{width, height};
    };

    const std::size_t arrayHeight = input.profile ? 1U : rows;
    std::optional<Fit> fit = attempt(declaredOk ? declaredWidth : columns,
                                     declaredOk ? declaredHeight : arrayHeight);
    if (!fit) {
        note(lastFailure, declaredWidth, declaredHeight);
        if (declaredOk && (declaredWidth != columns || declaredHeight != arrayHeight)) {
            fit = attempt(columns, arrayHeight);
            if (!fit) note(lastFailure, columns, arrayHeight);
        }
        if (!fit) {
            return plan;
        }
    }

    if (rows < fit->height || columns < fit->width)
        note(RangeReason::TruncatedData, fit->width, fit->height);
    else if (input.strictExtent && (rows != fit->height || columns != fit->width))
        note(RangeReason::InvalidLayout, fit->width, fit->height);
    if (input.intensity.valid()) {
        if (intensityBits == 0U) {
            note(RangeReason::UnsupportedFormat, fit->width, fit->height);
        } else if (intensityRows < fit->height || intensityColumns < fit->width) {
            note(RangeReason::TruncatedData, fit->width, fit->height);
        } else if (input.strictExtent
                   && (intensityRows != fit->height || intensityColumns != fit->width)) {
            note(RangeReason::InvalidLayout, fit->width, fit->height);
        }
    }

    // The samples of a missing column would be those of the next row. Columns that the array
    // does not have are therefore not part of the grid, and a narrower intensity is not used.
    const bool hasRows = fit->height > 1U;
    if (hasRows) fit->width = (std::min)(fit->width, columns);
    const bool usesIntensity = intensityBits != 0U && (!hasRows || intensityColumns >= fit->width);

    RangeGeometry geometry;
    geometry.width = static_cast<int>(fit->width);
    geometry.height = static_cast<int>(fit->height);
    std::uint32_t nextChannel = 0U;
    switch (input.codec) {
    case RangeInput::Codec::UniformSurface:
    case RangeInput::Codec::UniformProfile:
        geometry.zChannel = nextChannel++;
        break;
    case RangeInput::Codec::SurfacePointCloud:
        geometry.hasX = geometry.hasY = true;
        geometry.xChannel = nextChannel++;
        geometry.yChannel = nextChannel++;
        geometry.zChannel = nextChannel++;
        break;
    case RangeInput::Codec::ProfilePointCloud:
        geometry.hasX = true;
        geometry.computedY = true;
        geometry.xChannel = nextChannel++;
        geometry.zChannel = nextChannel++;
        break;
    }
    if (usesIntensity) {
        geometry.hasIntensity = true;
        geometry.intensityChannel = nextChannel++;
        geometry.intensityBits = intensityBits;
    }
    plan.range = geometry;
    return plan;
}

[[nodiscard]] RangePartPlan planUniformSurface(
    const GoPxLSdk::GoGdpSurfaceUniform& msg, const AnomalySink& sink, const std::uint32_t index)
{
    RangeInput input;
    input.codec = RangeInput::Codec::UniformSurface;
    input.declaredWidth = positiveInt(msg.Width());
    input.declaredHeight = positiveInt(msg.Length());
    input.samples = sourceOf2D(msg.Ranges());
    input.expectedItemSize = sizeof(k16s);
    input.strictExtent = true;
    input.intensity = sourceOf2D(msg.Intensities());
    input.resolution = msg.Resolution();
    input.offset = msg.Offset();
    return planRange(input, sink, index);
}

[[nodiscard]] RangePartPlan planSurfacePointCloud(
    const GoPxLSdk::GoGdpSurfacePointCloud& msg, const AnomalySink& sink, const std::uint32_t index)
{
    RangeInput input;
    input.codec = RangeInput::Codec::SurfacePointCloud;
    input.declaredWidth = positiveInt(msg.Width());
    input.declaredHeight = positiveInt(msg.Length());
    input.samples = sourceOf2D(msg.Ranges());
    input.expectedItemSize = sizeof(kPoint3d16s);
    input.strictExtent = true;
    input.intensity = sourceOf2D(msg.Intensities());
    input.resolution = msg.Resolution();
    input.offset = msg.Offset();
    return planRange(input, sink, index);
}

[[nodiscard]] RangePartPlan planUniformProfile(
    const GoPxLSdk::GoGdpProfileUniform& msg, const AnomalySink& sink, const std::uint32_t index)
{
    RangeInput input;
    input.codec = RangeInput::Codec::UniformProfile;
    input.declaredWidth = positiveInt(msg.Width());
    input.declaredHeight = 1;
    input.samples = sourceOf1D(msg.Ranges());
    input.expectedItemSize = sizeof(k16s);
    input.profile = true;
    input.intensity = sourceOf1D(msg.Intensities());
    input.resolution = msg.Resolution();
    input.offset = msg.Offset();
    return planRange(input, sink, index);
}

[[nodiscard]] RangePartPlan planProfilePointCloud(
    const GoPxLSdk::GoGdpProfilePointCloud& msg, const AnomalySink& sink, const std::uint32_t index)
{
    RangeInput input;
    input.codec = RangeInput::Codec::ProfilePointCloud;
    input.declaredWidth = positiveInt(msg.Width());
    input.declaredHeight = 1;
    input.samples = sourceOf1D(msg.Ranges());
    input.expectedItemSize = sizeof(kPoint16s);
    input.profile = true;
    input.intensity = sourceOf1D(msg.Intensities());
    input.resolution = msg.Resolution();
    input.offset = msg.Offset();
    return planRange(input, sink, index);
}

[[nodiscard]] GraphicsChannel coordinateChannel(
    const GraphicsChannelRole role, const GraphicsSampleType type, const std::uint8_t bits,
    const std::uint32_t part, const std::uint64_t firstBit, const std::uint64_t groupStepBits,
    const std::int64_t rowStepBits, const std::uint8_t wordBits, const GraphicsSampleByteOrder order)
{
    GraphicsChannel channel;
    channel.role = role;
    channel.type = type;
    channel.bits = bits;
    GraphicsSamplePosition position;
    position.part = part;
    position.firstBit = firstBit;
    position.groupStepBits = groupStepBits;
    position.groupColumns = 1U;
    position.rowStepBits = rowStepBits;
    position.wordBits = wordBits;
    position.byteOrder = order;
    position.bitOrder = GraphicsSampleBitOrder::LeastSignificantFirst;
    channel.position = position;
    return channel;
}

/** Adds the declared coordinates and intensity of a supported range component. */
void declareRangeChannels(GraphicsSampleComponentLayout& layout, const RangeInput& input,
                          const RangeGeometry& geometry, const std::uint32_t rangePart,
                          const std::optional<std::uint32_t> intensityPart)
{
    const std::int64_t rangeRowBits = static_cast<std::int64_t>(input.samples.rowBytes) * 8;
    const GraphicsSampleByteOrder order = nativeArrayOrder();
    const auto add = [&](const GraphicsChannelRole role, const std::uint32_t part,
                         const std::uint64_t firstBit, const std::uint64_t groupStepBits,
                         const std::int64_t rowStepBits, const std::uint8_t wordBits,
                         const GraphicsSampleByteOrder byteOrder) {
        layout.channels.push_back(coordinateChannel(role, GraphicsSampleType::Signed, 16U,
            part, firstBit, groupStepBits, rowStepBits, wordBits, byteOrder));
    };
    switch (input.codec) {
    case RangeInput::Codec::UniformSurface:
    case RangeInput::Codec::UniformProfile:
        add(GraphicsChannelRole::CoordinateC, rangePart, 0U, 16U, rangeRowBits, 16U, order);
        break;
    case RangeInput::Codec::SurfacePointCloud:
        add(GraphicsChannelRole::CoordinateA, rangePart, 0U, 48U, rangeRowBits, 16U, order);
        add(GraphicsChannelRole::CoordinateB, rangePart, 16U, 48U, rangeRowBits, 16U, order);
        add(GraphicsChannelRole::CoordinateC, rangePart, 32U, 48U, rangeRowBits, 16U, order);
        break;
    case RangeInput::Codec::ProfilePointCloud:
        add(GraphicsChannelRole::CoordinateA, rangePart, 0U, 32U, rangeRowBits, 16U, order);
        add(GraphicsChannelRole::CoordinateC, rangePart, 16U, 32U, rangeRowBits, 16U, order);
        break;
    }
    if (geometry.hasIntensity && intensityPart) {
        const std::uint8_t bits = geometry.intensityBits;
        GraphicsChannel channel = coordinateChannel(GraphicsChannelRole::Intensity,
            GraphicsSampleType::Unsigned, bits, *intensityPart, 0U, bits,
            static_cast<std::int64_t>(input.intensity.rowBytes) * 8, bits,
            bits == 8U ? GraphicsSampleByteOrder::NotApplicable : nativeArrayOrder());
        layout.channels.push_back(std::move(channel));
    }
}

struct PartName
{
    char id[16]{};
    char display[24]{};
};

[[nodiscard]] PartName partName(const bool image, const std::size_t ordinal) noexcept
{
    PartName name;
    const char* const base = image ? "image" : "range";
    const char* const display = image ? "Image" : "Range";
    if (ordinal == 0U) {
        std::snprintf(name.id, sizeof(name.id), "%s", base);
        std::snprintf(name.display, sizeof(name.display), "%s", display);
    } else {
        std::snprintf(name.id, sizeof(name.id), "%s-%zu", base, ordinal + 1U);
        std::snprintf(name.display, sizeof(name.display), "%s %zu", display, ordinal + 1U);
    }
    return name;
}

} // namespace

GocatorDataSetGraphicsFrameAdapter::Conversion GocatorDataSetGraphicsFrameAdapter::fillFrame(
    const GoPxLSdk::GoDataSet& dataSet, GraphicsFrameBuilder& builder,
    GocatorFrameAnomalies* anomalies, GocatorFrameCaptureFacts* facts,
    const gocator::SensorIdentity& sensor) const
{
    if (anomalies) *anomalies = {};
    if (facts) *facts = {};

    const StampInfo stamp = readStamp(dataSet);
    const auto count = dataSet.Count();
    const auto partCount = static_cast<std::uint32_t>(
        (std::min)(count, static_cast<decltype(count)>((std::numeric_limits<std::uint32_t>::max)())));
    const AnomalySink sink{anomalies, partCount};

    // Pass 1: inspect every part of the dataset. No part is dropped for a validation reason and one
    // part never decides another; only a part without any bytes is absent.
    struct ImagePart
    {
        ImagePlan layout;
        const GoPxLSdk::GoGdpMsg* message = nullptr;
        std::uint32_t index = 0;
    };
    struct RangePart
    {
        RangePartPlan planned;
        const GoPxLSdk::GoGdpMsg* message = nullptr;
        std::uint32_t index = 0;
        std::string sourceId;
    };
    std::array<std::optional<ImagePart>, kMaxParts> images;
    std::array<std::optional<RangePart>, kMaxParts> ranges;
    std::size_t imageSlots = 0;
    std::size_t rangeSlots = 0;
    bool sawRange = false;
    std::size_t originalRangeCount = 0U;
    const GoPxLSdk::GoGdpMsg* firstOriginalRange = nullptr;
    auto firstOriginalRangeIndex = (std::numeric_limits<std::uint32_t>::max)();

    const auto addImage = [&](std::optional<ImagePlan>&& layout, const GoPxLSdk::GoGdpMsg& message,
                              const std::uint32_t index) {
        if (!layout) return;
        if (imageSlots == kMaxParts) {
            sink.image(evidenceFromLayout(*layout, ImageReason::ExtentOverflow));
            return;
        }
        images[imageSlots++].emplace(ImagePart{std::move(*layout), &message, index});
    };
    const auto addPlan = [&](RangePartPlan&& plan, const GoPxLSdk::GoGdpMsg& message,
                             const std::uint32_t index) {
        const auto& input = plan.original;
        std::string sourceId;
        if ((input.samples.valid() || input.intensity.valid()) && originalRangeCount < kMaxParts) {
            GraphicsSampleComponentLayout layout;
            layout.format = GraphicsFormatIdentity{GraphicsFormatAuthority::Vendor,
                static_cast<std::uint64_t>(message.Type()), std::nullopt, "LMI.GoPxL.GDP.MessageType"};
            layout.source.containerId = message.DataSetId();
            layout.source.componentId = message.GdpId();
            layout.source.componentType = static_cast<std::uint64_t>(message.Type());
            std::vector<GraphicsSamplePartSource> inputs;
            std::optional<std::uint32_t> rangePart;
            std::optional<std::uint32_t> intensityPart;
            const auto appendPart = [&](const SourceBytes& bytes, const GraphicsSampleByteOrder order,
                                        const bool isRange, const bool profile)
                -> std::optional<std::uint32_t> {
                if (!bytes.valid()) return std::nullopt;
                const auto partIndex = static_cast<std::uint32_t>(inputs.size());
                inputs.push_back({bytes.data, bytes.bytes});
                auto physical = originalArrayPart(bytes, profile, order);
                if (input.declaredWidth) physical.source.reportedWidth = *input.declaredWidth;
                if (input.declaredHeight) physical.source.reportedHeight = *input.declaredHeight;
                if (isRange && plan.range) {
                    physical.kind = profile ? GraphicsSampleStorageKind::Array
                                            : GraphicsSampleStorageKind::Raster;
                    if (profile) {
                        physical.extent = GraphicsSampleExtent{
                            static_cast<std::uint64_t>(plan.range->width), std::nullopt};
                        physical.raster.reset();
                    } else {
                        physical.extent = GraphicsSampleExtent{
                            static_cast<std::uint64_t>(plan.range->width),
                            static_cast<std::uint64_t>(plan.range->height)};
                        physical.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded,
                            static_cast<std::uint64_t>(bytes.rowBytes) * 8U};
                    }
                }
                layout.parts.push_back(std::move(physical));
                return partIndex;
            };
            rangePart = appendPart(input.samples, nativeArrayOrder(), true, input.profile);
            intensityPart = appendPart(input.intensity,
                input.intensity.itemSize == 1U ? GraphicsSampleByteOrder::NotApplicable : nativeArrayOrder(),
                false, input.profile);
            if (plan.range && rangePart) {
                declareRangeChannels(layout, input, *plan.range, *rangePart, intensityPart);
            }
            sourceId = "gdp-original-" + std::to_string(index);
            auto original = builder.addSourceComponent(sourceId, layout, inputs, "GDP range source", "primary");
            applyCapture(original.capture(), message, stamp, sensor);
            plan.delivery.mark(original.capture());
            auto& attributes = original.capture().attributes;
            attributes.setText("gocator.dataSourceId", message.DataSourceId());
            attributes.setText("gocator.stampSourceId", message.StampSourceId());
            if (input.samples.valid()) attributes.setInteger("gocator.rangeItemBytes", input.samples.itemSize);
            if (input.intensity.valid()) attributes.setInteger("gocator.intensityItemBytes", input.intensity.itemSize);
            const auto calibration = [&](const char* key, const double value) {
                if (std::isfinite(value)) attributes.setReal(key, value, "mm");
            };
            calibration("gocator.xResolution", input.resolution.x);
            calibration("gocator.yResolution", input.resolution.y);
            calibration("gocator.zResolution", input.resolution.z);
            calibration("gocator.xOffset", input.offset.x);
            calibration("gocator.yOffset", input.offset.y);
            calibration("gocator.zOffset", input.offset.z);
            if (!firstOriginalRange) { firstOriginalRange = &message; firstOriginalRangeIndex = index; }
            ++originalRangeCount;
        } else if (input.samples.valid() || input.intensity.valid()) {
            GocatorRangeRejection evidence;
            evidence.reason = RangeReason::SizeLimitExceeded;
            evidence.part = index;
            sink.range(evidence);
            return;
        }
        if (!plan.range) return;
        if (rangeSlots == kMaxParts) {
            GocatorRangeRejection evidence;
            evidence.reason = RangeReason::SizeLimitExceeded;
            evidence.part = index;
            evidence.width = static_cast<std::uint32_t>(plan.range->width);
            evidence.height = static_cast<std::uint32_t>(plan.range->height);
            sink.range(evidence);
            return;
        }
        ranges[rangeSlots++].emplace(RangePart{std::move(plan), &message, index, std::move(sourceId)});
    };

    for (std::size_t index = 0; index < count; ++index) {
        const auto& message = dataSet.GdpMsgAt(index);
        const auto partIndex = static_cast<std::uint32_t>(index);
        switch (message.Type()) {
        case GoPxLSdk::MessageType::IMAGE:
            addImage(fitImage(static_cast<const GoPxLSdk::GoGdpImage&>(message), stamp, sink), message, partIndex);
            break;
        case GoPxLSdk::MessageType::UNIFORM_SURFACE:
            sawRange = true;
            addPlan(planUniformSurface(static_cast<const GoPxLSdk::GoGdpSurfaceUniform&>(message),
                sink, partIndex), message, partIndex);
            break;
        case GoPxLSdk::MessageType::SURFACE_POINT_CLOUD:
            sawRange = true;
            addPlan(planSurfacePointCloud(static_cast<const GoPxLSdk::GoGdpSurfacePointCloud&>(message),
                sink, partIndex), message, partIndex);
            break;
        case GoPxLSdk::MessageType::UNIFORM_PROFILE:
            sawRange = true;
            addPlan(planUniformProfile(static_cast<const GoPxLSdk::GoGdpProfileUniform&>(message),
                sink, partIndex), message, partIndex);
            break;
        case GoPxLSdk::MessageType::PROFILE_POINT_CLOUD:
            sawRange = true;
            addPlan(planProfilePointCloud(static_cast<const GoPxLSdk::GoGdpProfilePointCloud&>(message),
                sink, partIndex), message, partIndex);
            break;
        default:
            break;
        }
    }
    if (!sawRange) {
        GocatorRangeRejection evidence;
        evidence.reason = RangeReason::MissingRange;
        sink.range(evidence);
    }
    if (imageSlots == 0U && originalRangeCount == 0U) return {};

    // The image sample array belongs to the GDP source. Each readable image
    // refers to the same original component without copying its samples.
    std::size_t typedImageCount = 0U;
    for (auto& part : images) {
        if (!part) continue;
        const auto& image = static_cast<const GoPxLSdk::GoGdpImage&>(*part->message);
        const auto sourceId = "gdp-original-" + std::to_string(part->index);
        auto& layout = part->layout;
        std::vector<GraphicsSamplePartSource> parts{layout.partSource};
        auto original = builder.addSourceComponent(sourceId, layout.layout, parts,
            "GDP image source", "primary");
        applyCapture(original.capture(), image, stamp, sensor);
        applyImageSpatialFacts(original.capture(), image);
        layout.delivery.mark(original.capture());
        auto& attributes = original.capture().attributes;
        attributes.setText("gocator.dataSourceId", image.DataSourceId());
        attributes.setText("gocator.stampSourceId", image.StampSourceId());
        attributes.setInteger("gocator.pixelFormat", static_cast<std::uint64_t>(image.PixelFormat()));
        attributes.setInteger("gocator.colorFilter", image.ColorFilter());
        attributes.setInteger("gocator.pixelSize", image.PixelSize());
        attributes.setInteger("gocator.arrayItemBytes", layout.arrayItemBytes);
        if (layout.rawOnly) continue;
        const PartName name = partName(true, typedImageCount++);
        auto imageResource = builder.addImage(name.id, original, name.display, "primary");
        imageResource.descriptor().registration = GraphicsImageRegistration::Unregistered;
        applyCapture(imageResource.capture(), *part->message, stamp, sensor);
        applyImageSpatialFacts(imageResource.capture(), image);
        layout.delivery.mark(imageResource.capture());
    }

    const auto firstImagePart = [&]() -> const ImagePart* {
        for (const auto& part : images) if (part) return &*part;
        return nullptr;
    };
    const auto firstRangePart = [&]() -> const RangePart* {
        for (const auto& part : ranges) if (part) return &*part;
        return nullptr;
    };

    Conversion conversion;
    conversion.hasParts = true;
    // Keep the planned primary evidence until publish() actually succeeds or fails.
    if (const auto* range = firstRangePart()) {
        GocatorRangeRejection evidence;
        evidence.reason = RangeReason::StorageRefused;
        const auto& geometry = *range->planned.range;
        evidence.width = static_cast<std::uint32_t>(geometry.width);
        evidence.height = static_cast<std::uint32_t>(geometry.height);
        evidence.part = range->index;
        evidence.partCount = partCount;
        conversion.storageRange = evidence;
    } else if (const auto* image = firstImagePart()) {
        conversion.storageImage = evidenceFromLayout(image->layout, ImageReason::StorageRefused);
    } else if (firstOriginalRange) {
        GocatorRangeRejection evidence;
        evidence.reason = RangeReason::StorageRefused;
        evidence.part = firstOriginalRangeIndex;
        evidence.partCount = partCount;
        conversion.storageRange = evidence;
    }
    const auto noteStorageRefused = [&]() { conversion.storageFailed = true; };

    // Declare derived ranges before committing one frame allocation.
    struct AddedRange {
        const RangePart* part = nullptr;
        GraphicsFrameBuilder::Range range;
        std::optional<GraphicsFrameBuilder::Samples<float>> computedY;
        std::optional<GraphicsFrameBuilder::Samples<std::uint8_t>> heightValidity;
    };
    std::array<std::optional<AddedRange>, kMaxParts> addedRanges;
    std::size_t addedRangeCount = 0;
    for (const auto& part : ranges) {
        if (!part) continue;
        const RangeGeometry& geometry = *part->planned.range;
        const RangeInput& input = part->planned.original;
        const PartName name = partName(false, addedRangeCount);
        auto range = builder.addRange(name.id, geometry.width, geometry.height,
                                      name.display, "primary");
        RangeFrame& fields = *range;
        // With a distance of 0 every sample would have the same value, so it is no calibration.
        const auto given = [](const double distance) {
            return std::isfinite(distance) && distance != 0.0;
        };
        // Without a distance of Z the heights stay the codes of the sensor, on the pixel grid and without a unit.
        const bool hasHeights = given(input.resolution.z) && std::isfinite(input.offset.z);
        if (hasHeights) fields.lengthUnit = GraphicsLengthUnit::Millimeter;
        fields.rangeField = {
            "gocator.range",
            "Range",
            hasHeights ? "mm" : "",
            hasHeights ? MeasurementValueDomain::Calibrated : MeasurementValueDomain::Native,
            MeasurementSampleKind::GridSample,
            16U};
        fields.intensityField = {
            "gocator.intensity",
            "Intensity",
            "",
            MeasurementValueDomain::Native,
            MeasurementSampleKind::GridSample,
            geometry.hasIntensity ? geometry.intensityBits : static_cast<std::uint8_t>(0U)};
        fields.sensorType = "LMI Gocator";
        fields.frameId = frameId(*part->message, stamp);

        const auto setField = [&](GraphicsField& field, const std::uint32_t channel,
                                  const double scale, const double offset, const bool invalid) {
            field.samples = {part->sourceId, channel};
            field.scale = scale;
            field.offset = offset;
            if (invalid) field.invalidValue = kNullSample;
        };
        setField(fields.z, geometry.zChannel, hasHeights ? input.resolution.z : 1.0,
                 hasHeights ? input.offset.z : 0.0, true);
        const bool hasExplicitXY = hasHeights && (geometry.hasX || geometry.computedY)
            && (!geometry.hasX || given(input.resolution.x)) && (!geometry.hasY || given(input.resolution.y));
        if (hasExplicitXY && geometry.hasX)
            setField(fields.x, geometry.xChannel, input.resolution.x, input.offset.x, true);
        if (hasExplicitXY && geometry.hasY)
            setField(fields.y, geometry.yChannel, input.resolution.y, input.offset.y, true);
        if (geometry.hasIntensity) {
            fields.intensity.samples = {part->sourceId, geometry.intensityChannel};
        }
        if (hasExplicitXY) {
            fields.xyCoordinateMode = RangeFrameXYCoordinateMode::ExplicitXY;
        } else if (hasHeights && !geometry.hasX && given(input.resolution.x)
                   && (input.profile || given(input.resolution.y))) {
            fields.xyCoordinateMode = RangeFrameXYCoordinateMode::UniformPhysical;
            fields.xScale = input.resolution.x;
            fields.yScale = input.profile ? 1.0 : input.resolution.y;
            fields.xOffset = input.offset.x;
            fields.yOffset = input.offset.y;
        } else {
            fields.xyCoordinateMode = RangeFrameXYCoordinateMode::PixelGrid;
            fields.xScale = 1.0;
            fields.yScale = 1.0;
            fields.xOffset = 0.0;
            fields.yOffset = 0.0;
        }
        std::optional<GraphicsFrameBuilder::Samples<float>> computedY;
        if (hasExplicitXY && geometry.computedY) {
            computedY.emplace(range.addY<float>());
        }
        // Preserve the established product policy: an explicit calibrated XYZ/XZ
        // height is measured at a valid point, not at a null X or Y. The original
        // channels remain independently readable. Avoid allocating a mask unless
        // it invalidates a present Z that its own null code would not invalidate.
        std::optional<GraphicsFrameBuilder::Samples<std::uint8_t>> heightValidity;
        if (hasExplicitXY && geometry.hasX && visitPointTuples(input, geometry,
            [](std::size_t, bool placed, bool heightPresent) { return heightPresent && !placed; })) {
            heightValidity.emplace(range.addValidity(fields.z));
        }
        applyCapture(range.capture(), *part->message, stamp, sensor);
        part->planned.delivery.mark(range.capture());
        if (computedY || heightValidity) {
            range.descriptor().derivedFromSources.push_back({part->sourceId, std::nullopt});
        }
        addedRanges[addedRangeCount++].emplace(
            AddedRange{&*part, range, std::move(computedY), std::move(heightValidity)});
    }

    // Fill derived values. Null pointers mean the builder refused storage; publish
    // carries the error to the caller. Keep all absent tuples invalid in a mask.
    for (auto& added : addedRanges) {
        if (!added) continue;
        const auto& geometry = *added->part->planned.range;
        const std::size_t samples = static_cast<std::size_t>(geometry.width) * geometry.height;
        if (added->computedY) {
            auto* const y = added->computedY->data();
            if (y) std::fill_n(y, samples, 0.0F);
            else noteStorageRefused();
        }
        if (added->heightValidity) {
            auto* const mask = added->heightValidity->data();
            if (!mask) { noteStorageRefused(); continue; }
            std::fill_n(mask, samples, std::uint8_t{0});
            visitPointTuples(added->part->planned.original, geometry,
                [&](std::size_t index, bool placed, bool heightPresent) {
                    mask[index] = placed && heightPresent ? 1U : 0U;
                    return false;
                });
        }
    }

    const GoPxLSdk::GoGdpMsg& primaryMsg = firstRangePart() ? *firstRangePart()->message
        : firstImagePart() ? *firstImagePart()->message : *firstOriginalRange;
    // sourceName stays unset: the SDK names the source after the device when the frame is delivered.
    GraphicsFrameMetadata& metadata = builder.metadata();
    metadata.frameId = frameId(primaryMsg, stamp);
    if (stamp.valid) metadata.frameIndex = stamp.frameIndex;
    metadata.attributes.setInteger("gocator.datasetId",
                                   static_cast<std::int64_t>(primaryMsg.DataSetId()));

    if (facts && !conversion.storageFailed) {
        if (stamp.valid) {
            facts->stampFrameIndex = stamp.frameIndex;
            facts->stampTimestampTicks = stamp.timestampTicks;
        }
        facts->hasDatasetId = true;
        facts->datasetId = primaryMsg.DataSetId();
    }
    return conversion;
}

void GocatorDataSetGraphicsFrameAdapter::finishFrame(
    const Conversion& conversion, const GraphicsFrame* published,
    const GraphicsFrameError error, GocatorFrameAnomalies* anomalies,
    GocatorFrameCaptureFacts* facts) noexcept
{
    if (!published && facts) *facts = {};
    if (!anomalies) return;
    const bool refused = conversion.storageFailed || error == GraphicsFrameError::Capacity
        || error == GraphicsFrameError::Allocation || error == GraphicsFrameError::ClassNotPrepared
        || error == GraphicsFrameError::NoReadyCredit || error == GraphicsFrameError::ClassRefused;
    if (!published && refused) {
        if (conversion.storageRange) anomalies->add(*conversion.storageRange);
        else if (conversion.storageImage) anomalies->add(*conversion.storageImage);
    }
    for (std::size_t i = 0; i < anomalies->rangeCount; ++i) {
        auto& entry = anomalies->ranges[i];
        entry.frameRetained = published != nullptr;
        entry.imageRetained = published && published->hasImage();
        entry.rangeRetained = published && published->hasRangeFrame();
    }
    for (std::size_t i = 0; i < anomalies->imageCount; ++i) {
        auto& entry = anomalies->images[i];
        entry.frameRetained = published != nullptr;
        entry.imageRetained = published && published->hasImage();
    }
}

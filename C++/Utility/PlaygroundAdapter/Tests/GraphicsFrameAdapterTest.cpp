// This suite checks its results with assert(); Release configurations must not compile them out.
#ifdef NDEBUG
#undef NDEBUG
#endif

#include "GocatorDataSetGraphicsFrameAdapter.h"
#include "Internal/GocatorSdkRuntime.h"

#include <GraphicsEngine/GraphicsFrame.h>
#if defined(GOCATOR_TEST_FRAME_RECORD)
#include "framerecord/GraphicsFrameRecord.h"
#endif
#if defined(GOCATOR_TEST_RANGE_CONSUMERS)
#include "data/GraphicsCpuHistogram.h"
#include "data/GraphicsRangeGeometry.h"
#endif

#include <GoPxLSdk/GoDataSet.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpImage.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpPixelFormat.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpProfilePointCloud.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpProfileUniform.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpStamp.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpSurfacePointCloud.h>
#include <GoPxLSdk/GoGdpMsg/GoGdpSurfaceUniform.h>
#include <kApi/Data/kArray1.h>
#include <kApi/Data/kArray2.h>

#include <atomic>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace {

using graphics_frame_detail::GraphicsAllocation;
using graphics_frame_detail::GraphicsAllocationOrigin;
using graphics_frame_detail::GraphicsAllocationRef;
using graphics_frame_detail::GraphicsAllocationSlice;
using graphics_frame_detail::GraphicsAllocationState;
using graphics_frame_detail::GraphicsFrameAllocator;
using graphics_frame_detail::GraphicsFrameContext;

using RangeReason = GocatorRangeRejection::Reason;
using ImageReason = GocatorImageRejection::Reason;
constexpr std::int16_t kNullSample = (std::numeric_limits<std::int16_t>::min)();

static_assert(std::is_const_v<std::remove_reference_t<decltype(std::declval<const GraphicsFrame&>().images().front())>>);
static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<GraphicsSpan<std::uint8_t>>().data())>>);

/** Managed test backing that tracks live references and enforces exact sample limits. */
class TrackedManagedAllocation final : public GraphicsAllocation
{
public:
    [[nodiscard]] static GraphicsAllocation* create(
        const std::size_t capacityBytes,
        const std::uint64_t domainId,
        std::shared_ptr<std::atomic<std::size_t>> liveCount) noexcept
    {
        auto* rawBuffer = new (std::nothrow) std::byte[capacityBytes + 64U];
        if (!rawBuffer) return nullptr;
        const auto raw = reinterpret_cast<std::uintptr_t>(rawBuffer);
        auto* aligned = reinterpret_cast<std::byte*>((raw + 63U) & ~std::uintptr_t(63U));
        // Fresh storage is poisoned so a test can tell zero-filled bytes from untouched ones.
        std::memset(aligned, 0xAB, capacityBytes);
        auto* alloc = new (std::nothrow) TrackedManagedAllocation(
            rawBuffer, aligned, capacityBytes, domainId, std::move(liveCount));
        if (!alloc) delete[] rawBuffer;
        return alloc;
    }

    ~TrackedManagedAllocation() override
    {
        if (_liveCount) _liveCount->fetch_sub(1U, std::memory_order_relaxed);
    }

    void destroy() noexcept override
    {
        delete this;
    }

private:
    TrackedManagedAllocation(
        std::byte* rawBuffer,
        std::byte* alignedBase,
        std::size_t capacityBytes,
        std::uint64_t domainId,
        std::shared_ptr<std::atomic<std::size_t>> liveCount) noexcept
        : GraphicsAllocation(alignedBase, capacityBytes, GraphicsAllocationOrigin::Managed, 1U,
                             GraphicsAllocationState::Writable, domainId)
        , _buffer(rawBuffer)
        , _liveCount(std::move(liveCount))
    {
        if (_liveCount) _liveCount->fetch_add(1U, std::memory_order_relaxed);
    }

    std::unique_ptr<std::byte[]> _buffer;
    std::shared_ptr<std::atomic<std::size_t>> _liveCount;
};

class TrackedFrameAllocator final : public GraphicsFrameAllocator
{
public:
    TrackedFrameAllocator(
        GraphicsAllocationRef backing,
        std::size_t sampleLimit,
        std::uint64_t domainId,
        std::atomic<std::size_t>* reserveCalls,
        std::atomic<std::size_t>* usedBytes)
        : _backing(std::move(backing))
        , _sampleLimit(sampleLimit)
        , _domainId(domainId)
        , _reserveCalls(reserveCalls)
        , _usedBytes(usedBytes)
    {
    }

    GraphicsResult<GraphicsAllocationSlice> allocate(
        const std::size_t bytes, const std::size_t alignment) noexcept override
    {
        if (_reserveCalls) _reserveCalls->fetch_add(1U, std::memory_order_relaxed);
        if (alignment == 0U || (alignment & (alignment - 1U)) != 0U) {
            return GraphicsFrameError::InvalidInput;
        }
        const auto baseAddr = reinterpret_cast<std::uintptr_t>(_backing->base());
        const auto curAddr = baseAddr + static_cast<std::uintptr_t>(_cursor);
        const std::size_t alignMask = alignment - 1U;
        const std::size_t misalignment = static_cast<std::size_t>(curAddr & alignMask);
        const std::size_t pad = (misalignment == 0U) ? 0U : (alignment - misalignment);
        if (pad > _sampleLimit || _cursor + pad > _sampleLimit
            || bytes > _sampleLimit - (_cursor + pad)) {
            return GraphicsFrameError::Capacity;
        }
        const std::size_t offset = _cursor + pad;
        _cursor = offset + bytes;
        if (_usedBytes) _usedBytes->store(_cursor, std::memory_order_relaxed);
        return GraphicsAllocationSlice{_backing, offset, bytes};
    }

    bool isManaged() const noexcept override { return true; }
    std::uint64_t domainId() const noexcept override { return _domainId; }

private:
    GraphicsAllocationRef _backing;
    std::size_t _sampleLimit = 0U;
    std::uint64_t _domainId = 0U;
    std::size_t _cursor = 0U;
    std::atomic<std::size_t>* _reserveCalls = nullptr;
    std::atomic<std::size_t>* _usedBytes = nullptr;
};

/** Test context source mirroring WorkerFrameContextSource + FrameScopeAllocator invariants. */
class TrackedContextSource final : public GraphicsFrameContextSource
{
public:
    static constexpr std::uint64_t kDomainId = 7001U;

    std::atomic<std::size_t> calls{0};
    std::atomic<std::size_t> reserveCalls{0};
    std::atomic<std::size_t> requestedBytes{0};
    std::atomic<std::size_t> usedBytes{0};
    GraphicsFrameError nextError = GraphicsFrameError::NoError;
    std::size_t budgetDelta = 0; // Subtracted from allocated limit to test reserve overflow.
    const std::byte* lastBackingBase = nullptr;
    std::function<void()> onBeginFrame;

    [[nodiscard]] std::size_t liveAllocations() const noexcept
    {
        return _liveAllocations->load(std::memory_order_relaxed);
    }

    GraphicsResult<GraphicsFrameContext> beginFrame(const std::size_t sampleBytes) noexcept override
    {
        calls.fetch_add(1U, std::memory_order_relaxed);
        requestedBytes.store(sampleBytes, std::memory_order_relaxed);
        usedBytes.store(0U, std::memory_order_relaxed);
        if (onBeginFrame) onBeginFrame();
        if (nextError != GraphicsFrameError::NoError) {
            return nextError;
        }
        if (sampleBytes == 0U) {
            return GraphicsFrameError::InvalidInput;
        }
        const std::size_t limit = sampleBytes > budgetDelta ? sampleBytes - budgetDelta : 0U;
        auto* rawAlloc = TrackedManagedAllocation::create(limit, kDomainId, _liveAllocations);
        if (!rawAlloc) return GraphicsFrameError::Allocation;
        auto backing = GraphicsAllocationRef::adoptNew(rawAlloc);
        lastBackingBase = backing->base();
        auto allocator = std::make_shared<TrackedFrameAllocator>(
            std::move(backing), limit, kDomainId, &reserveCalls, &usedBytes);
        return GraphicsFrameContext(std::move(allocator));
    }

private:
    std::shared_ptr<std::atomic<std::size_t>> _liveAllocations = std::make_shared<std::atomic<std::size_t>>(0U);
};

/** Test-side conversion over the production fillFrame: publish, or report the refusal. */
struct TestConversion {
    std::optional<GraphicsFrame> frame;
    GocatorFrameAnomalies anomalies;
    GocatorFrameCaptureFacts facts;
    GraphicsFrameError error = GraphicsFrameError::NoError;
};

[[nodiscard]] TestConversion convertAll(const GocatorDataSetGraphicsFrameAdapter& adapter,
                                        const GoPxLSdk::GoDataSet& dataSet,
                                        GraphicsFrameContextSource& source)
{
    TestConversion result;
    GraphicsFrameBuilder builder(source);
    const auto conversion = adapter.fillFrame(dataSet, builder, &result.anomalies, &result.facts);
    if (!conversion.hasParts) return result;
    auto published = builder.publish();
    adapter.finishFrame(conversion, published ? &published.value() : nullptr,
        published ? GraphicsFrameError::NoError : published.error(), &result.anomalies, &result.facts);
    if (!published) {
        result.error = published.error();
        result.facts = {};
        return result;
    }
    result.frame = std::move(published).value();
    return result;
}

[[nodiscard]] std::optional<GraphicsFrame> convertFrame(const GocatorDataSetGraphicsFrameAdapter& adapter,
                                                        const GoPxLSdk::GoDataSet& dataSet,
                                                        GraphicsFrameContextSource& source)
{
    return convertAll(adapter, dataSet, source).frame;
}

[[nodiscard]] std::optional<GraphicsFrame> convertFrameWithRejection(
    const GocatorDataSetGraphicsFrameAdapter& adapter, const GoPxLSdk::GoDataSet& dataSet,
    GraphicsFrameContextSource& source, GocatorRangeRejection& rejection,
    GocatorImageRejection* imageRejection = nullptr,
    GraphicsFrameError* storageError = nullptr, GocatorFrameAnomalies* anomalies = nullptr,
    GocatorFrameCaptureFacts* facts = nullptr)
{
    auto result = convertAll(adapter, dataSet, source);
    rejection = result.anomalies.rangeCount != 0U ? result.anomalies.ranges[0] : GocatorRangeRejection{};
    if (result.anomalies.rangeCount != 0U) rejection.partCount = result.anomalies.ranges[0].partCount;
    if (imageRejection)
        *imageRejection = result.anomalies.imageCount != 0U ? result.anomalies.images[0] : GocatorImageRejection{};
    if (storageError) *storageError = result.error;
    if (anomalies) *anomalies = result.anomalies;
    if (facts) *facts = result.facts;
    if (!result.frame) {
        rejection.frameRetained = false;
        rejection.imageRetained = false;
        rejection.rangeRetained = false;
        if (imageRejection) imageRejection->imageRetained = false;
    } else {
        rejection.frameRetained = true;
        rejection.imageRetained = result.frame->hasImage();
        rejection.rangeRetained = result.frame->hasRangeFrame();
        if (imageRejection) imageRejection->imageRetained = result.frame->hasImage();
    }
    return result.frame;
}

} // namespace

/**
 * @brief Test-owned friend of the GoPxL message classes.
 *
 * The SDK headers declare this exact global class as a friend so their own tests can fill
 * message fields without a serializer. This suite uses the same seam to build the synthetic
 * `GoDataSet` inputs the Gocator adapter consumes; production code never depends on it.
 */
class GoGdpMsgTests
{
public:
    template <typename Message>
    static void setDataSetId(Message& message, const k64u id)
    {
        message.attributes.dataSetId = id;
    }

    static void setStamp(GoPxLSdk::GoGdpStamp& message, const k64u frameIndex)
    {
        message.frameIndex = frameIndex;
    }

    static void setStamp(GoPxLSdk::GoGdpStamp& message, const k64u frameIndex,
                         const k64u timestamp)
    {
        message.frameIndex = frameIndex;
        message.timestamp = timestamp;
    }

    static void setStampEncoder(GoPxLSdk::GoGdpStamp& message, const k64s encoder)
    {
        message.encoder = encoder;
    }

    /** Images, surfaces and profiles report their exposure time in nanoseconds. */
    template <typename Message>
    static void setExposure(Message& message, const k32f nanoseconds)
    {
        message.exposure = nanoseconds;
    }

    static void setImage(GoPxLSdk::GoGdpImage& message,
                         const k32u width,
                         const k32u height,
                         const GoPxLSdk::GoGdpPixelFormat::FormatType format,
                         const std::vector<k8u>& pixels)
    {
        assert(pixels.size() == std::size_t(width) * std::size_t(height));
        message.width = width;
        message.height = height;
        message.pixelSize = sizeof(k8u);
        message.pixelFormat = format;
        kArray2_Construct(message.pixels.Ref(), kTypeOf(k8u), height, width, kNULL);
        std::memcpy(kArray2_DataT(message.pixels.Get(), k8u), pixels.data(), pixels.size());
    }

    static void setImage(GoPxLSdk::GoGdpImage& message,
                         const k32u width,
                         const k32u height,
                         const GoPxLSdk::GoGdpPixelFormat::FormatType format,
                         const std::vector<k16u>& pixels)
    {
        assert(pixels.size() == std::size_t(width) * std::size_t(height));
        message.width = width;
        message.height = height;
        message.pixelSize = sizeof(k16u);
        message.pixelFormat = format;
        kArray2_Construct(message.pixels.Ref(), kTypeOf(k16u), height, width, kNULL);
        std::memcpy(kArray2_DataT(message.pixels.Get(), k16u), pixels.data(),
            pixels.size() * sizeof(k16u));
    }

    static void setWordImageBuffer(GoPxLSdk::GoGdpImage& message,
                                   k32u width, k32u height,
                                   GoPxLSdk::GoGdpPixelFormat::FormatType format,
                                   k32u pixelSize, k32u rowWords,
                                   const std::vector<k16u>& words)
    {
        assert(words.size() == std::size_t(height) * rowWords);
        message.width = width;
        message.height = height;
        message.pixelSize = pixelSize;
        message.pixelFormat = format;
        kArray2_Construct(message.pixels.Ref(), kTypeOf(k16u), height, rowWords, kNULL);
        std::memcpy(kArray2_DataT(message.pixels.Get(), k16u), words.data(), words.size() * sizeof(k16u));
    }

    static void setColorFilter(GoPxLSdk::GoGdpImage& message, kCfa filter)
    {
        message.colorFilter = filter;
    }

    static void setImageBuffer(GoPxLSdk::GoGdpImage& message,
                               const k32u width,
                               const k32u height,
                               const GoPxLSdk::GoGdpPixelFormat::FormatType format,
                               const k32u pixelSize,
                               const k32u rowBytes,
                               const std::vector<k8u>& bytes)
    {
        assert(bytes.size() == std::size_t(rowBytes) * std::size_t(height));
        message.width = width;
        message.height = height;
        message.pixelSize = pixelSize;
        message.pixelFormat = format;
        kArray2_Construct(message.pixels.Ref(), kTypeOf(k8u), height, rowBytes, kNULL);
        std::memcpy(kArray2_DataT(message.pixels.Get(), k8u), bytes.data(), bytes.size());
    }

    static void setImageSpatialFacts(GoPxLSdk::GoGdpImage& image,
                                     const kPoint64f resolution, const kPoint64f offset,
                                     const bool flipX, const bool flipY, const bool columnBased)
    {
        image.resolution = resolution;
        image.offset = offset;
        image.flippedX = flipX;
        image.flippedY = flipY;
        image.columnBased = columnBased;
        image.attributes.spaceType = 2U;
        image.attributes.hasTransform = true;
        image.attributes.transform.xt = 17.125;
        image.attributes.transform.yt = -3.75;
    }

    static void setImageHeight(GoPxLSdk::GoGdpImage& message, const k32u height)
    {
        message.height = height;
    }

    static void setSurfaceWidth(GoPxLSdk::GoGdpSurfaceUniform& message, k32u width)
    {
        message.width = width;
    }

    static void setSurfacePointCloudWidth(GoPxLSdk::GoGdpSurfacePointCloud& message, k32u width)
    {
        message.width = width;
    }

    static void setUniformProfileWidth(GoPxLSdk::GoGdpProfileUniform& message, k32u width)
    {
        message.width = width;
    }

    static void setProfilePointCloudWidth(GoPxLSdk::GoGdpProfilePointCloud& message, k32u width)
    {
        message.width = width;
    }

    /** Range samples of an item size the adapter cannot interpret (four bytes per sample). */
    static void setUniformSurfaceInt32(GoPxLSdk::GoGdpSurfaceUniform& message,
                                       const k32u width,
                                       const k32u height,
                                       const std::vector<k32s>& ranges)
    {
        assert(ranges.size() == std::size_t(width) * std::size_t(height));
        message.width = width;
        message.length = height;
        kArray2_Construct(message.ranges.Ref(), kTypeOf(k32s), height, width, kNULL);
        std::memcpy(kArray2_DataT(message.ranges.Get(), k32s), ranges.data(),
            ranges.size() * sizeof(k32s));
    }

    static void setUniformSurface(GoPxLSdk::GoGdpSurfaceUniform& message,
                                  const k32u width,
                                  const k32u height,
                                  const kPoint3d64f& resolution,
                                  const kPoint3d64f& offset,
                                  const std::vector<k16s>& ranges,
                                  const std::vector<k16u>& intensities,
                                  const k32u intensityWidth = 0,
                                  const k32u intensityLength = 0)
    {
        assert(ranges.size() == std::size_t(width) * std::size_t(height));
        message.width = width;
        message.length = height;
        message.resolution = resolution;
        message.offset = offset;
        kArray2_Construct(message.ranges.Ref(), kTypeOf(k16s), height, width, kNULL);
        std::memcpy(kArray2_DataT(message.ranges.Get(), k16s), ranges.data(),
            ranges.size() * sizeof(k16s));
        if (!intensities.empty())
        {
            const k32u columns = intensityWidth != 0 ? intensityWidth : width;
            const k32u rows = intensityLength != 0 ? intensityLength : height;
            assert(intensities.size() == std::size_t(columns) * std::size_t(rows));
            message.intensityWidth = columns;
            message.intensityLength = rows;
            kArray2_Construct(message.intensities.Ref(), kTypeOf(k16u), rows, columns, kNULL);
            std::memcpy(kArray2_DataT(message.intensities.Get(), k16u), intensities.data(),
                intensities.size() * sizeof(k16u));
        }
    }

    static void setSurfacePointCloud(GoPxLSdk::GoGdpSurfacePointCloud& message,
                                     const k32u width,
                                     const k32u height,
                                     const kPoint3d64f& resolution,
                                     const kPoint3d64f& offset,
                                     const std::vector<kPoint3d16s>& points,
                                     const std::vector<k16u>& intensities = {})
    {
        assert(points.size() == std::size_t(width) * std::size_t(height));
        message.width = width;
        message.length = height;
        message.resolution = resolution;
        message.offset = offset;
        kArray2_Construct(message.ranges.Ref(), kTypeOf(kPoint3d16s), height, width, kNULL);
        std::memcpy(kArray2_DataT(message.ranges.Get(), kPoint3d16s), points.data(),
            points.size() * sizeof(kPoint3d16s));
        if (!intensities.empty())
        {
            assert(intensities.size() == points.size());
            message.intensityWidth = width;
            message.intensityLength = height;
            kArray2_Construct(message.intensities.Ref(), kTypeOf(k16u), height, width, kNULL);
            std::memcpy(kArray2_DataT(message.intensities.Get(), k16u), intensities.data(),
                intensities.size() * sizeof(k16u));
        }
    }

    static void setUniformProfile(GoPxLSdk::GoGdpProfileUniform& message,
                                  const k32u width,
                                  const kPoint3d64f& resolution,
                                  const kPoint3d64f& offset,
                                  const std::vector<k16s>& ranges,
                                  const std::vector<k8u>& intensities = {})
    {
        assert(ranges.size() == std::size_t(width));
        message.width = width;
        message.resolution = resolution;
        message.offset = offset;
        kArray1_Construct(message.ranges.Ref(), kTypeOf(k16s), width, kNULL);
        std::memcpy(kArray1_DataT(message.ranges.Get(), k16s), ranges.data(),
            ranges.size() * sizeof(k16s));
        if (!intensities.empty())
        {
            assert(intensities.size() == ranges.size());
            message.intensityWidth = width;
            kArray1_Construct(message.intensities.Ref(), kTypeOf(k8u), width, kNULL);
            std::memcpy(kArray1_DataT(message.intensities.Get(), k8u), intensities.data(),
                intensities.size() * sizeof(k8u));
        }
    }

    static void setProfilePointCloud(GoPxLSdk::GoGdpProfilePointCloud& message,
                                     const k32u width,
                                     const kPoint3d64f& resolution,
                                     const kPoint3d64f& offset,
                                     const std::vector<kPoint16s>& points,
                                     const std::vector<k8u>& intensities = {})
    {
        assert(points.size() == std::size_t(width));
        message.width = width;
        message.resolution = resolution;
        message.offset = offset;
        kArray1_Construct(message.ranges.Ref(), kTypeOf(kPoint16s), width, kNULL);
        std::memcpy(kArray1_DataT(message.ranges.Get(), kPoint16s), points.data(),
            points.size() * sizeof(kPoint16s));
        if (!intensities.empty())
        {
            assert(intensities.size() == points.size());
            message.intensityWidth = width;
            kArray1_Construct(message.intensities.Ref(), kTypeOf(k8u), width, kNULL);
            std::memcpy(kArray1_DataT(message.intensities.Get(), k8u), intensities.data(),
                intensities.size() * sizeof(k8u));
        }
    }
};

namespace {

using Expected = std::vector<std::optional<double>>;

/** Expects the common marks of an incomplete frame on the original and on what shows it, or no marks without counts. */
void expectIncomplete(const GraphicsFrame& frame, const std::int64_t received = 0, const std::int64_t expected = 0)
{
    const auto check = [&](const GraphicsCaptureInfo& capture) {
        const auto* const mark = capture.attributes.find("incomplete");
        const auto* const arrived = capture.attributes.find("receivedBytes");
        const auto* const whole = capture.attributes.find("expectedBytes");
        if (expected == 0) {
            assert(!mark && !arrived && !whole);
            return;
        }
        assert(mark && mark->type == GraphicsAttributeType::Boolean && mark->integer == 1);
        assert(arrived && arrived->integer == received && arrived->unit == "B");
        assert(whole && whole->integer == expected && whole->unit == "B");
    };
    check(frame.sourceComponents().front().descriptor.capture);
    for (const auto& image : frame.images()) check(image.descriptor.capture);
    for (const auto& range : frame.ranges()) check(range.descriptor.capture);
}

void expectStored(const GraphicsFrame& frame, const GraphicsChannelRef& channel,
                  const int width, const int height, const Expected& expected, const char* what)
{
    const auto reader = frame.read(channel);
    if (!reader) {
        std::fprintf(stderr, "%s: cannot read channel: %s\n", what, reader.problem() ? reader.problem() : "unknown");
        assert(false);
    }
    assert(reader.width() == width && reader.height() == height);
    assert(expected.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int row = 0; row < height; ++row) {
        for (int column = 0; column < width; ++column) {
            const auto actual = reader.value(column, row);
            const auto& want = expected[static_cast<std::size_t>(row * width + column)];
            if (actual.has_value() != want.has_value()
                || (actual && *actual != *want)) {
                std::fprintf(stderr, "%s[%d,%d]: stored %s, expected %s\n", what, column, row,
                    actual ? std::to_string(*actual).c_str() : "missing",
                    want ? std::to_string(*want).c_str() : "missing");
                assert(false);
            }
        }
    }
}

void expectPhysical(const GraphicsFrame& frame, const GraphicsField& field,
                    const int width, const int height, const Expected& expected, const char* what)
{
    const auto reader = frame.read(field);
    if (!reader) {
        std::fprintf(stderr, "%s: cannot read field: %s\n", what, reader.problem() ? reader.problem() : "unknown");
        assert(false);
    }
    assert(reader.width() == width && reader.height() == height);
    assert(expected.size() == static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
    for (int row = 0; row < height; ++row) {
        for (int column = 0; column < width; ++column) {
            const auto actual = reader.physical(column, row);
            const auto& want = expected[static_cast<std::size_t>(row * width + column)];
            if (actual.has_value() != want.has_value()
                || (actual && *actual != *want)) {
                std::fprintf(stderr, "%s[%d,%d]: physical %s, expected %s\n", what, column, row,
                    actual ? std::to_string(*actual).c_str() : "invalid",
                    want ? std::to_string(*want).c_str() : "invalid");
                assert(false);
            }
        }
    }
}

void expectRange(const RangeFrame& frame,
                 const int width,
                 const int height,
                 const RangeFrameXYCoordinateMode xyMode,
                 const double xScale,
                 const double yScale,
                 const double xOffset,
                 const double yOffset)
{
    assert(frame.isValid());
    assert(frame.width == width);
    assert(frame.height == height);
    assert(frame.lengthUnit == GraphicsLengthUnit::Millimeter);
    assert(frame.xyCoordinateMode == xyMode);
    assert(frame.xScale == xScale);
    assert(frame.yScale == yScale);
    assert(frame.xOffset == xOffset);
    assert(frame.yOffset == yOffset);
    assert(frame.sensorType == "LMI Gocator");
    assert(frame.rangeField.id == "gocator.range");
    assert(frame.rangeField.displayName == "Range");
    assert(frame.rangeField.unitSymbol == "mm");
    assert(frame.rangeField.domain == MeasurementValueDomain::Calibrated);
    assert(frame.rangeField.sampleKind == MeasurementSampleKind::GridSample);
    assert(frame.rangeField.bitsPerSample == 16U);
    assert(frame.intensityField.id == "gocator.intensity");
    assert(frame.intensityField.displayName == "Intensity");
    assert(frame.intensityField.unitSymbol.empty());
    assert(frame.intensityField.domain == MeasurementValueDomain::Native);
    assert(frame.intensityField.sampleKind == MeasurementSampleKind::GridSample);
}

std::shared_ptr<GoPxLSdk::GoGdpStamp> stamp(const k64u frameIndex)
{
    auto value = std::make_shared<GoPxLSdk::GoGdpStamp>();
    GoGdpMsgTests::setStamp(*value, frameIndex);
    return value;
}

std::shared_ptr<GoPxLSdk::GoGdpStamp> stamp(const k64u frameIndex, const k64u timestamp)
{
    auto value = std::make_shared<GoPxLSdk::GoGdpStamp>();
    GoGdpMsgTests::setStamp(*value, frameIndex, timestamp);
    return value;
}

/** The calibrated surface used by the Playground 3D codec parity fixture. */
void expectCalibratedSurface(const GraphicsFrame& converted, const bool withImage = false)
{
    assert(converted.ranges().size() == 1U);
    assert(withImage ? converted.images().size() == 1U : converted.images().empty());
    assert(converted.pointClouds().empty());
    assert(converted.surfaces().empty());
    assert(converted.ranges().front().descriptor.id == "range");
    assert(converted.ranges().front().descriptor.displayName == "Range");
    const RangeFrame& range = converted.ranges().front().payload;
    expectRange(range, 3, 2, RangeFrameXYCoordinateMode::UniformPhysical, 0.5, 0.25, 10.0, 20.0);
    assert(range.z.samples);
    assert(range.z.scale == 2.0 && range.z.offset == -1.0);
    assert(range.z.invalidValue && *range.z.invalidValue == -32768.0);
    assert(range.intensity.samples);
    assert(range.intensity.scale == 1.0 && range.intensity.offset == 0.0 && !range.intensity.invalidValue);
    expectStored(converted, range.z.samples, 3, 2,
        {1.0, 2.0, -32768.0, 4.0, -32768.0, 6.0}, "surface stored Z");
    expectPhysical(converted, range.z, 3, 2,
        {1.0, 3.0, std::nullopt, 7.0, std::nullopt, 11.0}, "surface physical Z");
    expectStored(converted, range.intensity.samples, 3, 2,
        {10.0, 20.0, 30.0, 40.0, 50.0, 60.0}, "surface stored intensity");
    expectPhysical(converted, range.intensity, 3, 2,
        {10.0, 20.0, 30.0, 40.0, 50.0, 60.0}, "surface physical intensity");
    assert(range.intensityField.bitsPerSample == 16U);
    assert(range.frameId == "42");
    assert(converted.metadata().sourceName.empty()); // the SDK fills it at delivery
    assert(converted.metadata().frameId == "42");
    assert(converted.metadata().frameIndex == std::uint64_t{42});
}

} // namespace

/** Ordinary SDK fixtures only: original source components and direct references. */
static void verifySourceLayout()
{
    using Gdp = GoPxLSdk::GoGdpPixelFormat;
    const GocatorDataSetGraphicsFrameAdapter adapter;
    const auto nativeOrder = [] {
        const std::uint16_t one = 1U;
        return *reinterpret_cast<const std::uint8_t*>(&one) == 1U
            ? GraphicsSampleByteOrder::LittleEndian : GraphicsSampleByteOrder::BigEndian;
    }();
    struct Fixture { Gdp::FormatType source; Gdp::FormatType standard; unsigned filter; GraphicsPixelFormat image; };
    const Fixture fixtures[] = {
        {Gdp::Mono8, Gdp::Mono8, 0, GraphicsPixelFormat::Mono8},
        {Gdp::Greyscale_8BPP, Gdp::Mono8, 0, GraphicsPixelFormat::Mono8},
        {Gdp::CFA_8BPP, Gdp::BayerBG8, 1, GraphicsPixelFormat::BayerBG8},
        {Gdp::CFA_8BPP, Gdp::BayerGB8, 2, GraphicsPixelFormat::BayerGB8},
        {Gdp::CFA_8BPP, Gdp::BayerRG8, 3, GraphicsPixelFormat::BayerRG8},
        {Gdp::CFA_8BPP, Gdp::BayerGR8, 4, GraphicsPixelFormat::BayerGR8},
    };
    for (const auto& fixture : fixtures) {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet set;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 2, fixture.source, std::vector<k8u>{12, 34, 56, 78});
        GoGdpMsgTests::setColorFilter(*image, static_cast<kCfa>(fixture.filter));
        GoGdpMsgTests::setDataSetId(*image, 0x123456789ULL);
        set.Add(image);
        auto result = convertFrame(adapter, set, storage);
        assert(result && result->sourceComponents().size() == 1U && result->images().size() == 1U);
        const auto& original = result->sourceComponents().front();
        const auto& typed = result->images().front();
        const auto& source = original.payload;
        assert(source.layout.format && source.layout.format->code == static_cast<std::uint32_t>(fixture.source));
        if (fixture.source != fixture.standard) {
            assert(source.layout.format->authority == GraphicsFormatAuthority::Vendor);
            assert(source.layout.standardLayoutFormat);
            assert(source.layout.standardLayoutFormat->code == static_cast<std::uint32_t>(fixture.standard));
        } else {
            assert(source.layout.format->authority == GraphicsFormatAuthority::Pfnc);
            assert(!source.layout.standardLayoutFormat);
        }
        assert(source.layout.source.containerId == 0x123456789ULL);
        assert(source.layout.extent && source.layout.extent->width == 2U && source.layout.extent->height == 2U);
        assert(source.layout.parts.size() == 1U);
        const auto& part = source.layout.parts.front();
        assert(part.extent && part.extent->width == 2U && part.extent->height == 2U);
        assert(part.raster && part.raster->rowStrideBits == 2U * 8U);
        assert(part.byteOrder == GraphicsSampleByteOrder::NotApplicable);
        assert(typed.payload.width == 2 && typed.payload.height == 2);
        assert(typed.payload.channels[0].componentId == original.descriptor.id);
        assert(!typed.payload.channels[1]);
        const auto channelLayout = graphicsChannelLayout(source.layout);
        assert(channelLayout.problem == nullptr && channelLayout.channels.size() == 1U);
        assert(channelLayout.channels[0].role == (fixture.source == Gdp::CFA_8BPP
            ? GraphicsChannelRole::Mosaic : GraphicsChannelRole::Mono));
        assert(source.partBytes.size() == 1U && source.partBytes.front().size() == 4U);
        const std::uint8_t expected[] = {12, 34, 56, 78};
        assert(std::memcmp(source.partBytes.front().data(), expected, sizeof(expected)) == 0);
        assert(typed.descriptor.derivedFromSources.empty());
        assert(storage.requestedBytes == 4U && storage.usedBytes == 4U);
        const auto view = result->read(typed.payload.channels[0]).view<std::uint8_t>();
        assert(view && view->data == source.partBytes.front().data());
        expectStored(*result, typed.payload.channels[0], 2, 2,
            {12.0, 34.0, 56.0, 78.0}, "Mono8/Bayer stored");
    }
    // Standard and vendor word samples share one original component without conversion.
    for (const auto format : {Gdp::Mono16, Gdp::Greyscale_16BPP, Gdp::Mono10}) {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet set;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 1, format, std::vector<k16u>{256, 1023});
        set.Add(image);
        const auto result = convertFrame(adapter, set, storage);
        assert(result && result->sourceComponents().size() == 1U && result->images().size() == 1U);
        const auto& original = result->sourceComponents().front();
        const auto& typed = result->images().front();
        assert(original.payload.layout.format && original.payload.layout.format->code
            == static_cast<std::uint32_t>(format));
        if (format == Gdp::Greyscale_16BPP) {
            assert(original.payload.layout.format->authority == GraphicsFormatAuthority::Vendor);
            assert(original.payload.layout.standardLayoutFormat
                && original.payload.layout.standardLayoutFormat->code == static_cast<std::uint32_t>(Gdp::Mono16));
        }
        const auto& part = original.payload.layout.parts.front();
        assert(part.byteOrder == nativeOrder);
        assert(part.extent && part.extent->width == 2U && part.extent->height == 1U);
        assert(part.raster && part.raster->rowStrideBits == 4U * 8U);
        assert(original.payload.partBytes.size() == 1U && original.payload.partBytes.front().size() == 4U);
        assert(typed.payload.channels[0].componentId == original.descriptor.id);
        assert(storage.requestedBytes == 4U && storage.usedBytes == 4U);
        expectStored(*result, typed.payload.channels[0], 2, 1, {256.0, 1023.0}, "word image stored");
        if (format != Gdp::Mono10) {
            const auto view = result->read(typed.payload.channels[0]).view<std::uint16_t>();
            assert(view && view->data == reinterpret_cast<const std::uint16_t*>(
                original.payload.partBytes.front().data()));
        }
    }
    // Normal byte rasters include documented vendor BGR, packed 12-bit and exact YCbCr422 orders.
    struct ByteRasterFixture { Gdp::FormatType source; GraphicsPixelFormat image; std::size_t channels; };
    for (const auto& fixture : {ByteRasterFixture{Gdp::BGR_8BPC, GraphicsPixelFormat::BGR8, 3U},
                                ByteRasterFixture{Gdp::Mono12Packed, GraphicsPixelFormat::Mono12Packed, 1U},
                                ByteRasterFixture{Gdp::YCbCr422_8, GraphicsPixelFormat::YCbCr422_8, 3U},
                                ByteRasterFixture{Gdp::YCbCr422_8_CbYCrY, GraphicsPixelFormat::YCbCr422_8_CbYCrY, 3U}}) {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet set;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        const std::vector<k8u> bytes = fixture.source == Gdp::BGR_8BPC ? std::vector<k8u>{3, 4, 5, 6, 7, 8}
            : fixture.source == Gdp::Mono12Packed ? std::vector<k8u>{0x23, 0xC1, 0xAB}
            : std::vector<k8u>{82, 90, 82, 240};
        GoGdpMsgTests::setImageBuffer(*image, 2, 1, fixture.source,
            fixture.source == Gdp::BGR_8BPC ? 3U : 2U, static_cast<k32u>(bytes.size()), bytes);
        set.Add(image);
        const auto result = convertFrame(adapter, set, storage);
        assert(result && result->sourceComponents().size() == 1U && result->images().size() == 1U);
        const auto& original = result->sourceComponents().front();
        const auto& typed = result->images().front();
        assert(original.payload.layout.format && original.payload.layout.format->code
            == static_cast<std::uint32_t>(fixture.source));
        if (fixture.source == Gdp::BGR_8BPC) {
            assert(original.payload.layout.format->authority == GraphicsFormatAuthority::Vendor);
            assert(original.payload.layout.standardLayoutFormat
                && original.payload.layout.standardLayoutFormat->code
                    == static_cast<std::uint32_t>(fixture.image));
        } else if (fixture.source == Gdp::Mono12Packed) {
            assert(original.payload.layout.format->authority == GraphicsFormatAuthority::GigEVision);
        } else {
            assert(original.payload.layout.format->authority == GraphicsFormatAuthority::Pfnc);
        }
        const auto channelLayout = graphicsChannelLayout(original.payload.layout);
        assert(channelLayout.problem == nullptr && channelLayout.channels.size() == fixture.channels);
        assert(typed.payload.channels[0].componentId == original.descriptor.id);
        assert(typed.payload.channels[fixture.channels - 1U].componentId == original.descriptor.id);
        if (fixture.channels == 3U)
            assert(!typed.payload.channels[3]);
        assert(original.payload.partBytes.size() == 1U);
        assert(original.payload.partBytes.front().size() == bytes.size());
        assert(std::memcmp(original.payload.partBytes.front().data(), bytes.data(), bytes.size()) == 0);
        assert(storage.requestedBytes == bytes.size() && storage.usedBytes == bytes.size());
        if (fixture.source == Gdp::BGR_8BPC) {
            expectStored(*result, typed.payload.channels[0], 2, 1, {3.0, 6.0}, "BGR blue");
            expectStored(*result, typed.payload.channels[1], 2, 1, {4.0, 7.0}, "BGR green");
            expectStored(*result, typed.payload.channels[2], 2, 1, {5.0, 8.0}, "BGR red");
        } else if (fixture.source == Gdp::Mono12Packed) {
            expectStored(*result, typed.payload.channels[0], 2, 1, {561.0, 2748.0}, "Mono12Packed");
        }
    }
    // The documented vendor BGRX code has an unused fourth channel, not alpha;
    // without a normative typed view it remains an original source only.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet set;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        const std::vector<k8u> bytes{3, 4, 5, 0, 6, 7, 8, 0};
        GoGdpMsgTests::setImageBuffer(*image, 2, 1, Gdp::BGRX_8BPC, 4U, 8U, bytes);
        set.Add(image);
        const auto result = convertFrame(adapter, set, storage);
        assert(result && result->sourceComponents().size() == 1U && result->images().empty());
        const auto& original = result->sourceComponents().front().payload;
        assert(original.layout.format && original.layout.format->code == Gdp::BGRX_8BPC);
        assert(original.layout.format->authority == GraphicsFormatAuthority::Vendor);
        assert(!original.layout.standardLayoutFormat);
        assert(original.layout.channels.empty());
        assert(graphicsChannelLayout(original.layout).problem != nullptr);
        assert(std::memcmp(original.partBytes.front().data(), bytes.data(), bytes.size()) == 0);
        assert(storage.requestedBytes == bytes.size() && storage.usedBytes == bytes.size());
    }
    // Color word formats keep native endian evidence from the SDK word type and
    // keep the reported row stride when it has padding.
    struct ColorWordFixture { Gdp::FormatType format; };
    const ColorWordFixture colorWords[] = {
        {Gdp::Rgb10}, {Gdp::Bgr10}, {Gdp::Rgb12}, {Gdp::Bgr12},
    };
    const std::vector<k16u> words{11, 22, 33, 44, 55, 66, 0xa5a5,
                                 77, 88, 99, 111, 222, 333, 0x5a5a};
    constexpr std::size_t stride = 7U * sizeof(k16u);
    const auto originalByteCount = words.size() * sizeof(k16u);
    for (const auto& fixture : colorWords) {
        for (const bool typedWords : {true, false}) {
            TrackedContextSource storage;
            GoPxLSdk::GoDataSet set;
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            if (typedWords) {
                GoGdpMsgTests::setWordImageBuffer(*image, 2, 2, fixture.format, 6U, 7U, words);
            } else {
                // Same ordinary image extent and readable bytes, but an opaque
                // byte array does not establish the byte order of its words.
                std::vector<k8u> bytes(originalByteCount);
                std::memcpy(bytes.data(), words.data(), bytes.size());
                GoGdpMsgTests::setImageBuffer(*image, 2, 2, fixture.format, 6U, stride, bytes);
            }
            set.Add(image);
            const auto converted = convertAll(adapter, set, storage);
            assert(converted.frame && converted.frame->sourceComponents().size() == 1U);
            const auto& frame = *converted.frame;
            const auto& original = frame.sourceComponents().front().payload;
            assert(original.layout.format && original.layout.format->authority == GraphicsFormatAuthority::Pfnc);
            assert(original.layout.format->code == static_cast<std::uint32_t>(fixture.format));
            const auto& part = original.layout.parts.front();
            assert(part.extent && part.extent->width == 2U && part.extent->height == 2U);
            assert(part.raster && part.raster->rowStrideBits == stride * 8U);
            assert(part.byteOrder == (typedWords ? nativeOrder : GraphicsSampleByteOrder::Unspecified));
            assert(original.partBytes.front().size() == originalByteCount);
            // Includes both original inter-row/end-of-row padding words.
            assert(std::memcmp(original.partBytes.front().data(), words.data(), originalByteCount) == 0);
            assert(storage.requestedBytes == originalByteCount && storage.usedBytes == originalByteCount);
            if (typedWords) {
                assert(frame.images().size() == 1U);
                const auto& view = frame.images().front();
                assert(view.payload.channels[0].componentId == frame.sourceComponents().front().descriptor.id);
                assert(view.payload.channels[1].componentId == frame.sourceComponents().front().descriptor.id);
                assert(view.payload.channels[2].componentId == frame.sourceComponents().front().descriptor.id);
                expectStored(frame, view.payload.channels[0], 2, 2,
                    {11.0, 44.0, 77.0, 111.0}, "color word channel 0");
                expectStored(frame, view.payload.channels[1], 2, 2,
                    {22.0, 55.0, 88.0, 222.0}, "color word channel 1");
                expectStored(frame, view.payload.channels[2], 2, 2,
                    {33.0, 66.0, 99.0, 333.0}, "color word channel 2");
                assert(converted.anomalies.imageCount == 0U);
            } else {
                assert(frame.images().empty());
                assert(converted.anomalies.imageCount == 1U);
                assert(converted.anomalies.images[0].reason == ImageReason::UnsupportedFormat);
            }
        }
    }
    // Range calibration stays as stored 16-bit codes plus double scale/offset on the fields.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet set;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1, {1.0, 1.0, 2.0}, {0.0, 0.0, 1.0},
            {3, 5}, {20, 40});
        set.Add(surface);
        auto converted = convertFrame(adapter, set, storage);
        assert(converted && converted->sourceComponents().size() == 1U && converted->ranges().size() == 1U);
        const auto& original = converted->sourceComponents().front();
        const auto& range = converted->ranges().front();
        assert(original.descriptor.id == "gdp-original-0");
        assert(original.payload.layout.format
            && original.payload.layout.format->authority == GraphicsFormatAuthority::Vendor
            && original.payload.layout.format->code == static_cast<std::uint64_t>(GoPxLSdk::MessageType::UNIFORM_SURFACE)
            && original.payload.layout.format->vendorAuthority == "LMI.GoPxL.GDP.MessageType");
        const auto channels = graphicsChannelLayout(original.payload.layout);
        assert(channels.problem == nullptr && channels.channels.size() == 2U);
        assert(channels.channels[0].role == GraphicsChannelRole::CoordinateC);
        assert(channels.channels[0].type == GraphicsSampleType::Signed && channels.channels[0].bits == 16U);
        assert(channels.channels[1].role == GraphicsChannelRole::Intensity);
        assert(channels.channels[1].type == GraphicsSampleType::Unsigned && channels.channels[1].bits == 16U);
        assert(channels.channels[0].position && channels.channels[0].position->part == 0U);
        assert(channels.channels[0].position->rowStepBits == 32);
        assert(channels.channels[1].position && channels.channels[1].position->part == 1U);
        assert(channels.channels[1].position->rowStepBits == 32);
        assert(original.payload.partBytes.size() == 2U);
        assert(original.payload.partBytes[0].size() == 2U * sizeof(k16s));
        assert(original.payload.partBytes[1].size() == 2U * sizeof(k16u));
        const k16s storedRange[] = {3, 5};
        const k16u storedIntensity[] = {20, 40};
        assert(std::memcmp(original.payload.partBytes[0].data(), storedRange, sizeof(storedRange)) == 0);
        assert(std::memcmp(original.payload.partBytes[1].data(), storedIntensity, sizeof(storedIntensity)) == 0);
        const RangeFrame& fields = range.payload;
        assert(fields.z.samples.componentId == original.descriptor.id && fields.z.samples.channel == 0U);
        assert(fields.intensity.samples.componentId == original.descriptor.id && fields.intensity.samples.channel == 1U);
        assert(fields.z.scale == 2.0 && fields.z.offset == 1.0);
        assert(fields.z.invalidValue && *fields.z.invalidValue == -32768.0);
        assert(fields.intensity.scale == 1.0 && fields.intensity.offset == 0.0);
        assert(!fields.intensity.invalidValue);
        expectRange(fields, 2, 1, RangeFrameXYCoordinateMode::UniformPhysical, 1.0, 1.0, 0.0, 0.0);
        expectStored(*converted, fields.z.samples, 2, 1, {3.0, 5.0}, "range stored Z");
        expectPhysical(*converted, fields.z, 2, 1, {7.0, 11.0}, "range physical Z");
        expectStored(*converted, fields.intensity.samples, 2, 1, {20.0, 40.0}, "range stored intensity");
        expectPhysical(*converted, fields.intensity, 2, 1, {20.0, 40.0}, "range physical intensity");
        assert(range.descriptor.derivedFromSources.empty());
        assert(storage.requestedBytes == 8U && storage.usedBytes == 8U);
    }
}

/** A frame built on reserved fixed memory keeps its original samples in place. */
static void verifyFixedBufferNoCopy()
{
    const k16s samples[] = {3, 5};
    GraphicsFrameBuilder builder;
    const std::size_t bytes = sizeof(samples);
    auto* const buffer = builder.reserve(bytes);
    assert(buffer != nullptr);
    std::memcpy(buffer, samples, bytes);
    GraphicsSampleComponentLayout layout;
    layout.format = GraphicsFormatIdentity{GraphicsFormatAuthority::Vendor,
        static_cast<std::uint64_t>(GoPxLSdk::MessageType::UNIFORM_SURFACE), std::nullopt,
        "LMI.GoPxL.GDP.MessageType"};
    GraphicsSamplePartLayout part;
    part.kind = GraphicsSampleStorageKind::Raster;
    part.extent = GraphicsSampleExtent{2U, 1U};
    part.raster = GraphicsRasterLayout{GraphicsSampleRowBoundary::LinePadded, 32U};
    part.byteOrder = GraphicsSampleByteOrder::LittleEndian;
    layout.parts.push_back(part);
    GraphicsChannel channel;
    channel.role = GraphicsChannelRole::CoordinateC;
    channel.type = GraphicsSampleType::Signed;
    channel.bits = 16U;
    GraphicsSamplePosition position;
    position.part = 0U;
    position.firstBit = 0U;
    position.groupStepBits = 16U;
    position.rowStepBits = 32;
    position.wordBits = 16U;
    position.byteOrder = GraphicsSampleByteOrder::LittleEndian;
    position.bitOrder = GraphicsSampleBitOrder::LeastSignificantFirst;
    channel.position = position;
    layout.channels.push_back(channel);
    auto original = builder.addSourceComponent("gdp-original-0", layout,
        std::vector<GraphicsSamplePartSource>{{buffer, bytes}}, "GDP range source", "primary");
    auto range = builder.addRange("range", 2, 1);
    range->lengthUnit = GraphicsLengthUnit::Millimeter;
    range->z.samples = original.channel(0);
    range->z.scale = 2.0;
    range->z.offset = 1.0;
    range->z.invalidValue = -32768.0;
    range->xyCoordinateMode = RangeFrameXYCoordinateMode::PixelGrid;
    auto published = builder.publish();
    assert(published);
    const GraphicsFrame& frame = published.value();
    assert(frame.sourceComponents().front().payload.partBytes.front().data() == buffer);
    const auto view = frame.read(frame.ranges().front().payload.z.samples).view<std::int16_t>();
    assert(view && view->data == reinterpret_cast<const std::int16_t*>(buffer));
    expectPhysical(frame, frame.ranges().front().payload.z, 2, 1, {7.0, 11.0}, "fixed buffer physical Z");
}

int main(int argc, char** argv)
{
    // Builds the kApi type and allocator assembly the synthetic message arrays need.
    gocator::GocatorSdkRuntime::ensureInitialized();
    verifySourceLayout();
    verifyFixedBufferNoCopy();
    if (argc == 2 && std::strcmp(argv[1], "--source-layout") == 0) return 0;
    GoPxLSdk::GoDataSet empty;
    GocatorDataSetGraphicsFrameAdapter adapter;
    GraphicsLocalFrameContextSource localSource;

    assert(!convertFrame(adapter, empty, localSource).has_value());
    GocatorRangeRejection rejection;
    assert(!convertFrameWithRejection(adapter, empty, localSource, rejection).has_value());
    assert(rejection.reason == RangeReason::MissingRange);

    // The SDK does not distinguish pixel units from mm for these getters. Store
    // what it returned on both resources without changing any pixel or asserting a grid.
    for (const bool spatialFacts : {false, true}) {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        const std::vector<k8u> pixels{3, 44, 155, 222};
        GoGdpMsgTests::setImage(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8, pixels);
        if (spatialFacts) GoGdpMsgTests::setImageSpatialFacts(*image,
            {0.020000000000000004, 0.125}, {-1.75, 0.0}, true, false, true);
        dataSet.Add(image);
        const auto frame = convertFrame(adapter, dataSet, localSource);
        assert(frame && frame->images().size() == 1U && frame->sourceComponents().size() == 1U);
        const auto& original = frame->sourceComponents().front();
        const auto& shown = frame->images().front();
        assert(!shown.payload.physicalGrid && shown.payload.physicalGridReferenceId.empty());
        assert(original.payload.partBytes.front().size() == pixels.size());
        assert(std::memcmp(original.payload.partBytes.front().data(), pixels.data(), pixels.size()) == 0);
        expectStored(*frame, shown.payload.channels[0], 2, 2, {3.0, 44.0, 155.0, 222.0}, "spatial facts image");
        const auto checkFacts = [&](const GraphicsCaptureInfo* capture) {
            const auto& attrs = capture->attributes;
            const auto flag = [&](const char* name, bool expected) {
                const auto* value = attrs.find(name);
                assert(value && value->type == GraphicsAttributeType::Boolean && value->integer == expected);
            };
            const auto real = [&](const char* name, double expected) {
                const auto* value = attrs.find(name);
                if (!spatialFacts) assert(!value);
                else assert(value && value->type == GraphicsAttributeType::Real && value->real == expected && value->unit.empty());
            };
            flag("gocator.imageFlippedX", spatialFacts);
            flag("gocator.imageFlippedY", false);
            flag("gocator.imageColumnBased", spatialFacts);
            flag("gocator.imageHasTransform", spatialFacts);
            const auto* space = attrs.find("gocator.imageSpaceType");
            assert(space && space->type == GraphicsAttributeType::Integer && space->integer == (spatialFacts ? 2 : 0));
            real("gocator.imageResolutionX", 0.020000000000000004);
            real("gocator.imageResolutionY", 0.125);
            real("gocator.imageOffsetX", -1.75);
            real("gocator.imageOffsetY", 0.0);
            real("gocator.imageTransformXX", 1.0);
            real("gocator.imageTransformXT", 17.125);
            real("gocator.imageTransformYT", -3.75);
            real("gocator.imageTransformZZ", 1.0);
            assert(!capture->pose && !capture->camera.calibration);
        };
        checkFacts(&original.descriptor.capture);
        checkFacts(&shown.descriptor.capture);
#if defined(GOCATOR_TEST_FRAME_RECORD)
        // The canonical frame record carries metadata and references the same samples.
        struct Storage final : GraphicsSampleLocator, GraphicsSampleProvider {
            GraphicsSpan<std::uint8_t> bytes;
            GraphicsResult<GraphicsStoragePlace> locate(const void* data, std::size_t size,
                std::size_t) const noexcept override {
                if (data != bytes.data() || size != bytes.size()) return GraphicsFrameError::InvalidInput;
                return GraphicsStoragePlace{};
            }
            GraphicsResult<GraphicsSpan<std::uint8_t>> samples(const GraphicsStoragePlace& place,
                std::uint64_t size, std::size_t) const noexcept override {
                if (place.storage || place.offset || size != bytes.size()) return GraphicsFrameError::InvalidInput;
                return bytes;
            }
        } storage;
        storage.bytes = original.payload.partBytes.front();
        std::vector<std::uint8_t> record;
        assert(writeGraphicsFrameRecord(*frame, storage, record));
        auto restored = readGraphicsFrameRecord(record.data(), record.size(), storage, GraphicsFrameContext::local());
        assert(restored && restored.value().sourceComponents().size() == 1U && restored.value().images().size() == 1U);
        checkFacts(&restored.value().sourceComponents().front().descriptor.capture);
        checkFacts(&restored.value().images().front().descriptor.capture);
        assert(!restored.value().images().front().payload.physicalGrid);
        expectStored(restored.value(), restored.value().images().front().payload.channels[0], 2, 2,
            {3.0, 44.0, 155.0, 222.0}, "spatial facts frame record");
        assert(restored.value().sourceComponents().front().payload.partBytes.front().data() == storage.bytes.data());
#endif
    }

    // An empty dataset yields no parts; the SDK caller reports that as one failed frame.

    {
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(42));
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{0, 64, 128, 255});
        dataSet.Add(image);
        const auto converted = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(converted && converted->images().size() == 1U && converted->ranges().empty());
        const auto& result = converted->images().front().payload;
        assert(result.isValid());
        assert(result.width == 2 && result.height == 2);
        assert(converted->sourceComponents().size() == 1U);
        const auto& original = converted->sourceComponents().front();
        assert(original.payload.partBytes.size() == 1U);
        assert(original.payload.partBytes.front().size() == 4U);
        assert(converted->images().front().descriptor.derivedFromSources.empty());
        const auto view = converted->read(result.channels[0]).view<std::uint8_t>();
        assert(view && view->data == original.payload.partBytes.front().data());
        expectStored(*converted, result.channels[0], 2, 2, {0.0, 64.0, 128.0, 255.0}, "Mono8 stored");
        assert(converted->metadata().frameId == "42");
        // Both kinds are always requested now, so an image-only dataset counts the missing range.
        assert(rejection.reason == RangeReason::MissingRange);
        assert(rejection.frameRetained && rejection.imageRetained && !rejection.rangeRetained);
    }

    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 1, GoPxLSdk::GoGdpPixelFormat::Mono16,
            std::vector<k16u>{256, 4096});
        GoGdpMsgTests::setDataSetId(*image, 9U);
        dataSet.Add(image);
        const auto converted = convertFrame(adapter, dataSet, storage);
        assert(converted && converted->images().size() == 1U);
        assert(storage.calls == 1U && storage.reserveCalls == 1U
            && storage.requestedBytes == 4U && storage.usedBytes == 4U);
        const auto& result = converted->images().front().payload;
        assert(result.channels[0]);
        const auto view = converted->read(result.channels[0]).view<std::uint16_t>();
        assert(view);
        const auto* const samples = reinterpret_cast<const std::byte*>(view->data);
        assert(samples >= storage.lastBackingBase && samples < storage.lastBackingBase + storage.usedBytes);
        expectStored(*converted, result.channels[0], 2, 1, {256.0, 4096.0}, "Mono16 stored");
        assert(converted->metadata().frameId == "9");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::BayerGR10,
            std::vector<k16u>{0, 64, 128, 1023});
        dataSet.Add(image);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted && converted->images().size() == 1U);
        const auto& result = converted->images().front().payload;
        assert(result.channels[0]);
        const auto layout = graphicsChannelLayout(converted->sourceComponents().front().payload.layout);
        assert(layout.problem == nullptr && layout.channels.size() == 1U);
        assert(layout.channels[0].role == GraphicsChannelRole::Mosaic && layout.channels[0].bits == 10U);
        expectStored(*converted, result.channels[0], 2, 2, {0.0, 64.0, 128.0, 1023.0}, "BayerGR10 stored");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 1, GoPxLSdk::GoGdpPixelFormat::Mono12p,
            2U, 3U, std::vector<k8u>{0x23, 0xC1, 0xAB});
        dataSet.Add(image);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted && converted->images().size() == 1U);
        const auto& result = converted->images().front().payload;
        assert(result.channels[0]);
        const auto layout = graphicsChannelLayout(converted->sourceComponents().front().payload.layout);
        assert(layout.problem == nullptr && layout.channels.size() == 1U && layout.channels[0].bits == 12U);
        expectStored(*converted, result.channels[0], 2, 1, {291.0, 2748.0}, "Mono12p stored");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 1, GoPxLSdk::GoGdpPixelFormat::Mono12Packed,
            2U, 3U, std::vector<k8u>{0x23, 0xC1, 0xAB});
        dataSet.Add(image);
        // The packed formats of GigE Vision put two samples into three bytes, unlike the "p" formats.
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted && converted->images().size() == 1U);
        const auto& source = converted->sourceComponents().front().payload;
        assert(converted->images().front().payload.channels[0].componentId
            == converted->sourceComponents().front().descriptor.id);
        assert(source.partBytes.front().size() == 3U);
        expectStored(*converted, converted->images().front().payload.channels[0], 2, 1,
            {561.0, 2748.0}, "Mono12Packed stored");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            1U, 3U, std::vector<k8u>{1, 2, 0, 3, 4, 0});
        dataSet.Add(image);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted && converted->images().size() == 1U);
        const auto& source = converted->sourceComponents().front().payload;
        assert(source.partBytes.size() == 1U && source.partBytes.front().size() == 6U);
        const auto& part = source.layout.parts.front();
        assert(part.raster && part.raster->rowStrideBits == 3U * 8U);
        const std::uint8_t expected[] = {1, 2, 0, 3, 4, 0};
        assert(std::memcmp(source.partBytes.front().data(), expected, sizeof(expected)) == 0);
        const auto& result = converted->images().front().payload;
        expectStored(*converted, result.channels[0], 2, 2, {1.0, 2.0, 3.0, 4.0}, "padded Mono8 stored");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            2U, 1U, std::vector<k8u>{255});
        dataSet.Add(image);
        // A pixel size that disagrees with the format is counted, and the pixel is still published.
        GocatorImageRejection evidence;
        GocatorFrameAnomalies anomalies;
        const auto converted = convertFrameWithRejection(adapter,
            dataSet, localSource, rejection, &evidence, nullptr, &anomalies);
        assert(converted && converted->images().size() == 1U);
        const auto& imageResult = converted->images().front().payload;
        expectStored(*converted, imageResult.channels[0], 1, 1, {255.0}, "pixel-size mismatch stored");
        assert(evidence.reason == ImageReason::InvalidStride && evidence.imageRetained);
        assert(anomalies.imageCount == 1U && anomalies.rangeCount == 1U
            && anomalies.ranges[0].reason == RangeReason::MissingRange);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 3, 1, GoPxLSdk::GoGdpPixelFormat::YCbCr422_8,
            2U, 6U, std::vector<k8u>{1, 2, 3, 4, 5, 6});
        dataSet.Add(image);
        // An odd-width 4:2:2 image has no complete typed view; preserve its original bytes.
        GocatorImageRejection evidence;
        const auto converted = convertFrameWithRejection(adapter,
            dataSet, localSource, rejection, &evidence);
        assert(converted && converted->images().empty() && converted->sourceComponents().size() == 1U);
        const auto& original = converted->sourceComponents().front().payload;
        assert(original.partBytes.front().size() == 6U);
        const std::uint8_t expected[] = {1, 2, 3, 4, 5, 6};
        assert(std::memcmp(original.partBytes.front().data(), expected, sizeof(expected)) == 0);
        assert(evidence.reason == ImageReason::OddWidth && evidence.frameRetained && !evidence.imageRetained);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Null_Format,
            std::vector<k8u>{1});
        dataSet.Add(image);
        // Null_Format reports no original numeric format identity.
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted && converted->images().empty() && converted->sourceComponents().size() == 1U);
        const auto& original = converted->sourceComponents().front().payload;
        assert(!original.layout.format && original.partBytes.front().size() == 1U);
        assert(original.partBytes.front()[0] == 1U);
    }

    // Image + uniform surface in one managed builder transaction: both original components fit one
    // planned frame allocation and keep their samples in place.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(7));
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{255});
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0},
            {1}, {});
        dataSet.Add(surface);
        const auto converted = convertFrameWithRejection(adapter, dataSet, storage, rejection);
        assert(converted && converted->images().size() == 1U && converted->ranges().size() == 1U);
        assert(converted->metadata().frameId == "7");
        assert(converted->ranges().front().descriptor.groupId == "primary");
        assert(converted->images().front().descriptor.groupId == "primary");
        assert(converted->sourceComponents().size() == 2U);
        assert(converted->ranges().front().descriptor.derivedFromSources.empty());
        const auto& rangeSource = converted->sourceComponents().front();
        assert(rangeSource.descriptor.id == "gdp-original-2");
        assert(rangeSource.payload.partBytes.size() == 1U);
        assert(rangeSource.payload.partBytes.front().size() == sizeof(k16s));
        k16s nativeWord = 0;
        std::memcpy(&nativeWord, rangeSource.payload.partBytes.front().data(), sizeof(nativeWord));
        assert(nativeWord == 1);
        const RangeFrame& range = converted->ranges().front().payload;
        assert(range.z.samples.componentId == rangeSource.descriptor.id);
        expectStored(*converted, range.z.samples, 1, 1, {1.0}, "image+range stored Z");
        expectPhysical(*converted, range.z, 1, 1, {1.0}, "image+range physical Z");
        const auto rangeView = converted->read(range.z.samples).view<std::int16_t>();
        assert(rangeView && rangeView->data
            == reinterpret_cast<const std::int16_t*>(rangeSource.payload.partBytes.front().data()));
        assert(converted->images().front().descriptor.registration == GraphicsImageRegistration::Unregistered);
        assert(storage.calls == 1U && storage.reserveCalls == 1U);
        assert(storage.usedBytes == storage.requestedBytes);
        const auto& imageSource = converted->sourceComponents()[1U];
        assert(imageSource.descriptor.id == "gdp-original-1");
        assert(converted->images().front().payload.channels[0].componentId == imageSource.descriptor.id);
        assert(imageSource.payload.partBytes.front().allocation().get()
            == rangeSource.payload.partBytes.front().allocation().get());
        assert(imageSource.payload.partBytes.front().allocation()->state() == GraphicsAllocationState::Published);
        assert(rangeSource.payload.partBytes.front().allocation()->state() == GraphicsAllocationState::Published);
        expectStored(*converted, converted->images().front().payload.channels[0], 1, 1, {255.0}, "image+range stored pixel");
        assert(rejection.reason == RangeReason::None && rejection.rangeRetained && rejection.imageRetained);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{255});
        dataSet.Add(image);
        GocatorImageRejection imageRejection;
        const auto converted = convertFrameWithRejection(adapter,
            dataSet, localSource, rejection, &imageRejection);
        assert(converted && converted->images().size() == 1U && converted->ranges().empty());
        assert(rejection.reason == RangeReason::MissingRange);
        assert(rejection.frameRetained && rejection.imageRetained && !rejection.rangeRetained);
        assert(imageRejection.reason == ImageReason::None && imageRejection.imageRetained);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 1, GoPxLSdk::GoGdpPixelFormat::Mono12Packed,
            2U, 3U, std::vector<k8u>{0x23, 0xC1, 0xAB});
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0},
            {1}, {});
        dataSet.Add(surface);
        const auto converted = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(converted && converted->images().size() == 1U && converted->ranges().size() == 1U);
        const auto& imageChannel = converted->images().front().payload.channels[0];
        bool imageSourceFound = false;
        for (const auto& source : converted->sourceComponents())
            if (source.descriptor.id == imageChannel.componentId) imageSourceFound = true;
        assert(imageSourceFound);
        assert(rejection.reason == RangeReason::None && rejection.rangeRetained);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Null_Format,
            std::vector<k8u>{1});
        dataSet.Add(image);
        GocatorImageRejection imageRejection;
        const auto converted = convertFrameWithRejection(adapter,
            dataSet, localSource, rejection, &imageRejection);
        assert(converted && converted->images().empty() && converted->ranges().empty()
            && converted->sourceComponents().size() == 1U);
        assert(rejection.reason == RangeReason::MissingRange && rejection.frameRetained);
        assert(imageRejection.reason == ImageReason::UnsupportedFormat
            && imageRejection.frameRetained && !imageRejection.imageRetained);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            1, 1, {10, 20});
        dataSet.Add(image);
        GocatorImageRejection evidence;
        // A narrow source stride cannot describe its rows; the original bytes stay as they are.
        const auto frame = convertFrameWithRejection(adapter, dataSet, localSource, rejection, &evidence);
        assert(frame && frame->images().empty() && frame->sourceComponents().size() == 1U);
        const auto& original = frame->sourceComponents().front().payload;
        assert(original.partBytes.front().size() == 2U);
        const std::uint8_t expected[] = {10, 20};
        assert(std::memcmp(original.partBytes.front().data(), expected, sizeof(expected)) == 0);
        assert(evidence.reason == ImageReason::StrideBelowMinimum && !evidence.imageRetained);
        assert(evidence.reportedStride == 1U && evidence.minimumRowBytes == 2U);
        assert(evidence.readableBytes == 2U && evidence.requiredBytes == 4U);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            1, 3, {10, 20, 0, 30, 40, 0});
        GoGdpMsgTests::setImageHeight(*image, 1);
        dataSet.Add(image);
        TrackedContextSource storage;
        const auto frame = convertFrame(adapter, dataSet, storage);
        assert(frame && frame->images().size() == 1U);
        assert(frame->sourceComponents().front().payload.partBytes.front().size() == 6U);
        expectStored(*frame, frame->images().front().payload.channels[0], 2, 1, {10.0, 20.0}, "declared height row");
        assert(storage.calls == 1U && storage.requestedBytes == 6U && storage.usedBytes == 6U);
    }

    // NoReadyCredit and ClassRefused drop image-only frames before any allocation.
    for (const auto err : {GraphicsFrameError::NoReadyCredit, GraphicsFrameError::ClassRefused,
                           GraphicsFrameError::ClassNotPrepared}) {
        TrackedContextSource refusing;
        refusing.nextError = err;
        GoPxLSdk::GoDataSet dataSet;
        for (int index = 0; index < 2; ++index) {
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
                std::vector<k8u>{255});
            dataSet.Add(image);
        }
        GocatorImageRejection imageRejection;
        GraphicsFrameError storageError = GraphicsFrameError::NoError;
        assert(!convertFrameWithRejection(adapter,
            dataSet, refusing, rejection, &imageRejection, &storageError).has_value());
        assert(refusing.calls == 1U && refusing.reserveCalls == 0U);
        assert(storageError == err);
        assert(imageRejection.reason == ImageReason::StorageRefused);
        assert(refusing.liveAllocations() == 0U);
    }

    {
        TrackedContextSource refusing;
        refusing.nextError = GraphicsFrameError::ClassRefused;
        GoPxLSdk::GoDataSet dataSet;
        for (int index = 0; index < 2; ++index) {
            auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
            GoGdpMsgTests::setUniformSurface(*surface, 1, 1,
                {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1}, {});
            dataSet.Add(surface);
        }
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{255});
        dataSet.Add(image);
        GraphicsFrameError storageError = GraphicsFrameError::NoError;
        assert(!convertFrameWithRejection(adapter,
            dataSet, refusing, rejection, nullptr, &storageError).has_value());
        assert(refusing.calls == 1U && refusing.reserveCalls == 0U);
        assert(storageError == GraphicsFrameError::ClassRefused);
        assert(rejection.reason == RangeReason::StorageRefused);
        assert(refusing.liveAllocations() == 0U);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2}, {});
        GoGdpMsgTests::setSurfaceWidth(*surface, 3);
        dataSet.Add(surface);
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{255});
        dataSet.Add(image);
        TrackedContextSource storage;
        // A short range does not drop the frame: both parts publish and the shortfall is counted.
        const auto converted = convertFrameWithRejection(adapter, dataSet, storage, rejection);
        assert(converted && converted->images().size() == 1U && converted->ranges().size() == 1U);
        assert(rejection.reason == RangeReason::TruncatedData);
        assert(storage.calls == 1U && storage.usedBytes == storage.requestedBytes);
        const auto& range = converted->ranges().front().payload;
        expectStored(*converted, range.z.samples, 3, 1, {1.0, 2.0, std::nullopt}, "truncated range stored");
        expectPhysical(*converted, range.z, 3, 1, {1.0, 2.0, std::nullopt}, "truncated range physical");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto shortSurface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        auto validSurface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        for (const auto& surface : {shortSurface, validSurface}) {
            GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
                {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2}, {});
        }
        GoGdpMsgTests::setSurfaceWidth(*shortSurface, 3);
        dataSet.Add(shortSurface);
        dataSet.Add(validSurface);
        const auto converted = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(converted && converted->ranges().size() == 2U);
        assert(rejection.reason == RangeReason::TruncatedData);
        assert(rejection.partCount == 2U && rejection.part == 0U);
        assert(rejection.width == 3U && rejection.height == 1U);
        assert(rejection.rangeRetained);
    }

    // Synthetic uniform surface with a stamp, auxiliary intensity, null sensor
    // codes and calibration. The adapter keeps stored 16-bit samples and double calibration.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(42));
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 3, 2,
            {0.5, 0.25, 2.0}, {10.0, 20.0, -1.0},
            {1, 2, kNullSample, 4, kNullSample, 6},
            {10, 20, 30, 40, 50, 60});
        dataSet.Add(surface);
        const auto converted = convertFrame(adapter, dataSet, storage);
        assert(converted.has_value());
        expectCalibratedSurface(*converted);
        assert(storage.calls == 1U && storage.reserveCalls == 1U && storage.usedBytes == storage.requestedBytes);
        const auto& source = converted->sourceComponents().front().payload;
        const auto* const samples = reinterpret_cast<const std::byte*>(source.partBytes.front().data());
        assert(samples >= storage.lastBackingBase && samples < storage.lastBackingBase + storage.usedBytes);
    }

    // Malformed selected messages across all four codecs are fitted and published after one
    // beginFrame; a message with no sample array at all has no data and publishes nothing.
    {
        TrackedContextSource storage;
        std::size_t expectedCalls = 0U;
        {
            GoPxLSdk::GoDataSet dataSet;
            auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
            GoGdpMsgTests::setUniformSurface(*surface, 2, 2,
                {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2, 3, 4}, {});
            GoGdpMsgTests::setSurfaceWidth(*surface, 1);
            dataSet.Add(surface);
            const auto frame = convertFrameWithRejection(adapter, dataSet, storage, rejection);
            assert(frame && frame->ranges().size() == 1U);
            assert(rejection.reason == RangeReason::InvalidLayout);
            assert(frame->ranges().front().payload.width == 1);
            expectStored(*frame, frame->ranges().front().payload.z.samples, 1, 2,
                {1.0, 3.0}, "narrowed surface stored Z");
            expectPhysical(*frame, frame->ranges().front().payload.z, 1, 2,
                {1.0, 3.0}, "narrowed surface physical Z");
            ++expectedCalls;
        }
        {
            GoPxLSdk::GoDataSet dataSet;
            auto cloud = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
            GoGdpMsgTests::setSurfacePointCloud(*cloud, 2, 1,
                {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {{1, 2, 3}, {4, 5, 6}});
            GoGdpMsgTests::setSurfacePointCloudWidth(*cloud, 3);
            dataSet.Add(cloud);
            const auto frame = convertFrameWithRejection(adapter, dataSet, storage, rejection);
            assert(frame && frame->ranges().size() == 1U);
            assert(rejection.reason == RangeReason::TruncatedData);
            const RangeFrame& range = frame->ranges().front().payload;
            expectStored(*frame, range.x.samples, 3, 1, {1.0, 4.0, std::nullopt}, "cloud stored X");
            expectStored(*frame, range.y.samples, 3, 1, {2.0, 5.0, std::nullopt}, "cloud stored Y");
            expectStored(*frame, range.z.samples, 3, 1, {3.0, 6.0, std::nullopt}, "cloud stored Z");
            expectPhysical(*frame, range.x, 3, 1, {1.0, 4.0, std::nullopt}, "cloud physical X");
            expectPhysical(*frame, range.z, 3, 1, {3.0, 6.0, std::nullopt}, "cloud physical Z");
            ++expectedCalls;
        }
        {
            GoPxLSdk::GoDataSet dataSet;
            auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
            GoGdpMsgTests::setUniformProfile(*profile, 2,
                {1.0, 0.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2});
            GoGdpMsgTests::setUniformProfileWidth(*profile, 4);
            dataSet.Add(profile);
            const auto frame = convertFrameWithRejection(adapter, dataSet, storage, rejection);
            assert(frame && frame->ranges().size() == 1U);
            assert(rejection.reason == RangeReason::TruncatedData);
            assert(frame->ranges().front().payload.width == 4);
            expectStored(*frame, frame->ranges().front().payload.z.samples, 4, 1,
                {1.0, 2.0, std::nullopt, std::nullopt}, "short profile stored Z");
            expectPhysical(*frame, frame->ranges().front().payload.z, 4, 1,
                {1.0, 2.0, std::nullopt, std::nullopt}, "short profile physical Z");
            ++expectedCalls;
        }
        {
            GoPxLSdk::GoDataSet dataSet;
            auto profile = std::make_shared<GoPxLSdk::GoGdpProfilePointCloud>();
            GoGdpMsgTests::setProfilePointCloud(*profile, 2,
                {1.0, 0.0, 1.0}, {0.0, 0.0, 0.0}, {{1, 2}, {3, 4}});
            GoGdpMsgTests::setProfilePointCloudWidth(*profile, 4);
            dataSet.Add(profile);
            const auto frame = convertFrameWithRejection(adapter, dataSet, storage, rejection);
            assert(frame && frame->ranges().size() == 1U);
            assert(rejection.reason == RangeReason::TruncatedData);
            const RangeFrame& range = frame->ranges().front().payload;
            expectStored(*frame, range.x.samples, 4, 1, {1.0, 3.0, std::nullopt, std::nullopt}, "short cloud X");
            expectStored(*frame, range.z.samples, 4, 1, {2.0, 4.0, std::nullopt, std::nullopt}, "short cloud Z");
            expectPhysical(*frame, range.y, 4, 1, {0.0, 0.0, 0.0, 0.0}, "short cloud Y");
            assert(frame->ranges().front().descriptor.derivedFromSources.size() == 1U);
            ++expectedCalls;
        }
        {
            GoPxLSdk::GoDataSet dataSet;
            dataSet.Add(std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>());
            assert(!convertFrameWithRejection(adapter, dataSet, storage, rejection));
            assert(rejection.reason == RangeReason::InvalidDimensions);
        }
        assert(storage.calls == expectedCalls);
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 2,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2}, {10, 20, 30, 40}, 2, 2);
        dataSet.Add(surface);
        // A differently sized intensity grid keeps the range grid and reads its first column.
        const auto frame = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(frame && frame->ranges().size() == 1U);
        assert(rejection.reason == RangeReason::InvalidLayout);
        const RangeFrame& range = frame->ranges().front().payload;
        expectStored(*frame, range.intensity.samples, 1, 2, {10.0, 30.0}, "fitted intensity stored");
        expectPhysical(*frame, range.intensity, 1, 2, {10.0, 30.0}, "fitted intensity physical");
    }

    {
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(42));
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 3, 2,
            {0.5, 0.25, 2.0}, {10.0, 20.0, -1.0},
            {1, 2, kNullSample, 4, kNullSample, 6},
            {10, 20, 30, 40, 50, 60});
        dataSet.Add(surface);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted.has_value());
        expectCalibratedSurface(*converted);
    }

    // Calibration keeps double precision rather than converting stored codes through float.
    {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
            {0.1, 0.2, 0.3}, {100.1, 200.2, 300.3}, {1, 3}, {});
        dataSet.Add(surface);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted.has_value());
        const RangeFrame& range = converted->ranges().front().payload;
        expectPhysical(*converted, range.z, 2, 1,
            {1.0 * 0.3 + 300.3, 3.0 * 0.3 + 300.3}, "double precision physical Z");
    }

    // A calibrated point requires all of its reported spatial coordinates. A valid
    // Z code at a null X/Y stays independently readable, but is not a measured point.
    // A real zero height is a valid result. Intensity stays an independent field.
    for (const bool mixed : {true, false}) {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
        const std::vector<kPoint3d16s> points{
            {1, 2, 4}, {mixed ? kNullSample : k16s{2}, 3, 6},
            {3, mixed ? kNullSample : k16s{4}, 8}, {4, 5, 0}, {5, 6, kNullSample}};
        GoGdpMsgTests::setSurfacePointCloud(*surface, 5, 1, {1., 1., 0.25}, {0., 0., 0.},
            points, {10, 20, 30, 40, 50});
        dataSet.Add(surface);
        const auto frame = convertFrame(adapter, dataSet, storage);
        assert(frame && frame->ranges().size() == 1U);
        const auto& resource = frame->ranges().front();
        const auto& range = resource.payload;
        assert(static_cast<bool>(range.z.validity) == mixed);
        const auto& original = frame->sourceComponents().front().payload.partBytes.front();
        assert(original.sizeBytes() == points.size() * sizeof(kPoint3d16s));
        assert(std::memcmp(original.data(), points.data(), original.sizeBytes()) == 0);
        expectStored(*frame, range.z.samples, 5, 1, {4., 6., 8., 0., -32768.}, "tuple original Z");
        const Expected valid = mixed ? Expected{1., std::nullopt, std::nullopt, 0., std::nullopt}
                                     : Expected{1., 1.5, 2., 0., std::nullopt};
        expectPhysical(*frame, range.z, 5, 1, valid, "calibrated whole-point Z");
        expectPhysical(*frame, range.intensity, 5, 1, {10., 20., 30., 40., 50.}, "independent tuple intensity");
        const auto height = rangeHeightView(*frame, resource.descriptor.id);
        assert(height && !height->physicalGrid());
        const auto reader = height->read();
        assert(reader && reader.value(1, 0) == 6. && reader.value(2, 0) == 8.);
        assert(reader.physical(1, 0) == valid[1] && reader.physical(2, 0) == valid[2]);
        assert(reader.physical(3, 0) == 0. && !reader.physical(4, 0));
        if (mixed) expectStored(*frame, range.z.validity, 5, 1, {1., 0., 0., 1., 0.}, "tuple mask");
#if defined(GOCATOR_TEST_RANGE_CONSUMERS)
        const GraphicsRangeHandle handle(*frame, resource);
        const GraphicsRangeReader rangeReader(handle);
        const GraphicsCpu::RectangleRoi roi{2., 0., 5., 1., 0.};
        const auto histogram = GraphicsCpu::histogramRectangle(rangeReader, RangeFrameChannel::Range,
            GraphicsLengthUnit::Millimeter, roi);
        assert(histogram && histogram.value().statistics.total == 5U
            && histogram.value().statistics.count == (mixed ? 2U : 4U)
            && histogram.value().statistics.minimum == 0.
            && histogram.value().statistics.maximum == (mixed ? 1. : 2.)
            && histogram.value().statistics.mean == (mixed ? 0.5 : 1.125));
        const auto intensity = GraphicsCpu::histogramRectangle(rangeReader, RangeFrameChannel::Intensity,
            GraphicsLengthUnit::Millimeter, roi);
        assert(intensity && intensity.value().statistics.count == 5U);
        const auto points3d = GraphicsRangeGeometry::buildPointCloud(GraphicsFrameContext::local(), handle);
        assert(points3d && points3d.value()->pointCount == (mixed ? 2U : 4U));
#endif
    }

    // Surface point cloud keeps per-axis calibration and null codes on the field channels.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(7));
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
        GoGdpMsgTests::setSurfacePointCloud(*surface, 2, 1,
            {0.5, 0.25, 2.0}, {10.0, 20.0, -1.0},
            {{2, 3, 4}, {kNullSample, 1, 2}},
            {7, 8});
        dataSet.Add(surface);
        const auto converted = convertFrame(adapter, dataSet, storage);
        assert(converted.has_value());
        const RangeFrame& frame = converted->ranges().front().payload;
        expectRange(frame, 2, 1, RangeFrameXYCoordinateMode::ExplicitXY, 1.0, 1.0, 0.0, 0.0);
        assert(frame.x.scale == 0.5 && frame.x.offset == 10.0);
        assert(frame.y.scale == 0.25 && frame.y.offset == 20.0);
        assert(frame.z.scale == 2.0 && frame.z.offset == -1.0);
        assert(frame.x.invalidValue && *frame.x.invalidValue == -32768.0
            && frame.y.invalidValue && *frame.y.invalidValue == -32768.0
            && frame.z.invalidValue && *frame.z.invalidValue == -32768.0);
        expectStored(*converted, frame.x.samples, 2, 1, {2.0, -32768.0}, "surface stored X");
        expectStored(*converted, frame.y.samples, 2, 1, {3.0, 1.0}, "surface stored Y");
        expectStored(*converted, frame.z.samples, 2, 1, {4.0, 2.0}, "surface stored Z");
        expectPhysical(*converted, frame.x, 2, 1, {11.0, std::nullopt}, "surface physical X");
        expectPhysical(*converted, frame.y, 2, 1, {20.75, 20.25}, "surface physical Y");
        expectPhysical(*converted, frame.z, 2, 1, {7.0, std::nullopt}, "surface physical Z");
        expectStored(*converted, frame.intensity.samples, 2, 1, {7.0, 8.0}, "surface intensity stored");
        expectPhysical(*converted, frame.intensity, 2, 1, {7.0, 8.0}, "surface intensity physical");
        assert(frame.frameId == "7");
        assert(converted->ranges().front().descriptor.derivedFromSources.size() == 1U);
        assert(converted->ranges().front().descriptor.derivedFromSources.front().sourceComponentId == "gdp-original-1");
        assert(storage.calls == 1U && storage.usedBytes == storage.requestedBytes);
        assert(converted->sourceComponents().front().payload.layout.parts.size() == 2U);
        const auto sourceChannels = graphicsChannelLayout(
            converted->sourceComponents().front().payload.layout);
        assert(sourceChannels.problem == nullptr && sourceChannels.channels.size() == 4U);
        assert(sourceChannels.channels[0].role == GraphicsChannelRole::CoordinateA);
        assert(sourceChannels.channels[1].role == GraphicsChannelRole::CoordinateB);
        assert(sourceChannels.channels[2].role == GraphicsChannelRole::CoordinateC);
        assert(sourceChannels.channels[3].role == GraphicsChannelRole::Intensity);
    }

    // Profile point clouds map the first sample to X, the second to Z and compute Y as zero.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(77));
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfilePointCloud>();
        GoGdpMsgTests::setProfilePointCloud(*profile, 2,
            {2.0, 0.0, 0.5}, {10.0, 0.0, -1.0},
            {{1, 2}, {kNullSample, 3}},
            {5, 9});
        dataSet.Add(profile);
        const auto converted = convertFrame(adapter, dataSet, storage);
        assert(converted.has_value());
        const RangeFrame& frame = converted->ranges().front().payload;
        expectRange(frame, 2, 1, RangeFrameXYCoordinateMode::ExplicitXY, 1.0, 1.0, 0.0, 0.0);
        expectStored(*converted, frame.x.samples, 2, 1, {1.0, -32768.0}, "profile stored X");
        expectStored(*converted, frame.z.samples, 2, 1, {2.0, 3.0}, "profile stored Z");
        expectStored(*converted, frame.y.samples, 2, 1, {0.0, 0.0}, "profile computed Y");
        expectPhysical(*converted, frame.x, 2, 1, {12.0, std::nullopt}, "profile physical X");
        expectPhysical(*converted, frame.z, 2, 1, {0.0, std::nullopt}, "profile physical Z");
        expectPhysical(*converted, frame.y, 2, 1, {0.0, 0.0}, "profile physical Y");
        expectStored(*converted, frame.intensity.samples, 2, 1, {5.0, 9.0}, "profile intensity stored");
        expectPhysical(*converted, frame.intensity, 2, 1, {5.0, 9.0}, "profile intensity physical");
        assert(frame.intensityField.bitsPerSample == 8U);
        assert(frame.frameId == "77");
        assert(converted->ranges().front().descriptor.derivedFromSources.size() == 1U);
        assert(converted->ranges().front().descriptor.derivedFromSources.front().sourceComponentId
            == "gdp-original-1");
        assert(storage.calls == 1U && storage.usedBytes == storage.requestedBytes);
        const auto sourceChannels = graphicsChannelLayout(
            converted->sourceComponents().front().payload.layout);
        assert(sourceChannels.problem == nullptr && sourceChannels.channels.size() == 3U);
        assert(sourceChannels.channels[0].role == GraphicsChannelRole::CoordinateA);
        assert(sourceChannels.channels[1].role == GraphicsChannelRole::CoordinateC);
        assert(sourceChannels.channels[2].role == GraphicsChannelRole::Intensity);
    }

    // A short profile with a mixed-null delivered tuple needs a mask, but the
    // declared missing tail must stay invalid; it cannot borrow another row.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfilePointCloud>();
        GoGdpMsgTests::setProfilePointCloud(*profile, 2, {1., 0., 0.5}, {0., 0., -1.},
            {{1, 2}, {kNullSample, 3}}, {5, 9});
        GoGdpMsgTests::setProfilePointCloudWidth(*profile, 4);
        dataSet.Add(profile);
        const auto frame = convertFrame(adapter, dataSet, storage);
        assert(frame && frame->ranges().size() == 1U);
        const auto& resource = frame->ranges().front();
        const auto& range = resource.payload;
        expectStored(*frame, range.z.samples, 4, 1, {2., 3., std::nullopt, std::nullopt}, "short tuple original Z");
        expectStored(*frame, range.z.validity, 4, 1, {1., 0., 0., 0.}, "short tuple validity");
        expectPhysical(*frame, range.z, 4, 1, {0., std::nullopt, std::nullopt, std::nullopt}, "short profile whole-point Z");
        expectPhysical(*frame, range.intensity, 4, 1, {5., 9., std::nullopt, std::nullopt}, "short profile independent intensity");
        const auto height = rangeHeightView(*frame, resource.descriptor.id);
        assert(height && height->read().physical(0,0) == 0. && !height->read().physical(1,0));
#if defined(GOCATOR_TEST_RANGE_CONSUMERS)
        const GraphicsRangeHandle handle(*frame, resource);
        const GraphicsRangeReader rangeReader(handle);
        const GraphicsCpu::RectangleRoi roi{1.5, 0., 4., 1., 0.};
        const auto histogram = GraphicsCpu::histogramRectangle(rangeReader, RangeFrameChannel::Range,
            GraphicsLengthUnit::Millimeter, roi);
        assert(histogram && histogram.value().statistics.total == 4U
            && histogram.value().statistics.count == 1U && histogram.value().statistics.mean == 0.);
        const auto points3d = GraphicsRangeGeometry::buildPointCloud(GraphicsFrameContext::local(), handle);
        assert(points3d && points3d.value()->pointCount == 1U);
#endif
    }

    // Uniform profiles use a single row, eight-bit intensity and the dataset id
    // as the frame identity when the sensor sends no stamp.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
        GoGdpMsgTests::setDataSetId(*profile, 9U);
        GoGdpMsgTests::setUniformProfile(*profile, 3,
            {0.0, 0.0, 0.5}, {0.0, 0.0, -1.0},
            {5, kNullSample, 7},
            {1, 2, 3});
        dataSet.Add(profile);
        const auto converted = convertFrame(adapter, dataSet, storage);
        assert(converted.has_value());
        const RangeFrame& frame = converted->ranges().front().payload;
        expectRange(frame, 3, 1, RangeFrameXYCoordinateMode::PixelGrid, 1.0, 1.0, 0.0, 0.0);
        expectStored(*converted, frame.z.samples, 3, 1, {5.0, -32768.0, 7.0}, "profile uniform stored Z");
        expectPhysical(*converted, frame.z, 3, 1, {1.5, std::nullopt, 2.5}, "profile uniform physical Z");
        expectStored(*converted, frame.intensity.samples, 3, 1, {1.0, 2.0, 3.0}, "profile uniform stored intensity");
        expectPhysical(*converted, frame.intensity, 3, 1, {1.0, 2.0, 3.0}, "profile uniform physical intensity");
        assert(frame.intensityField.bitsPerSample == 8U);
        assert(frame.frameId == "9");
        assert(!converted->metadata().frameIndex); // The message has no stamp.
        assert(storage.calls == 1U && storage.usedBytes == storage.requestedBytes);
        const auto sourceChannels = graphicsChannelLayout(
            converted->sourceComponents().front().payload.layout);
        assert(sourceChannels.problem == nullptr && sourceChannels.channels.size() == 2U);
        assert(sourceChannels.channels[1].type == GraphicsSampleType::Unsigned
            && sourceChannels.channels[1].bits == 8U);
    }

    // Uniform X/Y are physical only with the distances of the message. A profile needs X alone,
    // a surface needs both.
    {
        GoPxLSdk::GoDataSet profileSet;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
        GoGdpMsgTests::setUniformProfile(*profile, 2, {0.25, 0.0, 0.5}, {10.0, 0.0, 0.0}, {1, 2});
        profileSet.Add(profile);
        const auto line = convertFrame(adapter, profileSet, localSource);
        assert(line.has_value());
        expectRange(line->ranges().front().payload, 2, 1,
            RangeFrameXYCoordinateMode::UniformPhysical, 0.25, 1.0, 10.0, 0.0);

        GoPxLSdk::GoDataSet surfaceSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1, {0.25, 0.0, 0.5}, {10.0, 20.0, 0.0}, {1, 2}, {});
        surfaceSet.Add(surface);
        const auto grid = convertFrame(adapter, surfaceSet, localSource);
        assert(grid.has_value());
        expectRange(grid->ranges().front().payload, 2, 1,
            RangeFrameXYCoordinateMode::PixelGrid, 1.0, 1.0, 0.0, 0.0);
    }

    // A distance of 0 would give every sample the same value. Without one of Z the heights stay codes; without one of X or
    // Y the points lie on the pixel grid.
    {
        const auto expectCodes = [&](GoPxLSdk::GoDataSet& dataSet, const char* const what) {
            const auto converted = convertFrame(adapter, dataSet, localSource);
            assert(converted.has_value());
            const RangeFrame& frame = converted->ranges().front().payload;
            assert(frame.xyCoordinateMode == RangeFrameXYCoordinateMode::PixelGrid && !frame.x && !frame.y);
            assert(frame.lengthUnit == GraphicsLengthUnit::Unspecified);
            assert(frame.rangeField.domain == MeasurementValueDomain::Native && frame.rangeField.unitSymbol.empty());
            expectPhysical(*converted, frame.z, 2, 1, {4.0, std::nullopt}, what);
        };
        GoPxLSdk::GoDataSet surfaceSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1, {0.25, 0.5, 0.0}, {10.0, 20.0, 30.0}, {4, kNullSample}, {});
        surfaceSet.Add(surface);
        expectCodes(surfaceSet, "uniform surface without a Z distance");

        GoPxLSdk::GoDataSet cloudSet;
        auto cloud = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
        GoGdpMsgTests::setSurfacePointCloud(*cloud, 2, 1, {0.5, 0.25, 0.0}, {10.0, 20.0, -1.0},
            {{2, 3, 4}, {5, 6, kNullSample}});
        cloudSet.Add(cloud);
        expectCodes(cloudSet, "point cloud without a Z distance");

        GoPxLSdk::GoDataSet profileSet;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfilePointCloud>();
        GoGdpMsgTests::setProfilePointCloud(*profile, 2, {0.5, 0.0, 0.0}, {10.0, 0.0, -1.0},
            {{2, 4}, {5, kNullSample}});
        profileSet.Add(profile);
        expectCodes(profileSet, "profile without a Z distance");

        GoPxLSdk::GoDataSet flatSet;
        auto flat = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
        GoGdpMsgTests::setSurfacePointCloud(*flat, 2, 1, {0.5, 0.0, 2.0}, {10.0, 20.0, -1.0},
            {{2, 3, 4}, {5, 6, 8}});
        flatSet.Add(flat);
        const auto onGrid = convertFrame(adapter, flatSet, localSource);
        assert(onGrid.has_value());
        const RangeFrame& frame = onGrid->ranges().front().payload;
        expectRange(frame, 2, 1, RangeFrameXYCoordinateMode::PixelGrid, 1.0, 1.0, 0.0, 0.0);
        assert(!frame.x && !frame.y && frame.rangeField.domain == MeasurementValueDomain::Calibrated);
        expectPhysical(*onGrid, frame.z, 2, 1, {7.0, 15.0}, "point cloud without a Y distance");
    }

    // A refused range context drops the frame before any reserve or copy.
    {
        TrackedContextSource refusing;
        refusing.nextError = GraphicsFrameError::NoReadyCredit;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(1));
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2}, {});
        dataSet.Add(surface);
        GraphicsFrameError storageError = GraphicsFrameError::NoError;
        assert(!convertFrameWithRejection(adapter,
            dataSet, refusing, rejection, nullptr, &storageError).has_value());
        assert(refusing.calls == 1U && refusing.reserveCalls == 0U);
        assert(storageError == GraphicsFrameError::NoReadyCredit);
        assert(rejection.reason == RangeReason::StorageRefused);
        assert(rejection.part == 1U);
        assert(!rejection.rangeRetained);
        assert(refusing.liveAllocations() == 0U);
    }

    // Image + range across all four codecs share one builder allocation with exact planned footprint.
    {
        const auto checkImagePlusRange = [&](GoPxLSdk::GoDataSet& dataSet, auto&& verify) {
            TrackedContextSource storage;
            {
                GocatorImageRejection imageRejection;
                const auto converted = convertFrameWithRejection(adapter,
                    dataSet, storage, rejection, &imageRejection);
                assert(converted && converted->images().size() == 1U && converted->ranges().size() == 1U);
                assert(storage.calls == 1U && storage.reserveCalls == 1U);
                assert(storage.usedBytes == storage.requestedBytes);
                auto imageSource = converted->sourceComponents()[0U];
                auto rangeSource = converted->sourceComponents()[1U];
                for (const auto& component : converted->sourceComponents()) {
                    if (component.descriptor.id == converted->images().front().payload.channels[0].componentId)
                        imageSource = component;
                    if (component.descriptor.id == converted->ranges().front().payload.z.samples.componentId)
                        rangeSource = component;
                }
                assert(imageSource.payload.partBytes.front().allocation().get()
                    == rangeSource.payload.partBytes.front().allocation().get());
                assert(imageSource.payload.partBytes.front().allocation()->state() == GraphicsAllocationState::Published);
                assert(rejection.reason == RangeReason::None && rejection.rangeRetained && rejection.imageRetained);
                assert(imageRejection.reason == ImageReason::None);
                verify(*converted);
            }
            assert(storage.liveAllocations() == 0U);
        };

        // 1. Image + UNIFORM_SURFACE
        {
            GoPxLSdk::GoDataSet dataSet;
            dataSet.Add(stamp(42));
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
                std::vector<k8u>{0, 64, 128, 255});
            dataSet.Add(image);
            auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
            GoGdpMsgTests::setUniformSurface(*surface, 3, 2,
                {0.5, 0.25, 2.0}, {10.0, 20.0, -1.0},
                {1, 2, kNullSample, 4, kNullSample, 6},
                {10, 20, 30, 40, 50, 60});
            dataSet.Add(surface);
            checkImagePlusRange(dataSet, [](const GraphicsFrame& converted) {
                expectStored(converted, converted.images().front().payload.channels[0], 2, 2,
                    {0.0, 64.0, 128.0, 255.0}, "img+surface stored pixel");
                expectCalibratedSurface(converted, true);
            });
        }

        // 2. Image + SURFACE_POINT_CLOUD
        {
            GoPxLSdk::GoDataSet dataSet;
            dataSet.Add(stamp(43));
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
                std::vector<k8u>{99});
            dataSet.Add(image);
            auto cloud = std::make_shared<GoPxLSdk::GoGdpSurfacePointCloud>();
            GoGdpMsgTests::setSurfacePointCloud(*cloud, 2, 1,
                {0.5, 0.25, 2.0}, {10.0, 20.0, -1.0},
                {{2, 3, 4}, {kNullSample, 1, 2}});
            dataSet.Add(cloud);
            checkImagePlusRange(dataSet, [](const GraphicsFrame& converted) {
                expectStored(converted, converted.images().front().payload.channels[0], 1, 1,
                    {99.0}, "img+cloud stored pixel");
                const RangeFrame& range = converted.ranges().front().payload;
                expectPhysical(converted, range.x, 2, 1, {11.0, std::nullopt}, "img+cloud physical X");
                expectPhysical(converted, range.z, 2, 1, {7.0, std::nullopt}, "img+cloud physical Z");
            });
        }

        // 3. Image + UNIFORM_PROFILE
        {
            GoPxLSdk::GoDataSet dataSet;
            dataSet.Add(stamp(44));
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 3, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
                std::vector<k8u>{1, 2, 3});
            dataSet.Add(image);
            auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
            GoGdpMsgTests::setUniformProfile(*profile, 2,
                {0.0, 0.0, 0.5}, {0.0, 0.0, -1.0},
                {5, 7}, {10, 20});
            dataSet.Add(profile);
            checkImagePlusRange(dataSet, [](const GraphicsFrame& converted) {
                expectPhysical(converted, converted.ranges().front().payload.z, 2, 1,
                    {1.5, 2.5}, "img+profile physical Z");
            });
        }

        // 4. Image + PROFILE_POINT_CLOUD
        {
            GoPxLSdk::GoDataSet dataSet;
            dataSet.Add(stamp(45));
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
                std::vector<k8u>{77});
            dataSet.Add(image);
            auto profile = std::make_shared<GoPxLSdk::GoGdpProfilePointCloud>();
            GoGdpMsgTests::setProfilePointCloud(*profile, 2,
                {2.0, 0.0, 0.5}, {10.0, 0.0, -1.0},
                {{1, 2}, {3, 4}});
            dataSet.Add(profile);
            checkImagePlusRange(dataSet, [](const GraphicsFrame& converted) {
                const RangeFrame& range = converted.ranges().front().payload;
                expectPhysical(converted, range.x, 2, 1, {12.0, 16.0}, "img+pcloud physical X");
                expectPhysical(converted, range.y, 2, 1, {0.0, 0.0}, "img+pcloud physical Y");
                expectPhysical(converted, range.z, 2, 1, {0.0, 1.0}, "img+pcloud physical Z");
            });
        }
    }

    // A narrow image keeps its original source bytes beside the range, and is still reported.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            1, 1, {10, 20});
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1}, {});
        dataSet.Add(surface);
        GocatorImageRejection imageRejection;
        const auto converted = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, &imageRejection);
        assert(converted && converted->images().empty() && converted->ranges().size() == 1U);
        assert(storage.calls == 1U && storage.reserveCalls == 1U
            && storage.usedBytes == storage.requestedBytes);
        assert(imageRejection.reason == ImageReason::StrideBelowMinimum && !imageRejection.imageRetained);
        assert(rejection.rangeRetained && !rejection.imageRetained);
        assert(converted->sourceComponents().size() == 2U);
    }

    // A refused context for a range plus image frame drops the whole frame before any reserve.
    {
        TrackedContextSource refusing;
        refusing.nextError = GraphicsFrameError::NoReadyCredit;
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{255});
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1}, {});
        dataSet.Add(surface);
        assert(!convertFrameWithRejection(adapter, dataSet, refusing, rejection).has_value());
        assert(refusing.calls == 1U && refusing.reserveCalls == 0U);
        assert(rejection.reason == RangeReason::StorageRefused);
        assert(!rejection.rangeRetained && !rejection.imageRetained);
        assert(refusing.liveAllocations() == 0U);
    }

    // Tracked output bounds: if a reserve exceeds the allocated budget (simulated via budgetDelta),
    // the adapter aborts under RAII without publishing a truncated frame and returns Allocation.
    {
        TrackedContextSource shortBudget;
        shortBudget.budgetDelta = 1U;
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{1, 2, 3, 4});
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1, {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {5}, {});
        dataSet.Add(surface);
        GraphicsFrameError storageError = GraphicsFrameError::NoError;
        assert(!convertFrameWithRejection(adapter,
            dataSet, shortBudget, rejection, nullptr, &storageError).has_value());
        assert(shortBudget.calls == 1U && shortBudget.reserveCalls == 1U);
        assert(storageError == GraphicsFrameError::Capacity);
        assert(rejection.reason == RangeReason::StorageRefused);
        assert(!rejection.frameRetained && !rejection.imageRetained && !rejection.rangeRetained);
        assert(shortBudget.liveAllocations() == 0U);
    }

    // All-valid input uses the null code as the invalid value and needs no validity channel.
    {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {5, 6}, {});
        dataSet.Add(surface);
        const auto converted = convertFrame(adapter, dataSet, localSource);
        assert(converted);
        const RangeFrame& range = converted->ranges().front().payload;
        assert(!range.z.validity);
        assert(range.z.invalidValue && *range.z.invalidValue == -32768.0);
        expectIncomplete(*converted);
        expectStored(*converted, range.z.samples, 2, 1, {5.0, 6.0}, "all-valid stored Z");
        expectPhysical(*converted, range.z, 2, 1, {5.0, 6.0}, "all-valid physical Z");
    }

    // Short image buffer: the declared size stays, readable bytes are kept, and missing rows are invalid.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImageBuffer(*image, 2, 2, GoPxLSdk::GoGdpPixelFormat::Mono8,
            1U, 2U, std::vector<k8u>{1, 2, 3, 4});
        GoGdpMsgTests::setImageHeight(*image, 3);
        dataSet.Add(image);
        GocatorImageRejection evidence;
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, &evidence, nullptr, &anomalies);
        assert(frame && frame->images().size() == 1U);
        const auto& fitted = frame->images().front().payload;
        assert(fitted.width == 2 && fitted.height == 3);
        const auto& source = frame->sourceComponents().front().payload;
        assert(source.partBytes.front().size() == 4U);
        const std::uint8_t expectedBytes[] = {1, 2, 3, 4};
        assert(std::memcmp(source.partBytes.front().data(), expectedBytes, sizeof(expectedBytes)) == 0);
        expectStored(*frame, fitted.channels[0], 2, 3,
            {1.0, 2.0, 3.0, 4.0, std::nullopt, std::nullopt}, "short image stored");
        assert(evidence.reason == ImageReason::TruncatedBytes);
        assert(evidence.readableBytes == 4U && evidence.requiredBytes == 6U && evidence.imageRetained);
        assert(anomalies.imageCount == 1U && anomalies.rangeCount == 1U
            && anomalies.ranges[0].reason == RangeReason::MissingRange);
        assert(storage.requestedBytes == 4U && storage.usedBytes == 4U);
        expectIncomplete(*frame, 4, 6);
    }

    // An array narrower than declared never shows a sample of the next row at the end of a row.
    for (const bool narrowIntensity : {false, true}) {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 2,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2, 3, 4},
            narrowIntensity ? std::vector<k16u>{10, 20} : std::vector<k16u>{10, 20, 30, 40},
            narrowIntensity ? 1 : 2, 2);
        if (!narrowIntensity) GoGdpMsgTests::setSurfaceWidth(*surface, 3);
        dataSet.Add(surface);
        const auto frame = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(frame && frame->ranges().size() == 1U && rejection.reason == RangeReason::TruncatedData);
        const RangeFrame& range = frame->ranges().front().payload;
        assert(range.width == 2 && range.height == 2);
        expectStored(*frame, range.z.samples, 2, 2, {1.0, 2.0, 3.0, 4.0}, "narrow surface Z");
        if (narrowIntensity) assert(!range.intensity.samples);
        else expectStored(*frame, range.intensity.samples, 2, 2, {10.0, 20.0, 30.0, 40.0}, "narrow surface intensity");
        const auto& parts = frame->sourceComponents().front().payload.partBytes;
        assert(parts.size() == 2U && parts[1].size() == (narrowIntensity ? 4U : 8U));
        // Heights and intensity count together, also if the Range does not use the narrow intensity.
        if (narrowIntensity) expectIncomplete(*frame, 12, 16);
        else expectIncomplete(*frame, 16, 24);
    }

    // An intensity without its last row stays a channel of the Range, and the complete heights do not change.
    {
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 2,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {1, 2, 3, 4}, std::vector<k16u>{10, 20}, 2, 1);
        dataSet.Add(surface);
        const auto frame = convertFrameWithRejection(adapter, dataSet, localSource, rejection);
        assert(frame && frame->ranges().size() == 1U && rejection.reason == RangeReason::TruncatedData);
        const RangeFrame& range = frame->ranges().front().payload;
        assert(range.width == 2 && range.height == 2);
        expectStored(*frame, range.z.samples, 2, 2, {1.0, 2.0, 3.0, 4.0}, "Z beside a short intensity");
        expectStored(*frame, range.intensity.samples, 2, 2,
            {10.0, 20.0, std::nullopt, std::nullopt}, "short surface intensity");
        const auto& parts = frame->sourceComponents().front().payload.partBytes;
        assert(parts.size() == 2U && parts[0].size() == 8U && parts[1].size() == 4U);
        expectIncomplete(*frame, 12, 16);
    }

    // A short sample array keeps its declared size: existing samples stay, the rest are missing.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
        GoGdpMsgTests::setUniformProfile(*profile, 2,
            {0.0, 0.0, 1.0}, {0.0, 0.0, 0.0}, {5, 6});
        GoGdpMsgTests::setUniformProfileWidth(*profile, 4);
        dataSet.Add(profile);
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, nullptr, nullptr, &anomalies);
        assert(frame && frame->ranges().size() == 1U);
        const RangeFrame& fitted = frame->ranges().front().payload;
        assert(fitted.width == 4 && fitted.height == 1);
        expectStored(*frame, fitted.z.samples, 4, 1,
            {5.0, 6.0, std::nullopt, std::nullopt}, "short profile stored Z");
        expectPhysical(*frame, fitted.z, 4, 1,
            {5.0, 6.0, std::nullopt, std::nullopt}, "short profile physical Z");
        assert(anomalies.rangeCount == 1U && anomalies.ranges[0].reason == RangeReason::TruncatedData);
        assert(anomalies.ranges[0].frameRetained && anomalies.ranges[0].rangeRetained);
        expectIncomplete(*frame, 4, 8);
    }

    // Declared dimensions of zero with data present fit the delivered array instead of dropping it.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {7, 8}, {});
        GoGdpMsgTests::setSurfaceWidth(*surface, 0);
        dataSet.Add(surface);
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, nullptr, nullptr, &anomalies);
        assert(frame && frame->ranges().size() == 1U);
        assert(frame->ranges().front().payload.width == 2 && frame->ranges().front().payload.height == 1);
        expectStored(*frame, frame->ranges().front().payload.z.samples, 2, 1,
            {7.0, 8.0}, "array-sized surface stored Z");
        expectPhysical(*frame, frame->ranges().front().payload.z, 2, 1,
            {7.0, 8.0}, "array-sized surface physical Z");
        assert(anomalies.rangeCount == 1U && anomalies.ranges[0].reason == RangeReason::InvalidDimensions);
        expectIncomplete(*frame);
    }

    // Unsupported range sample types preserve original source bytes without inventing an image.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurfaceInt32(*surface, 2, 1, {100, 200});
        dataSet.Add(surface);
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, nullptr, nullptr, &anomalies);
        assert(frame && frame->ranges().empty() && frame->images().empty()
            && frame->sourceComponents().size() == 1U);
        const auto& raw = frame->sourceComponents().front().payload.partBytes.front();
        assert(raw.size() == 8U && raw[0] == 100U && raw[4] == 200U);
        assert(!frame->sourceComponents().front().payload.layout.channels.size());
        assert(rejection.reason == RangeReason::UnsupportedFormat
            && rejection.frameRetained && !rejection.imageRetained);
        assert(anomalies.rangeCount == 1U);
    }

    // One bad part never removes another: parts without any bytes are absent and counted, every
    // other part publishes.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        dataSet.Add(stamp(5));
        dataSet.Add(std::make_shared<GoPxLSdk::GoGdpImage>());
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8, std::vector<k8u>{9});
        dataSet.Add(image);
        dataSet.Add(std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>());
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 1, 1,
            {1.0, 1.0, 1.0}, {0.0, 0.0, 0.0}, {3}, {});
        dataSet.Add(surface);
        GocatorImageRejection imageEvidence;
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, &imageEvidence, nullptr, &anomalies);
        assert(frame && frame->images().size() == 1U && frame->ranges().size() == 1U);
        expectStored(*frame, frame->images().front().payload.channels[0], 1, 1, {9.0}, "bad-part image pixel");
        assert(anomalies.imageCount == 2U);
        assert(anomalies.images[0].reason == ImageReason::InvalidDimensions);
        assert(anomalies.images[1].reason == ImageReason::MissingBytes);
        assert(anomalies.rangeCount == 2U);
        assert(anomalies.ranges[0].reason == RangeReason::InvalidDimensions && anomalies.ranges[0].part == 3U);
        assert(anomalies.ranges[1].reason == RangeReason::MissingData && anomalies.ranges[1].partCount == 5U);
        assert(anomalies.ranges[1].frameRetained && anomalies.ranges[1].imageRetained
            && anomalies.ranges[1].rangeRetained);
    }

    // Parts that cannot be sensibly interpreted still publish, and the per-frame anomaly record is
    // fixed-capacity: observations beyond it are counted per reason instead of allocating.
    {
        TrackedContextSource storage;
        GoPxLSdk::GoDataSet dataSet;
        for (int index = 0; index < 10; ++index) {
            auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
            GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Null_Format,
                std::vector<k8u>{static_cast<k8u>(index)});
            dataSet.Add(image);
        }
        GocatorFrameAnomalies anomalies;
        const auto frame = convertFrameWithRejection(adapter,
            dataSet, storage, rejection, nullptr, nullptr, &anomalies);
        assert(frame && frame->images().empty() && frame->sourceComponents().size() == 8U);
        assert(frame->sourceComponents().front().descriptor.id == "gdp-original-0");
        std::string lastId;
        for (const auto& resource : frame->sourceComponents()) lastId = resource.descriptor.id;
        assert(lastId == "gdp-original-7");
        assert(anomalies.imageCount == GocatorFrameAnomalies::capacity);
        const auto overflowOf = [&](const ImageReason reason) {
            return anomalies.imageOverflowByReason[static_cast<std::size_t>(reason)];
        };
        assert(overflowOf(ImageReason::UnsupportedFormat) == 2U);
        assert(overflowOf(ImageReason::ExtentOverflow) == 2U);
    }

    // Capture facts distinguish the sensor stamp frame index and timestamp from the GDP dataset
    // identifier and the controller delivery sequence. Absent facts stay absent and valid zero
    // values remain present.
    {
        GoPxLSdk::GoDataSet stamped;
        stamped.Add(stamp(42, 987654321));
        auto stampedImage = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*stampedImage, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{7});
        GoGdpMsgTests::setDataSetId(*stampedImage, 9U);
        stamped.Add(stampedImage);
        GocatorFrameCaptureFacts facts;
        facts.datasetId = 999;
        facts.hasDatasetId = true;
        facts.stampFrameIndex = 999;
        facts.stampTimestampTicks = 999;
        const auto convertedStamped = convertFrameWithRejection(adapter,
            stamped, localSource, rejection, nullptr, nullptr, nullptr, &facts);
        assert(convertedStamped.has_value());
        assert(facts.stampFrameIndex && *facts.stampFrameIndex == 42U);
        assert(facts.stampTimestampTicks && *facts.stampTimestampTicks == 987654321U);
        assert(facts.hasDatasetId && facts.datasetId == 9U);

        GoPxLSdk::GoDataSet unstamped;
        auto unstampedImage = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*unstampedImage, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{8});
        GoGdpMsgTests::setDataSetId(*unstampedImage, 11U);
        unstamped.Add(unstampedImage);
        const auto convertedUnstamped = convertFrameWithRejection(adapter,
            unstamped, localSource, rejection, nullptr, nullptr, nullptr, &facts);
        assert(convertedUnstamped.has_value());
        assert(!facts.stampFrameIndex && !facts.stampTimestampTicks);
        assert(facts.hasDatasetId && facts.datasetId == 11U);
        assert(convertedUnstamped->metadata().frameId == "11");

        GoPxLSdk::GoDataSet zeroStamped;
        zeroStamped.Add(stamp(0, 0));
        auto zeroImage = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*zeroImage, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8,
            std::vector<k8u>{9});
        zeroStamped.Add(zeroImage);
        const auto convertedZero = convertFrameWithRejection(adapter,
            zeroStamped, localSource, rejection, nullptr, nullptr, nullptr, &facts);
        assert(convertedZero.has_value());
        assert(facts.stampFrameIndex && *facts.stampFrameIndex == 0U);
        assert(facts.stampTimestampTicks && *facts.stampTimestampTicks == 0U);
        assert(facts.hasDatasetId && facts.datasetId == 0U);

        // A failed conversion clears any stale facts rather than exposing the previous dataset.
        facts.datasetId = 123;
        facts.hasDatasetId = true;
        facts.stampFrameIndex = 123;
        assert(!convertFrameWithRejection(adapter,
            empty, localSource, rejection, nullptr, nullptr, nullptr, &facts).has_value());
        assert(!facts.stampFrameIndex && !facts.stampTimestampTicks);
        assert(!facts.hasDatasetId);
    }

    // Images and ranges carry the capture information of their own message: the sensor that was
    // read before the capture, the exposure time of the message and the stamp of the dataset.
    {
        const gocator::SensorIdentity sensor{"Gocator 2440", "191720"};
        const auto capture = [&](const GoPxLSdk::GoDataSet& dataSet) {
            GraphicsFrameBuilder builder(localSource);
            assert(adapter.fillFrame(dataSet, builder, nullptr, nullptr, sensor).hasParts);
            auto published = builder.publish();
            assert(published);
            return std::move(published).value();
        };
        const auto exposureOf = [](const GraphicsCaptureInfo& info) {
            return info.attributes.find(GraphicsAttributeName::ExposureTime);
        };

        GoPxLSdk::GoDataSet dataSet;
        auto stampMessage = stamp(7, 1000);
        GoGdpMsgTests::setStampEncoder(*stampMessage, -12);
        dataSet.Add(stampMessage);
        auto image = std::make_shared<GoPxLSdk::GoGdpImage>();
        GoGdpMsgTests::setImage(*image, 1, 1, GoPxLSdk::GoGdpPixelFormat::Mono8, std::vector<k8u>{7});
        GoGdpMsgTests::setExposure(*image, 1500000.0F);
        dataSet.Add(image);
        auto surface = std::make_shared<GoPxLSdk::GoGdpSurfaceUniform>();
        GoGdpMsgTests::setUniformSurface(*surface, 2, 1, kPoint3d64f{1.0, 1.0, 1.0},
            kPoint3d64f{0.0, 0.0, 0.0}, std::vector<k16s>{1, 2}, {});
        GoGdpMsgTests::setExposure(*surface, 250000.0F);
        dataSet.Add(surface);

        const auto frame = capture(dataSet);
        assert(frame.images().size() == 1U && frame.ranges().size() == 1U);
        const auto& imageInfo = frame.images().front().descriptor.capture;
        const auto& rangeInfo = frame.ranges().front().descriptor.capture;
        for (const GraphicsCaptureInfo* info : {&imageInfo, &rangeInfo}) {
            assert(info->camera.vendor == "LMI Technologies");
            assert(info->camera.model == "Gocator 2440");
            assert(info->camera.serialNumber == "191720");
            assert(info->time.ticks == 1000U && info->time.clock == GraphicsClock::Device);
            assert(info->time.ticksPerSecond == 0U && !info->time.nanoseconds());
            const auto* encoder = info->attributes.find(GraphicsAttributeName::EncoderValue);
            assert(encoder && encoder->integer == -12);
        }
        assert(exposureOf(imageInfo) && exposureOf(imageInfo)->real == 1500.0
            && exposureOf(imageInfo)->unit == "us");
        assert(exposureOf(rangeInfo) && exposureOf(rangeInfo)->real == 250.0);

        // A profile without a stamp and without a reported exposure states neither.
        GoPxLSdk::GoDataSet unstamped;
        auto profile = std::make_shared<GoPxLSdk::GoGdpProfileUniform>();
        GoGdpMsgTests::setUniformProfile(*profile, 2, kPoint3d64f{1.0, 1.0, 1.0},
            kPoint3d64f{0.0, 0.0, 0.0}, std::vector<k16s>{1, 2});
        unstamped.Add(profile);
        const auto plain = capture(unstamped);
        const auto& plainInfo = plain.ranges().front().descriptor.capture;
        assert(plainInfo.time.clock == GraphicsClock::NoClock);
        assert(!exposureOf(plainInfo));
        assert(!plainInfo.attributes.find(GraphicsAttributeName::EncoderValue));
        assert(plainInfo.camera.serialNumber == "191720");

        GoGdpMsgTests::setExposure(*profile, 100000.0F);
        const auto exposed = capture(unstamped);
        const auto* exposure = exposureOf(exposed.ranges().front().descriptor.capture);
        assert(exposure && exposure->real == 100.0);
    }

    return 0;
}

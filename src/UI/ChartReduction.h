#pragma once

// The history charts' ImGui-free data reductions: splitting a series into its finite runs, the min/max and aligned
// reductions that bring a series down to a plot's point budget, and the caches keyed on a chart's data generation.
// Moved out of ChartWidgets.h, which re-exports it, so code that only needs a data generation or a reduction doesn't
// compile ImGui, imgui_internal, ImPlot and the chart widgets (#4430).

#include "UI/Format.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace UI::Widgets
{

/// Calls `onRun(start, length)` for each maximal run of finite values in `values[0, count)`.
///
/// NaN marks a sample with no reading. Splitting a series into its finite runs is how a gap is drawn
/// as a gap by renderers that do not handle NaN themselves (ImPlot's shaded renderer, #989).
// onRun is called once per run, so it is used as an lvalue rather than forwarded; a forwarding
// reference keeps mutable lambdas and stateful functors working.
template<typename T, typename OnRun>
inline void forEachFiniteRun(const T* values, int count, OnRun&& onRun) // NOLINT(cppcoreguidelines-missing-std-forward)
{
    int runStart = 0;
    while (runStart < count)
    {
        while (runStart < count && !std::isfinite(static_cast<double>(values[runStart])))
        {
            ++runStart;
        }
        int runEnd = runStart;
        while (runEnd < count && std::isfinite(static_cast<double>(values[runEnd])))
        {
            ++runEnd;
        }
        if (runEnd > runStart)
        {
            onRun(runStart, runEnd - runStart);
        }
        runStart = runEnd;
    }
}

/// Calls `onRun(start, length)` for each maximal run over which both `lower[i]` and `upper[i]` are
/// finite, for i in [0, count).
///
/// A band filled between two series (ImPlot::PlotShaded with two Y arrays, as the stacked CPU bands
/// are) is drawn only where both of its edges have a reading: ImPlot's shaded renderer has no NaN
/// handling, so a NaN in either edge would otherwise become garbage triangles (#1149).
// onRun is called once per run, so it is used as an lvalue rather than forwarded.
template<typename T, typename OnRun>
inline void forEachJointFiniteRun(const T* lower, const T* upper, int count, OnRun&& onRun) // NOLINT(cppcoreguidelines-missing-std-forward)
{
    const auto finiteAt = [&](int i)
    {
        return std::isfinite(static_cast<double>(lower[i])) && std::isfinite(static_cast<double>(upper[i]));
    };
    int runStart = 0;
    while (runStart < count)
    {
        while (runStart < count && !finiteAt(runStart))
        {
            ++runStart;
        }
        int runEnd = runStart;
        while (runEnd < count && finiteAt(runEnd))
        {
            ++runEnd;
        }
        if (runEnd > runStart)
        {
            onRun(runStart, runEnd - runStart);
        }
        runStart = runEnd;
    }
}

/// One point a history-chart reduction keeps: the index of the source sample it is drawn from, and
/// whether it is drawn as a gap (NaN: no reading) instead of that sample's value. The reductions
/// below emit these rather than copying values, so the choice of points can be cached and replayed
/// every frame (ReducedPointsCache, #1139): buckets are anchored in absolute time, so the choice
/// depends only on the samples, not on "now", and holds until the data changes.
struct ReducedPoint
{
    int index = 0;
    bool gap = false;

    [[nodiscard]] bool operator==(const ReducedPoint&) const = default;
};

/// Stride-reduce `count` samples to `outCount` (> 1, < count) points, keeping gaps: calls
/// `emit(sourceIndex, isGap)` once for each point it keeps, in order.
///
/// Output point k takes source sample s_k = k * (count - 1) / (outCount - 1). A plain stride would
/// skip any NaN that falls between two picked samples and draw straight across a missing reading,
/// so if any sample in (s_{k-1}, s_k] is non-finite, point k is a gap.
// emit is called once per point, so it is used as an lvalue rather than forwarded.
template<typename TY, typename Emit>
inline void
forEachStrideReducedPoint(const TY* yData, int count, int outCount, Emit&& emit) // NOLINT(cppcoreguidelines-missing-std-forward)
{
    if (outCount < 2)
    {
        return; // the precondition (outCount > 1) is what keeps the division below from being by zero (#5322)
    }
    int previousSource = -1;
    for (int resultIdx = 0; resultIdx < outCount; ++resultIdx)
    {
        const std::size_t numerator = static_cast<std::size_t>(resultIdx) * static_cast<std::size_t>(count - 1);
        const auto denominator = static_cast<std::size_t>(outCount - 1);
        const int sourceIdx = static_cast<int>(numerator / denominator);

        bool gap = false;
        if constexpr (std::is_floating_point_v<TY>)
        {
            for (int skipped = previousSource + 1; skipped <= sourceIdx; ++skipped)
            {
                if (!std::isfinite(yData[skipped]))
                {
                    gap = true;
                    break;
                }
            }
        }
        emit(sourceIdx, gap);
        previousSource = sourceIdx;
    }
}

/// Width, in x units, of the buckets forEachMinMaxReducedPoint() groups a series spanning `span`
/// into, for at most `bucketCount` buckets: span / bucketCount rounded *up* to a power of two.
/// Rounding makes the width a step function of the span, so it stays put while the span drifts by a
/// sample as the window scrolls -- a width that moved every sample would move every bucket boundary
/// with it.
/// Returns 0 for an empty or unusable span.
[[nodiscard]] inline double minMaxBucketWidth(double span, int bucketCount) noexcept
{
    if (!std::isfinite(span) || span <= 0.0 || bucketCount <= 0)
    {
        return 0.0;
    }
    return std::exp2(std::ceil(std::log2(span / static_cast<double>(bucketCount))));
}

/// The integer index of the min-max bucket of width `width` that holds `x`: floor(x / width), taken
/// once, so samples are grouped by comparing integers rather than doubles (#1380). Saturates at
/// +/-2^62 so the conversion is always defined; NaN, which no bucket holds, reads 0.
[[nodiscard]] inline std::int64_t minMaxBucketIndex(double x, double width) noexcept
{
    constexpr double LIMIT = 4611686018427387904.0; // 2^62, exactly representable
    const double bucket = std::floor(x / width);
    if (std::isnan(bucket))
    {
        return 0;
    }
    return static_cast<std::int64_t>(std::clamp(bucket, -LIMIT, LIMIT));
}

/// Reduce `count` samples to at most `maxOut` points for drawing, keeping peaks and gaps (#1010).
///
/// The samples are grouped into buckets of minMaxBucketWidth() along x, and each bucket contributes
/// its lowest and highest sample, in their original order. Unlike picking every k-th sample, this
/// keeps a single-sample peak, so the line agrees with the tooltip, which reads full-resolution data.
///
/// Bucket boundaries are fixed in absolute x -- `x + xOffset` -- not counted from either end of the
/// series. History charts plot x as "seconds before now", so with `xOffset` = now a sample keeps its
/// bucket as the window scrolls and the reduced line does not shimmer; counted from an end, every new
/// or trimmed sample would regroup the whole series.
///
/// Gaps (NaN: no reading) survive the reduction. A bucket with one run of non-finite samples emits
/// a NaN point at the run's start: every other point it emits lies wholly before or after the run,
/// so none is drawn connected across it. A bucket with two or more separate runs cannot show them
/// all within its budget, so it collapses to a single NaN point (plus the series' end samples if it
/// holds them): a short stretch drawn as missing rather than a line drawn across a gap.
/// The first and last samples are always emitted, so the line still starts at the oldest sample and
/// ends at the newest instead of at its bucket's extremes.
///
/// The points are emitted as `emit(sourceIndex, isGap)`, in order: reduceSeriesMinMaxPoints() keeps
/// them for a ReducedPointsCache.
///
/// A budget of one point (#5322) has no room for a line: it keeps the newest sample that has a
/// reading (the last finite one), drawn as a point, not a gap. A series with no reading emits none.
///
/// @return Points emitted, at most `maxOut`. With an unusable span (fewer than two samples, or x not
///         increasing) the series is stride-reduced to `maxOut` points instead.
// emit is called once per point, so it is used as an lvalue rather than forwarded.
template<typename TX, typename TY, typename Emit>
inline int forEachMinMaxReducedPoint(const TX* xData,
                                     const TY* yData,
                                     int count,
                                     int maxOut,
                                     double xOffset,
                                     Emit&& emit) // NOLINT(cppcoreguidelines-missing-std-forward)
{
    if (maxOut == 1 && count > 0)
    {
        for (int i = count - 1; i >= 0; --i)
        {
            if (std::isfinite(static_cast<double>(yData[i])))
            {
                emit(i, false);
                return 1;
            }
        }
        return 0;
    }
    // At most three points per bucket (min, max, gap marker) plus the two end samples, and a span
    // of n widths can touch n + 1 buckets once both ends fall mid-bucket: so (maxOut - 2) / 3 - 1
    // buckets always fit.
    const int bucketCount = ((maxOut - 2) / 3) - 1;
    const double width =
        (count > 1) ? minMaxBucketWidth(static_cast<double>(xData[count - 1]) - static_cast<double>(xData[0]), bucketCount) : 0.0;
    if (width <= 0.0)
    {
        const int outCount = std::min(count, maxOut);
        if (outCount == count)
        {
            for (int i = 0; i < count; ++i)
            {
                emit(i, false);
            }
        }
        else
        {
            forEachStrideReducedPoint(yData, count, outCount, emit);
        }
        return outCount;
    }

    const auto bucketOf = [&](int index)
    {
        return minMaxBucketIndex(static_cast<double>(xData[index]) + xOffset, width);
    };
    int written = 0;
    int bucketStart = 0;
    while (bucketStart < count)
    {
        const std::int64_t bucket = bucketOf(bucketStart);
        int minIdx = -1;
        int maxIdx = -1;
        int gapIdx = -1;
        int gapRuns = 0;
        bool inGap = false;
        int next = bucketStart;
        for (; next < count && bucketOf(next) == bucket; ++next)
        {
            const auto value = static_cast<double>(yData[next]);
            if (!std::isfinite(value))
            {
                gapIdx = (gapIdx < 0) ? next : gapIdx;
                gapRuns += inGap ? 0 : 1;
                inGap = true;
                continue;
            }
            inGap = false;
            if (minIdx < 0 || value < static_cast<double>(yData[minIdx]))
            {
                minIdx = next;
            }
            if (maxIdx < 0 || value > static_cast<double>(yData[maxIdx]))
            {
                maxIdx = next;
            }
        }

        const int firstIdx = (bucketStart == 0) ? 0 : -1;
        const int lastIdx = (next == count) ? count - 1 : -1;
        // Two or more gap runs: drop the bucket's extremes and keep only the gap (see above).
        const bool collapse = gapRuns > 1;
        std::array<int, 5> picks{firstIdx, collapse ? -1 : minIdx, collapse ? -1 : maxIdx, gapIdx, lastIdx};
        std::ranges::sort(picks);
        int previous = -1;
        for (const int pick : picks)
        {
            if (pick < 0 || pick == previous || written >= maxOut)
            {
                continue;
            }
            emit(pick, pick == gapIdx);
            ++written;
            previous = pick;
        }
        bucketStart = next;
    }
    return written;
}

/// The points forEachMinMaxReducedPoint() keeps, as source indices in `out` (cleared first) rather
/// than values, for a ReducedPointsCache.
template<typename TX, typename TY>
inline void
reduceSeriesMinMaxPoints(const TX* xData, const TY* yData, int count, int maxOut, double xOffset, std::vector<ReducedPoint>& out)
{
    out.clear();
    if (count <= 0 || maxOut <= 0)
    {
        return;
    }
    out.reserve(static_cast<std::size_t>(std::min(count, maxOut)));
    std::ignore =
        forEachMinMaxReducedPoint(xData,
                                  yData,
                                  count,
                                  maxOut,
                                  xOffset,
                                  [&out](int sourceIdx, bool gap) { out.push_back(ReducedPoint{.index = sourceIdx, .gap = gap}); });
}

/// Most series an aligned reduction (reduceAlignedPoints()) can select points by.
inline constexpr std::size_t MAX_ALIGNED_KEY_SERIES = 4;

/// The point selection behind reduceAlignedPoints(): series sharing the x axis `x`, reduced to at
/// most `maxOut` common points, each emitted as `emit(sourceIndex, isGap)` in ascending source
/// order. Requires alignedReductionApplies(), and every keyed series as long as `x`.
///
/// For the stacked bands and lines a chart draws with ImPlot directly, which plotLineWithFill()
/// cannot reduce because each series would keep different samples and the bands would no longer
/// line up (#1022). The same bucketing as forEachMinMaxReducedPoint(), anchored at `xOffset`: each
/// bucket keeps, for every series in `keyed`, its lowest and highest sample and its first gap (NaN),
/// plus the series' first and last samples. The kept indices then apply to the x axis, every keyed
/// series and every series drawn alongside them (carried: not used to choose points), so all stay
/// aligned and each keyed series keeps its peaks. When any keyed series has two or more gap runs in
/// a bucket, the whole bucket collapses: it keeps only its gap points, a gap in every series, plus
/// the series' end samples. Collapsing only that series' extrema would not do: another series' picks
/// would still give it finite points on both sides of a later gap and draw it across that gap
/// (#1061 review), and the carried series are built from the keyed ones. With an unusable span the
/// series are stride-reduced.
// emit is called once per point, so it is used as an lvalue rather than forwarded.
template<typename T, typename Emit>
inline void forEachAlignedReducedPoint(std::span<const double> x,
                                       std::span<const std::span<const T>> keyed,
                                       int maxOut,
                                       double xOffset,
                                       Emit&& emit) // NOLINT(cppcoreguidelines-missing-std-forward)
{
    const int count = UI::Format::checkedCount(x.size());
    const auto keyCount = static_cast<int>(keyed.size());
    const auto valueAt = [](std::span<const T> series, int index)
    {
        return static_cast<double>(series[static_cast<std::size_t>(index)]);
    };

    int written = 0;
    const auto keep = [&](int pick, bool asGap)
    {
        emit(pick, asGap);
        ++written;
    };

    // At most three points per keyed series per bucket plus the two end samples, over at most
    // bucketCount + 1 buckets (see forEachMinMaxReducedPoint()).
    const int bucketCount = ((maxOut - 2) / (3 * keyCount)) - 1;
    const double width = (bucketCount > 0) ? minMaxBucketWidth(x.back() - x.front(), bucketCount) : 0.0;
    if (width <= 0.0)
    {
        // As forEachStrideReducedPoint(): a point whose stride skipped a gap in any keyed series is a
        // gap.
        int previousSource = -1;
        for (int k = 0; k < maxOut; ++k)
        {
            const auto source = static_cast<int>((static_cast<std::size_t>(k) * static_cast<std::size_t>(count - 1)) /
                                                 static_cast<std::size_t>(maxOut - 1));
            bool skippedGap = false;
            for (const auto series : keyed)
            {
                for (int i = previousSource + 1; i <= source && !skippedGap; ++i)
                {
                    skippedGap = !std::isfinite(valueAt(series, i));
                }
            }
            keep(source, skippedGap);
            previousSource = source;
        }
        return;
    }

    const auto bucketOf = [&](int index)
    {
        return minMaxBucketIndex(x[static_cast<std::size_t>(index)] + xOffset, width);
    };
    int bucketStart = 0;
    while (bucketStart < count)
    {
        const std::int64_t bucket = bucketOf(bucketStart);
        int next = bucketStart;
        while (next < count && bucketOf(next) == bucket)
        {
            ++next;
        }

        std::array<int, (3 * MAX_ALIGNED_KEY_SERIES) + 2> picks{};
        picks.fill(-1);
        std::size_t pickCount = 0;
        std::array<int, MAX_ALIGNED_KEY_SERIES> gapPicks{};
        std::size_t gapCount = 0;
        bool collapseBucket = false;
        picks[pickCount++] = (bucketStart == 0) ? 0 : -1;
        picks[pickCount++] = (next == count) ? count - 1 : -1;
        for (const auto series : keyed)
        {
            int minIdx = -1;
            int maxIdx = -1;
            int gapIdx = -1;
            int gapRuns = 0;
            bool inGap = false;
            for (int i = bucketStart; i < next; ++i)
            {
                const double value = valueAt(series, i);
                if (!std::isfinite(value))
                {
                    gapIdx = (gapIdx < 0) ? i : gapIdx;
                    gapRuns += inGap ? 0 : 1;
                    inGap = true;
                    continue;
                }
                inGap = false;
                if (minIdx < 0 || value < valueAt(series, minIdx))
                {
                    minIdx = i;
                }
                if (maxIdx < 0 || value > valueAt(series, maxIdx))
                {
                    maxIdx = i;
                }
            }
            collapseBucket = collapseBucket || (gapRuns > 1);
            picks[pickCount++] = minIdx;
            picks[pickCount++] = maxIdx;
            picks[pickCount++] = gapIdx;
            gapPicks[gapCount++] = gapIdx;
        }
        if (collapseBucket)
        {
            // Only the gap points and the series' ends survive (see above).
            picks.fill(-1);
            picks[0] = (bucketStart == 0) ? 0 : -1;
            picks[1] = (next == count) ? count - 1 : -1;
            std::copy_n(gapPicks.begin(), gapCount, picks.begin() + 2);
        }
        std::ranges::sort(picks);
        int previous = -1;
        for (const int pick : picks)
        {
            if (pick < 0 || pick == previous || written >= maxOut)
            {
                continue;
            }
            keep(pick, collapseBucket && pick != 0 && pick != count - 1);
            previous = pick;
        }
        bucketStart = next;
    }
}

/// Whether an aligned reduction has anything to do: series longer than `maxOut`, and a usable number
/// of keyed series. Otherwise the series are drawn as they are.
[[nodiscard]] inline bool alignedReductionApplies(std::size_t count, int maxOut, std::size_t keyCount) noexcept
{
    return maxOut >= 2 && std::cmp_greater(count, maxOut) && keyCount > 0 && keyCount <= MAX_ALIGNED_KEY_SERIES;
}

/// Reduce series that share one x axis to at most `maxOut` common points, kept as source indices in
/// `out` (cleared first) rather than values, for a ReducedPointsCache; see
/// forEachAlignedReducedPoint() for how the points are chosen. Series that need no reduction keep
/// every sample. The keyed series may be float or double; each must be as long as `x`.
template<typename T>
inline void reduceAlignedPoints(
    std::span<const double> x, std::initializer_list<std::span<const T>> keyed, int maxOut, double xOffset, std::vector<ReducedPoint>& out)
{
    out.clear();
    if (!alignedReductionApplies(x.size(), maxOut, keyed.size()))
    {
        out.reserve(x.size());
        for (int i = 0; i < UI::Format::checkedCount(x.size()); ++i)
        {
            out.push_back(ReducedPoint{.index = i, .gap = false});
        }
        return;
    }
    out.reserve(static_cast<std::size_t>(maxOut));
    forEachAlignedReducedPoint<T>(x,
                                  std::span<const std::span<const T>>(keyed.begin(), keyed.size()),
                                  maxOut,
                                  xOffset,
                                  [&out](int sourceIdx, bool gap) { out.push_back(ReducedPoint{.index = sourceIdx, .gap = gap}); });
}

/// A data generation no earlier call has returned, for ReducedPointsCache keys (never 0, which means
/// "not cacheable"). A panel takes a new one whenever the history it charts changes -- a publication
/// adopted, a sample recorded, a selection reset -- and gives it to the chart drawing that history
/// (HistoryChartConfig::dataGeneration). One counter for every source, rather than each model's own
/// version number, so two sources' generations never collide. UI thread only.
[[nodiscard]] inline std::uint64_t nextChartDataGeneration() noexcept
{
    static std::uint64_t generation = 0;
    return ++generation;
}

/// Remembers the points a reduction kept for one series (or one set of aligned series), so a chart
/// that redraws unchanged data every frame -- every history chart does, since its x is "seconds
/// before now" -- replays them instead of reducing its whole history again (#1139). At the largest
/// history setting that is about 18,000 samples per series per frame, against at most
/// LINE_PLOT_MAX_POINTS_DENSE points to replay.
///
/// Sound because the reductions anchor their buckets in absolute time: the indices kept depend only
/// on the samples, which a Key names -- the data generation they were read under, how many there
/// are, and the point budget (which follows the plot's width, plotPointBudget(), so a resize that
/// changes it rebuilds) -- with `dataId` telling apart series that share a generation and a
/// length (two lines in one chart; see seriesFingerprint()). A generation of 0 is never cached: points() then rebuilds on
/// every call, which is the uncached behaviour.
/// A ReducedPointsCache::Key::dataId for a series, from its content rather than its address: the
/// first and last samples' bit patterns. Some series are copied into a buffer rebuilt every frame (a
/// local vector, a normalised copy), so an address would change each frame and the cache would
/// never hit. Two series under the same (plot, label) cache entry, generation and length -- e.g.
/// the network chart switched to another interface -- almost always differ in an end sample; if
/// they don't, only the choice of points is stale until the next generation, never the values.
template<typename TY> [[nodiscard]] std::uintptr_t seriesFingerprint(const TY* yData, int count) noexcept
{
    if (count <= 0)
    {
        return 0;
    }
    const auto bitsOf = [](TY value) -> std::uint64_t
    {
        if constexpr (std::is_floating_point_v<TY>)
        {
            return std::bit_cast<std::uint64_t>(static_cast<double>(value));
        }
        else
        {
            return static_cast<std::uint64_t>(value);
        }
    };
    const std::uint64_t first = bitsOf(yData[0]);
    const std::uint64_t last = bitsOf(yData[count - 1]);
    // Mix so (a, b) and (b, a) differ (boost::hash_combine's constant).
    const std::uint64_t mixed = first ^ (last + 0x9e3779b97f4a7c15ULL + (first << 6U) + (first >> 2U));
    return static_cast<std::uintptr_t>(mixed);
}

class ReducedPointsCache
{
  public:
    struct Key
    {
        std::uint64_t generation = 0;
        std::uintptr_t dataId = 0;
        std::size_t count = 0;
        int maxOut = 0;

        [[nodiscard]] bool operator==(const Key&) const = default;
    };

    /// The points for `key`: the remembered ones if they were built for exactly this key, otherwise
    /// rebuilt by `rebuild(std::vector<ReducedPoint>& out)`, which fills `out`, and remembered.
    // rebuild is called at most once, so it is used as an lvalue rather than forwarded.
    template<typename Rebuild>
    [[nodiscard]] std::span<const ReducedPoint> points(const Key& key,
                                                       Rebuild&& rebuild) // NOLINT(cppcoreguidelines-missing-std-forward)
    {
        if (!m_Valid || key.generation == 0 || key != m_Key)
        {
            rebuild(m_Points);
            m_Key = key;
            m_Valid = key.generation != 0;
            ++m_RebuildCount;
            m_PointsId = nextPointsId();
        }
        return m_Points;
    }

    /// Forget the remembered points, so the next points() call rebuilds whatever its key.
    void invalidate() noexcept
    {
        m_Valid = false;
    }

    /// How many times points() has rebuilt.
    [[nodiscard]] std::uint64_t rebuildCount() const noexcept
    {
        return m_RebuildCount;
    }

    /// Names the points the last rebuild made, uniquely in the process (never 0 once points() has
    /// run): unlike rebuildCount(), a cache reset or replaced -- or a frame-keyed entry pruned and made
    /// again -- never names other points with a number it named before (ReducedValuesStamp).
    [[nodiscard]] std::uint64_t pointsId() const noexcept
    {
        return m_PointsId;
    }

  private:
    /// A number no earlier call returned, for pointsId(). UI thread only, like the caches.
    [[nodiscard]] static std::uint64_t nextPointsId() noexcept
    {
        static std::uint64_t id = 0;
        return ++id;
    }

    std::vector<ReducedPoint> m_Points;
    Key m_Key;
    std::uint64_t m_RebuildCount = 0;
    std::uint64_t m_PointsId = 0;
    bool m_Valid = false;
};

/// Whether the values a chart gathered from a ReducedPointsCache's points are still those points'
/// values (#843). They are until the cache rebuilds: an unchanged key names the same samples (see
/// ReducedPointsCache). So a chart that draws straight from the points -- the stacked CPU charts' band
/// edges and lines -- gathers its y values once per choice of points and, in the frames between
/// samples, rebuilds only their x, which moves with now (gatherReducedTimes()). The points are told
/// apart by ReducedPointsCache::pointsId(), unique in the process, so a cache reset or replaced
/// between two frames can never pass for the one the values were gathered from.
class ReducedValuesStamp
{
  public:
    /// Whether the values must be gathered again for @p cache's current points: nothing has been
    /// gathered yet, or the points are not the ones they were gathered from. Call it after
    /// cache.points() for the frame.
    [[nodiscard]] bool stale(const ReducedPointsCache& cache) const noexcept
    {
        return !m_Valid || cache.pointsId() == 0 || m_PointsId != cache.pointsId();
    }

    /// Records that the values were gathered from @p cache's current points.
    void markGathered(const ReducedPointsCache& cache) noexcept
    {
        m_PointsId = cache.pointsId();
        m_Valid = true;
        ++m_GatherCount;
    }

    /// How many times the values have been gathered.
    [[nodiscard]] std::uint64_t gatherCount() const noexcept
    {
        return m_GatherCount;
    }

  private:
    std::uint64_t m_PointsId = 0;
    std::uint64_t m_GatherCount = 0;
    bool m_Valid = false;
};

} // namespace UI::Widgets

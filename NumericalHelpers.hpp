#ifndef WACOMMPLUSPLUS_NUMERICALHELPERS_HPP
#define WACOMMPLUSPLUS_NUMERICALHELPERS_HPP

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace NumericalHelpers {

inline bool validInterpolationCell(int j, int i, std::size_t eta, std::size_t xi) {
    return j >= 0 && i >= 0 && static_cast<std::size_t>(j + 1) < eta && static_cast<std::size_t>(i + 1) < xi;
}

inline std::size_t storageLevel(int logicalLevel, std::size_t levels) {
    return static_cast<std::size_t>(logicalLevel + static_cast<int>(levels) - 1);
}

inline int horizontalCell(double coordinate) {
    return static_cast<int>(std::floor(coordinate));
}

inline int upperVerticalLevel(double coordinate) {
    return static_cast<int>(std::ceil(coordinate));
}

inline double lowerVerticalWeight(double coordinate) {
    return std::ceil(coordinate)-coordinate;
}

inline double timeWeight(double time, double time0, double time1) {
    if (time1 == time0) return 0.0;
    return std::max(0.0, std::min(1.0, (time - time0) / (time1 - time0)));
}

inline double interpolateTime(double value0, double value1, double alpha) {
    return (1.0 - alpha) * value0 + alpha * value1;
}

inline double stepSize(double current, double end, double maximumStep) {
    return std::copysign(std::min(std::abs(end - current), maximumStep), end - current);
}

inline double restartElapsed(double intervalStart, double intervalEnd, double checkpoint) {
    if (intervalEnd>intervalStart) {
        if (intervalEnd<=checkpoint) return std::numeric_limits<double>::quiet_NaN();
        return std::min(intervalEnd-intervalStart,std::max(0.0,checkpoint-intervalStart));
    }
    if (intervalEnd>=checkpoint) return std::numeric_limits<double>::quiet_NaN();
    return std::min(intervalStart-intervalEnd,std::max(0.0,intervalStart-checkpoint));
}

inline bool activeInterval(double intervalStart, double intervalEnd, double checkpoint) {
    return !std::isfinite(checkpoint) || !std::isnan(restartElapsed(intervalStart,intervalEnd,checkpoint));
}

inline bool emitAtIntervalStart(double intervalStart, double checkpoint) {
    return !std::isfinite(checkpoint) || intervalStart>=checkpoint;
}

inline void reflectCell(double oldCoordinate, int oldCell, double &candidate, int candidateCell) {
    if (candidateCell < oldCell) candidate = oldCell + std::abs(oldCoordinate - candidate);
    else if (candidateCell > oldCell) candidate = candidateCell - std::fmod(candidate, 1.0);
}

inline double reflectDomain(double coordinate, double maximum) {
    if (maximum<=0) return 0;
    double reflected=std::fmod(coordinate,2.0*maximum);
    if (reflected<0) reflected+=2.0*maximum;
    if (reflected>=maximum) reflected=2.0*maximum-reflected;
    if (reflected>=maximum) reflected=std::nextafter(maximum,0.0);
    return reflected;
}

inline std::size_t partitionCount(std::size_t total, std::size_t workers, std::size_t worker) {
    return total/workers+(worker==0 ? total%workers : 0);
}

inline std::size_t partitionOffset(std::size_t total, std::size_t workers, std::size_t worker) {
    return worker==0 ? 0 : partitionCount(total,workers,0)+(worker-1)*(total/workers);
}

// GPUs used by one process: the node's local ranks share the visible devices round-robin.
// With no more ranks than devices, local rank r owns every device d with d mod ranks == r;
// otherwise it uses device r mod visible, which it shares with other ranks of its node.
inline std::vector<int> deviceAssignment(int visible, int localRank, int localRanks) {
    std::vector<int> devices;
    if (visible<=0 || localRank<0 || localRanks<1 || localRank>=localRanks) return devices;
    if (localRanks>=visible) {
        devices.push_back(localRank%visible);
        return devices;
    }
    for (int device=localRank;device<visible;device+=localRanks) devices.push_back(device);
    return devices;
}

// Interleaved decomposition: particle q goes to worker q mod W, at slot floor(q/W) of its block,
// so particles of every emission age are spread over all workers
inline std::size_t interleavedCount(std::size_t total, std::size_t workers, std::size_t worker) {
    return total/workers+(worker<total%workers ? 1 : 0);
}

inline std::size_t interleavedOffset(std::size_t total, std::size_t workers, std::size_t worker) {
    return worker*(total/workers)+std::min(worker,total%workers);
}

inline std::size_t interleavedSlot(std::size_t index, std::size_t total, std::size_t workers) {
    return interleavedOffset(total,workers,index%workers)+index/workers;
}

inline std::uint64_t mix(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31U);
}

// Identifier of the stateless random-key scheme, archived with outputs and restarts.
// Changing the coordinate combination below changes every seeded realization.
static constexpr const char* RANDOM_KEY_SCHEME = "ordered-splitmix64-v2";

// Ordered combination of one key coordinate into the running state. mix is a
// bijection, so each stage is injective in its coordinate for a fixed prefix.
// Unlike an XOR of independently mixed coordinates, swapping two coordinate
// values (for example particle and substep) or repeating a value does not
// reproduce or cancel a key.
inline std::uint64_t combine(std::uint64_t state, std::uint64_t coordinate) {
    return mix(state ^ coordinate);
}

inline double uniform(std::uint64_t seed, std::uint64_t particle, std::int64_t interval,
                      std::uint64_t substep, std::uint64_t component) {
    std::uint64_t key = mix(seed);
    key = combine(key, particle);
    key = combine(key, static_cast<std::uint64_t>(interval));
    key = combine(key, substep);
    key = combine(key, component);
    return (key >> 11U) * 0x1.0p-53;
}

inline double normal(std::uint64_t seed, std::uint64_t particle, std::int64_t interval,
                     std::uint64_t substep, std::uint64_t component) {
    double u1 = std::max(uniform(seed, particle, interval, substep, component * 2),
                         std::numeric_limits<double>::min());
    double u2 = uniform(seed, particle, interval, substep, component * 2 + 1);
    return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.28318530717958647692 * u2);
}

}

#endif

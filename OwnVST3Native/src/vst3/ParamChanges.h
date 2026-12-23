#pragma once

#include "pluginterfaces/vst/ivstparameterchanges.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

// Automation points beyond a queue's first one, shared by all queues of a block. Nearly every
// parameter changes with a single point, so there is no reason to reserve a curve for each.
class ParamPointPool
{
public:
    static constexpr int kBlockPoints = 32;
    static constexpr int kBlocks      = 64;

    struct Point { Steinberg::int32 offset; Steinberg::Vst::ParamValue value; };

    ParamPointPool() : _points(kBlockPoints * kBlocks) {}

    void   clear() noexcept { _used = 0; }
    int    take() noexcept { return _used < kBlocks ? _used++ : -1; }
    Point* block(int index) noexcept { return _points.data() + index * kBlockPoints; }

private:
    std::vector<Point> _points;
    int                _used = 0;
};

class FixedParamQueue final : public Steinberg::Vst::IParamValueQueue
{
public:
    static constexpr int kMaxPoints = 1 + ParamPointPool::kBlockPoints;

    void reset(Steinberg::Vst::ParamID id, int paramIndex, ParamPointPool* pool) noexcept
    {
        _id = id; _paramIndex = paramIndex; _pool = pool;
        _count = 0; _block = -1;
    }

    int paramIndex() const noexcept { return _paramIndex; }

    Steinberg::Vst::ParamID PLUGIN_API getParameterId() override { return _id; }
    Steinberg::int32 PLUGIN_API getPointCount() override { return _count; }
    Steinberg::tresult PLUGIN_API getPoint(Steinberg::int32 index, Steinberg::int32& sampleOffset,
                                           Steinberg::Vst::ParamValue& value) override;
    Steinberg::tresult PLUGIN_API addPoint(Steinberg::int32 sampleOffset, Steinberg::Vst::ParamValue value,
                                           Steinberg::int32& index) override;

    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override;
    Steinberg::uint32 PLUGIN_API addRef() override { return 1; }
    Steinberg::uint32 PLUGIN_API release() override { return 1; }

private:
    ParamPointPool::Point& at(int i) noexcept { return i == 0 ? _first : _pool->block(_block)[i - 1]; }

    ParamPointPool*         _pool = nullptr;
    ParamPointPool::Point   _first {};
    Steinberg::Vst::ParamID _id = Steinberg::Vst::kNoParamId;
    int                     _paramIndex = -1;
    Steinberg::int32        _count = 0;
    int                     _block = -1;
};

// Never allocates after resize(). Finds a queue by parameter index, not by searching
class FixedParameterChanges final : public Steinberg::Vst::IParameterChanges
{
public:
    using IdMap = std::unordered_map<Steinberg::Vst::ParamID, int>;

    // ids has to outlive this
    void resize(int parameters, const IdMap* ids);
    void clear() noexcept { _used = 0; _pool.clear(); }

    // paramIndex -1: an id the plugin never listed
    bool add(Steinberg::Vst::ParamID id, int paramIndex, Steinberg::int32 sampleOffset, Steinberg::Vst::ParamValue value) noexcept;

    FixedParamQueue& queue(int i) noexcept { return _queues[static_cast<size_t>(i)]; }

    Steinberg::int32 PLUGIN_API getParameterCount() override { return _used; }
    Steinberg::Vst::IParamValueQueue* PLUGIN_API getParameterData(Steinberg::int32 index) override;
    Steinberg::Vst::IParamValueQueue* PLUGIN_API addParameterData(const Steinberg::Vst::ParamID& id, Steinberg::int32& index) override;

    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override;
    Steinberg::uint32 PLUGIN_API addRef() override { return 1; }
    Steinberg::uint32 PLUGIN_API release() override { return 1; }

private:
    FixedParamQueue* find(Steinberg::Vst::ParamID id, int paramIndex, Steinberg::int32& slot) noexcept;

    std::vector<FixedParamQueue> _queues;
    std::vector<int32_t>         _slotOf;       // per parameter, stale entries are caught by the queue's own index
    ParamPointPool               _pool;
    const IdMap*                 _ids  = nullptr;
    Steinberg::int32             _used = 0;
};

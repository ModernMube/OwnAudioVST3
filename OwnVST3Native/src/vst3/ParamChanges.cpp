#include "ParamChanges.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

tresult PLUGIN_API FixedParamQueue::getPoint(int32 index, int32& sampleOffset, ParamValue& value)
{
    if (index < 0 || index >= _count) return kResultFalse;
    sampleOffset = at(index).offset;
    value        = at(index).value;
    return kResultTrue;
}

tresult PLUGIN_API FixedParamQueue::addPoint(int32 sampleOffset, ParamValue value, int32& index)
{
    if (_count > 0 && at(_count - 1).offset >= sampleOffset)
    {
        at(_count - 1).value = value;
        index = _count - 1;
        return kResultTrue;
    }

    if (_count == 1 && _block < 0) _block = _pool->take();
    if (_count == kMaxPoints || (_count > 0 && _block < 0))
    {
        at(_count - 1) = { sampleOffset, value };   // out of room, the end of the curve matters most
        index = _count - 1;
        return kResultTrue;
    }

    index = _count++;
    at(index) = { sampleOffset, value };
    return kResultTrue;
}

tresult PLUGIN_API FixedParamQueue::queryInterface(const TUID iid, void** obj)
{
    if (FUnknownPrivate::iidEqual(iid, IParamValueQueue::iid) || FUnknownPrivate::iidEqual(iid, FUnknown::iid))
    {
        *obj = static_cast<IParamValueQueue*>(this);
        return kResultOk;
    }
    *obj = nullptr;
    return kNoInterface;
}

void FixedParameterChanges::resize(int parameters, const IdMap* ids)
{
    const auto n = static_cast<size_t>(parameters < 0 ? 0 : parameters);
    _queues.assign(n + 16, FixedParamQueue());
    _slotOf.assign(n, -1);
    _ids = ids;
    clear();
}

FixedParamQueue* FixedParameterChanges::find(ParamID id, int paramIndex, int32& slot) noexcept
{
    const bool known = paramIndex >= 0 && paramIndex < static_cast<int>(_slotOf.size());

    if (known)
    {
        const int32 s = _slotOf[static_cast<size_t>(paramIndex)];
        if (s >= 0 && s < _used && queue(s).paramIndex() == paramIndex) { slot = s; return &queue(s); }
    }
    else
    {
        for (int32 s = 0; s < _used; ++s)
            if (queue(s).paramIndex() < 0 && queue(s).getParameterId() == id) { slot = s; return &queue(s); }
    }

    if (_used >= static_cast<int32>(_queues.size())) return nullptr;

    slot = _used++;
    if (known) _slotOf[static_cast<size_t>(paramIndex)] = slot;
    queue(slot).reset(id, known ? paramIndex : -1, &_pool);
    return &queue(slot);
}

bool FixedParameterChanges::add(ParamID id, int paramIndex, int32 sampleOffset, ParamValue value) noexcept
{
    int32 slot = 0, point = 0;
    auto* q = find(id, paramIndex, slot);
    return q && q->addPoint(sampleOffset, value, point) == kResultTrue;
}

IParamValueQueue* PLUGIN_API FixedParameterChanges::getParameterData(int32 index)
{
    return index >= 0 && index < _used ? &queue(index) : nullptr;
}

IParamValueQueue* PLUGIN_API FixedParameterChanges::addParameterData(const ParamID& id, int32& index)
{
    int known = -1;
    if (_ids)
    {
        const auto it = _ids->find(id);
        if (it != _ids->end()) known = it->second;
    }
    return find(id, known, index);
}

tresult PLUGIN_API FixedParameterChanges::queryInterface(const TUID iid, void** obj)
{
    if (FUnknownPrivate::iidEqual(iid, IParameterChanges::iid) || FUnknownPrivate::iidEqual(iid, FUnknown::iid))
    {
        *obj = static_cast<IParameterChanges*>(this);
        return kResultOk;
    }
    *obj = nullptr;
    return kNoInterface;
}

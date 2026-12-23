#pragma once

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"

#include <atomic>
#include <cstdint>
#include <vector>

#if defined(__linux__)
class Vst3RunLoop;
#endif

Steinberg::FUnknown* ownvst3_hostApplication();

class Vst3HostCallbacks
{
public:
    virtual ~Vst3HostCallbacks() = default;
    virtual void beginEdit(Steinberg::Vst::ParamID id) = 0;
    virtual void performEdit(Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue value) = 0;
    virtual void endEdit(Steinberg::Vst::ParamID id) = 0;
    virtual void restartComponent(Steinberg::int32 flags) = 0;
    virtual void stateDirty() = 0;
    virtual bool resizeView(Steinberg::IPlugView* view, Steinberg::ViewRect* rect) = 0;
};

// IComponentHandler2 too, T-RackS 6 uses it unchecked
class ComponentHandler final : public Steinberg::Vst::IComponentHandler, public Steinberg::Vst::IComponentHandler2
{
public:
    explicit ComponentHandler(Vst3HostCallbacks* owner) : _owner(owner) {}

    void detach() noexcept { _owner.store(nullptr, std::memory_order_release); }

    Steinberg::tresult PLUGIN_API beginEdit(Steinberg::Vst::ParamID id) override;
    Steinberg::tresult PLUGIN_API performEdit(Steinberg::Vst::ParamID id, Steinberg::Vst::ParamValue value) override;
    Steinberg::tresult PLUGIN_API endEdit(Steinberg::Vst::ParamID id) override;
    Steinberg::tresult PLUGIN_API restartComponent(Steinberg::int32 flags) override;

    Steinberg::tresult PLUGIN_API setDirty(Steinberg::TBool state) override;
    Steinberg::tresult PLUGIN_API requestOpenEditor(Steinberg::FIDString) override { return Steinberg::kResultFalse; }
    Steinberg::tresult PLUGIN_API startGroupEdit() override { return Steinberg::kResultOk; }
    Steinberg::tresult PLUGIN_API finishGroupEdit() override { return Steinberg::kResultOk; }

    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override;
    Steinberg::uint32 PLUGIN_API addRef() override { return ++_refs; }
    Steinberg::uint32 PLUGIN_API release() override;

private:
    std::atomic<Vst3HostCallbacks*> _owner;
    std::atomic<Steinberg::uint32>  _refs { 1 };
};

class PlugFrame final : public Steinberg::IPlugFrame
{
public:
    explicit PlugFrame(Vst3HostCallbacks* owner);
    ~PlugFrame();

    void detach() noexcept;

    Steinberg::tresult PLUGIN_API resizeView(Steinberg::IPlugView* view, Steinberg::ViewRect* newSize) override;

    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override;
    Steinberg::uint32 PLUGIN_API addRef() override { return ++_refs; }
    Steinberg::uint32 PLUGIN_API release() override;

private:
    std::atomic<Vst3HostCallbacks*> _owner;
    std::atomic<Steinberg::uint32>  _refs { 1 };
#if defined(__linux__)
    Vst3RunLoop* _runLoop = nullptr;
#endif
};

class VectorStream final : public Steinberg::IBStream, public Steinberg::ISizeableStream
{
public:
    VectorStream() = default;
    VectorStream(const uint8_t* data, size_t size) : _data(data, data + size) {}

    std::vector<uint8_t>&       data() noexcept       { return _data; }
    const std::vector<uint8_t>& data() const noexcept { return _data; }
    void rewind() noexcept { _pos = 0; }

    Steinberg::tresult PLUGIN_API read(void* buffer, Steinberg::int32 numBytes, Steinberg::int32* numBytesRead) override;
    Steinberg::tresult PLUGIN_API write(void* buffer, Steinberg::int32 numBytes, Steinberg::int32* numBytesWritten) override;
    Steinberg::tresult PLUGIN_API seek(Steinberg::int64 pos, Steinberg::int32 mode, Steinberg::int64* result) override;
    Steinberg::tresult PLUGIN_API tell(Steinberg::int64* pos) override;
    Steinberg::tresult PLUGIN_API getStreamSize(Steinberg::int64& size) override;
    Steinberg::tresult PLUGIN_API setStreamSize(Steinberg::int64 size) override;

    Steinberg::tresult PLUGIN_API queryInterface(const Steinberg::TUID iid, void** obj) override;
    Steinberg::uint32 PLUGIN_API addRef() override { return 1; }
    Steinberg::uint32 PLUGIN_API release() override { return 1; }

private:
    std::vector<uint8_t> _data;
    int64_t _pos = 0;
};

// The DeckLink SDK adapter: decklink::DeviceProvider on top of the Desktop
// Video SDK (IDeckLinkDiscovery -> IDeckLinkOutput / IDeckLinkInput).
//
// Built only with DECKLINK_SDK_DIR set; the SDK's headers and
// DeckLinkAPIDispatch.cpp come from there and never enter this repo. The
// dispatch code loads DeckLinkAPI.framework at run time, so without Desktop
// Video installed the module still loads and reports no devices.
//
// Each IDeckLink is one sub-device (one SDI connector in the Duo 2's default
// profile). Output frames wrap the engine's buffer (zero copy): the module
// contract keeps a scheduled buffer alive until its completion comes back.
//
// SPDX-License-Identifier: MPL-2.0
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "DeckLinkAPI.h"
#include "device.h"
#include "engine/module.h"

namespace decklink {
namespace {

bool same_iid(REFIID a, REFIID b) { return std::memcmp(&a, &b, sizeof a) == 0; }
bool is_unknown(REFIID iid) { return same_iid(iid, CFUUIDGetUUIDBytes(IUnknownUUID)); }

std::string to_string(CFStringRef s) {
    if (!s) return {};
    char buf[256] = {};
    CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
    CFRelease(s);
    return buf;
}

BMDPixelFormat to_bmd(PixelFormat f) {
    switch (f) {
    case PixelFormat::UYVY8: return bmdFormat8BitYUV;
    case PixelFormat::BGRA8: return bmdFormat8BitBGRA;
    case PixelFormat::V210: return bmdFormat10BitYUV;
    }
    return bmdFormat10BitYUV;
}

PixelFormat from_bmd(BMDPixelFormat f) {
    switch (f) {
    case bmdFormat8BitYUV: return PixelFormat::UYVY8;
    case bmdFormat8BitBGRA: return PixelFormat::BGRA8;
    default: return PixelFormat::V210;
    }
}

Result to_result(HRESULT hr) {
    switch (hr) {
    case S_OK: return Result::Ok;
    case E_INVALIDARG: return Result::InvalidArgument;
    case E_ACCESSDENIED: return Result::Busy;  // another app holds the connector
    default: return Result::Unsupported;
    }
}

// Minimal IUnknown with an atomic count, for the objects we hand the SDK.
template <class Base>
class RefCounted : public Base {
public:
    ULONG AddRef() override { return ++refs_; }
    ULONG Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }

protected:
    virtual ~RefCounted() = default;

private:
    std::atomic<ULONG> refs_{1};
};

// The engine's buffer, lent to the card for one scheduled frame.
class BorrowedBuffer final : public RefCounted<IDeckLinkVideoBuffer> {
public:
    BorrowedBuffer(const void* data, uint64_t size) : data_(const_cast<void*>(data)), size_(size) {}
    HRESULT QueryInterface(REFIID iid, LPVOID* out) override {
        if (is_unknown(iid) || same_iid(iid, IID_IDeckLinkVideoBuffer)) {
            AddRef();
            *out = static_cast<IDeckLinkVideoBuffer*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT GetBytes(void** buffer) override {
        *buffer = data_;
        return S_OK;
    }
    HRESULT GetSize(uint64_t* size) override {
        *size = size_;
        return S_OK;
    }
    HRESULT StartAccess(BMDBufferAccessFlags) override { return S_OK; }
    HRESULT EndAccess(BMDBufferAccessFlags) override { return S_OK; }

private:
    void* data_;
    uint64_t size_;
};

class SdkSub;

// Routes the SDK's output and input callbacks to one sub-device.
class Callbacks final : public RefCounted<IDeckLinkVideoOutputCallback>, public IDeckLinkInputCallback {
public:
    explicit Callbacks(SdkSub* sub) : sub_(sub) {}
    void detach() {
        std::lock_guard lock(mu_);
        sub_ = nullptr;
    }
    // Returns once no callback is running, so a cleared engine callback is never called again.
    void wait_idle() { std::lock_guard lock(mu_); }

    HRESULT QueryInterface(REFIID iid, LPVOID* out) override {
        if (is_unknown(iid) || same_iid(iid, IID_IDeckLinkVideoOutputCallback)) {
            *out = static_cast<IDeckLinkVideoOutputCallback*>(this);
        } else if (same_iid(iid, IID_IDeckLinkInputCallback)) {
            *out = static_cast<IDeckLinkInputCallback*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG AddRef() override { return RefCounted<IDeckLinkVideoOutputCallback>::AddRef(); }
    ULONG Release() override { return RefCounted<IDeckLinkVideoOutputCallback>::Release(); }

    HRESULT ScheduledFrameCompleted(IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult result) override;
    HRESULT ScheduledPlaybackHasStopped() override { return S_OK; }
    HRESULT VideoInputFormatChanged(BMDVideoInputFormatChangedEvents, IDeckLinkDisplayMode*,
                                    BMDDetectedVideoInputFormatFlags) override {
        return S_OK;  // inputs open at a fixed mode for now (README, "Still to do")
    }
    HRESULT VideoInputFrameArrived(IDeckLinkVideoInputFrame* frame, IDeckLinkAudioInputPacket*) override;

private:
    std::mutex mu_;  // held while calling into the sub, so detach() waits out a callback in flight
    SdkSub* sub_;
};

class SdkSub final : public SubDevice {
public:
    explicit SdkSub(IDeckLink* deck) : deck_(deck) {
        deck_->AddRef();
        deck_->QueryInterface(IID_IDeckLinkOutput, reinterpret_cast<void**>(&output_));
        deck_->QueryInterface(IID_IDeckLinkInput, reinterpret_cast<void**>(&input_));
        deck_->QueryInterface(IID_IDeckLinkKeyer, reinterpret_cast<void**>(&keyer_));
        deck_->QueryInterface(IID_IDeckLinkProfileAttributes, reinterpret_cast<void**>(&attributes_));
        callbacks_ = new Callbacks(this);
        read_info();
    }

    ~SdkSub() override {
        if (output_) output_->SetScheduledFrameCompletionCallback(nullptr);
        if (input_) input_->SetCallback(nullptr);
        callbacks_->detach();
        callbacks_->Release();
        for (IUnknown* i : std::initializer_list<IUnknown*>{output_, input_, keyer_, attributes_})
            if (i) i->Release();
        deck_->Release();
    }

    IDeckLink* deck() const { return deck_; }

    const SubDeviceInfo& info() const override { return info_; }

    bool supports(const DisplayMode& m, PixelFormat f) const override {
        if (!output_) return false;
        const BMDDisplayMode mode = find_mode(m);
        bool ok = false;
        return mode != bmdModeUnknown &&
               output_->DoesSupportVideoMode(bmdVideoConnectionUnspecified, mode, to_bmd(f), bmdNoVideoOutputConversion,
                                             bmdSupportedVideoModeDefault, nullptr, &ok) == S_OK &&
               ok;
    }

    Result enable_video_output(const DisplayMode& m, KeyMode key) override {
        if (removed_) return Result::DeviceLost;
        if (!output_) return Result::Unsupported;
        const BMDDisplayMode mode = find_mode(m);
        if (mode == bmdModeUnknown) return Result::Unsupported;
        if (key != KeyMode::None && !keyer_) return Result::Unsupported;
        if (HRESULT hr = output_->EnableVideoOutput(mode, bmdVideoOutputFlagDefault); hr != S_OK) return to_result(hr);
        if (key != KeyMode::None) {
            if (keyer_->Enable(key == KeyMode::External) != S_OK) {
                output_->DisableVideoOutput();
                return Result::Unsupported;
            }
            keyer_->SetLevel(255);
            keying_ = true;
        }
        output_->SetScheduledFrameCompletionCallback(callbacks_);
        return Result::Ok;
    }

    Result enable_audio_output(uint32_t sample_rate, uint32_t channels) override {
        if (removed_) return Result::DeviceLost;
        if (sample_rate != bmdAudioSampleRate48kHz) return Result::Unsupported;
        const HRESULT hr = output_->EnableAudioOutput(bmdAudioSampleRate48kHz, bmdAudioSampleType32bitInteger, channels,
                                                      bmdAudioOutputStreamTimestamped);
        if (hr == S_OK) audio_enabled_ = true;
        return to_result(hr);
    }

    void set_output_callback(OutputCallback* cb) override {
        {
            std::lock_guard lock(mu_);
            out_cb_ = cb;
        }
        if (!cb) callbacks_->wait_idle();
    }

    Result schedule_video_frame(const OutputFrame& f, int64_t display_time, int64_t duration,
                                int64_t timescale) override {
        if (removed_) return Result::DeviceLost;
        auto* buffer = new BorrowedBuffer(f.data, static_cast<uint64_t>(f.row_bytes) * f.height);
        IDeckLinkMutableVideoFrame* frame = nullptr;
        HRESULT hr = output_->CreateVideoFrameWithBuffer(static_cast<int32_t>(f.width), static_cast<int32_t>(f.height),
                                                         static_cast<int32_t>(f.row_bytes), to_bmd(f.format),
                                                         bmdFrameFlagDefault, buffer, &frame);
        buffer->Release();  // the frame holds it now
        if (hr != S_OK) return to_result(hr);
        {
            std::lock_guard lock(mu_);
            in_flight_[frame] = f.cookie;
        }
        hr = output_->ScheduleVideoFrame(frame, display_time, duration, timescale);
        if (hr != S_OK) {
            std::lock_guard lock(mu_);
            in_flight_.erase(frame);
            frame->Release();
            return to_result(hr);
        }
        return Result::Ok;  // released in frame_completed
    }

    Result schedule_audio_samples(const int32_t* samples, uint32_t frame_count, int64_t stream_time,
                                  int64_t timescale) override {
        if (removed_) return Result::DeviceLost;
        if (!audio_enabled_) return Result::InvalidArgument;
        uint32_t written = 0;
        return to_result(output_->ScheduleAudioSamples(const_cast<int32_t*>(samples), frame_count, stream_time,
                                                       timescale, &written));
    }

    Result start_scheduled_playback(int64_t start_time, int64_t timescale) override {
        if (removed_) return Result::DeviceLost;
        return to_result(output_->StartScheduledPlayback(start_time, timescale, 1.0));
    }

    Result stop_scheduled_playback() override {
        if (removed_) return Result::DeviceLost;
        // Stops now; the card completes everything still queued as Flushed.
        return to_result(output_->StopScheduledPlayback(0, nullptr, 0));
    }

    Result disable_output() override {
        if (!output_) return Result::Unsupported;
        if (keying_) keyer_->Disable();
        keying_ = false;
        if (audio_enabled_) output_->DisableAudioOutput();
        audio_enabled_ = false;
        output_->SetScheduledFrameCompletionCallback(nullptr);
        output_->DisableVideoOutput();
        // Frames the card never completed won't be now; drop our references.
        std::lock_guard lock(mu_);
        for (auto& [frame, cookie] : in_flight_) frame->Release();
        in_flight_.clear();
        return removed_ ? Result::DeviceLost : Result::Ok;
    }

    uint32_t buffered_video_frames() const override {
        uint32_t n = 0;
        if (output_ && !removed_) output_->GetBufferedVideoFrameCount(&n);
        return n;
    }

    int64_t scheduled_stream_time(int64_t timescale) const override {
        BMDTimeValue t = 0;
        double speed = 0;
        if (!output_ || removed_ || output_->GetScheduledStreamTime(timescale, &t, &speed) != S_OK) return 0;
        return t;
    }

    ReferenceStatus reference_status() const override {
        if (!info_.reference_input) return ReferenceStatus::NotSupported;
        BMDReferenceStatus s = bmdReferenceUnlocked;
        if (!output_ || output_->GetReferenceStatus(&s) != S_OK) return ReferenceStatus::NoReference;
        if (s & bmdReferenceNotSupportedByHardware) return ReferenceStatus::NotSupported;
        if (s & bmdReferenceLocked) return ReferenceStatus::Locked;
        // Unlocked: either no signal on the reference input yet, or still locking to it.
        return reference_present() ? ReferenceStatus::Locking : ReferenceStatus::NoReference;
    }

    Result enable_video_input(const DisplayMode& m, PixelFormat f) override {
        if (removed_) return Result::DeviceLost;
        if (!input_) return Result::Unsupported;
        const BMDDisplayMode mode = find_mode(m);
        if (mode == bmdModeUnknown) return Result::Unsupported;
        if (HRESULT hr = input_->EnableVideoInput(mode, to_bmd(f), bmdVideoInputFlagDefault); hr != S_OK)
            return to_result(hr);
        in_timescale_ = m.rate_num;
        input_->SetCallback(callbacks_);
        return Result::Ok;
    }

    void set_input_callback(InputCallback* cb) override {
        {
            std::lock_guard lock(mu_);
            in_cb_ = cb;
        }
        if (!cb) callbacks_->wait_idle();
    }

    Result start_streams() override { return removed_ ? Result::DeviceLost : to_result(input_->StartStreams()); }
    Result stop_streams() override { return removed_ ? Result::DeviceLost : to_result(input_->StopStreams()); }

    Result disable_input() override {
        if (!input_) return Result::Unsupported;
        input_->SetCallback(nullptr);
        input_->DisableVideoInput();
        return removed_ ? Result::DeviceLost : Result::Ok;
    }

    // From the SDK's callback thread.
    void frame_completed(IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult r) {
        OutputCallback* cb = nullptr;
        uint64_t cookie = 0;
        {
            std::lock_guard lock(mu_);
            auto it = in_flight_.find(frame);
            if (it == in_flight_.end()) return;
            cookie = it->second;
            in_flight_.erase(it);
            cb = out_cb_;
        }
        frame->Release();
        FrameResult result = FrameResult::Completed;
        switch (r) {
        case bmdOutputFrameDisplayedLate: result = FrameResult::DisplayedLate; break;
        case bmdOutputFrameDropped: result = FrameResult::Dropped; break;
        case bmdOutputFrameFlushed: result = FrameResult::Flushed; break;
        default: break;
        }
        if (cb) cb->frame_completed(cookie, result);
    }

    void frame_arrived(IDeckLinkVideoInputFrame* frame) {
        InputCallback* cb;
        {
            std::lock_guard lock(mu_);
            cb = in_cb_;
        }
        if (!cb) return;
        if (frame->GetFlags() & bmdFrameHasNoInputSource) {
            if (!signal_lost_) cb->signal_lost();
            signal_lost_ = true;
            return;
        }
        signal_lost_ = false;
        IDeckLinkVideoBuffer* buffer = nullptr;
        if (frame->QueryInterface(IID_IDeckLinkVideoBuffer, reinterpret_cast<void**>(&buffer)) != S_OK) return;
        void* bytes = nullptr;
        if (buffer->StartAccess(bmdBufferAccessRead) == S_OK) {
            if (buffer->GetBytes(&bytes) == S_OK) {
                InputFrame f;
                f.data = bytes;
                f.row_bytes = static_cast<uint32_t>(frame->GetRowBytes());
                f.format = from_bmd(frame->GetPixelFormat());
                f.width = static_cast<uint32_t>(frame->GetWidth());
                f.height = static_cast<uint32_t>(frame->GetHeight());
                f.timescale = in_timescale_;
                BMDTimeValue duration = 0;
                frame->GetStreamTime(&f.stream_time, &duration, in_timescale_);
                cb->frame_arrived(f);
            }
            buffer->EndAccess(bmdBufferAccessRead);
        }
        buffer->Release();
    }

    // The card went away (Thunderbolt unplugged, driver unloaded).
    void mark_removed() {
        OutputCallback* out;
        InputCallback* in;
        {
            std::lock_guard lock(mu_);
            removed_ = true;
            out = out_cb_;
            in = in_cb_;
        }
        if (out) out->device_removed();
        if (in) in->device_removed();
    }
    bool removed() const { return removed_; }

private:
    void read_info() {
        CFStringRef name = nullptr, model = nullptr;
        deck_->GetDisplayName(&name);
        deck_->GetModelName(&model);
        info_.display_name = to_string(name);
        info_.model = to_string(model);
        int64_t io = 0, id = 0;
        bool flag = false;
        if (attributes_) {
            if (attributes_->GetInt(BMDDeckLinkVideoIOSupport, &io) == S_OK) {
                info_.can_output = io & bmdDeviceSupportsPlayback;
                info_.can_input = io & bmdDeviceSupportsCapture;
            }
            if (attributes_->GetFlag(BMDDeckLinkSupportsExternalKeying, &flag) == S_OK) info_.external_key = flag;
            if (attributes_->GetFlag(BMDDeckLinkSupportsInternalKeying, &flag) == S_OK) info_.internal_key = flag;
            if (attributes_->GetFlag(BMDDeckLinkHasReferenceInput, &flag) == S_OK) info_.reference_input = flag;
            // Persistent ID survives reboots and slot changes; not every card has one.
            char buf[32];
            if (attributes_->GetInt(BMDDeckLinkPersistentID, &id) == S_OK) {
                std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(id));
                info_.persistent_id = buf;
            } else if (attributes_->GetInt(BMDDeckLinkTopologicalID, &id) == S_OK) {
                std::snprintf(buf, sizeof buf, "topo-%llx", static_cast<unsigned long long>(id));
                info_.persistent_id = buf;
            } else {
                CFStringRef handle = nullptr;
                attributes_->GetString(BMDDeckLinkDeviceHandle, &handle);
                info_.persistent_id = to_string(handle);
            }
        }
        info_.can_output = info_.can_output && output_;
        info_.can_input = info_.can_input && input_;
    }

    bool reference_present() const {
        IDeckLinkStatus* status = nullptr;
        if (deck_->QueryInterface(IID_IDeckLinkStatus, reinterpret_cast<void**>(&status)) != S_OK) return false;
        int64_t mode = bmdModeUnknown;
        const bool present = status->GetInt(bmdDeckLinkStatusReferenceSignalMode, &mode) == S_OK && mode != bmdModeUnknown;
        status->Release();
        return present;
    }

    // The card's BMDDisplayMode for a size, rate and scan; bmdModeUnknown if none.
    BMDDisplayMode find_mode(const DisplayMode& m) const {
        IDeckLinkDisplayModeIterator* it = nullptr;
        if (output_) output_->GetDisplayModeIterator(&it);
        else if (input_) input_->GetDisplayModeIterator(&it);
        if (!it) return bmdModeUnknown;
        BMDDisplayMode found = bmdModeUnknown;
        IDeckLinkDisplayMode* dm = nullptr;
        while (found == bmdModeUnknown && it->Next(&dm) == S_OK) {
            BMDTimeValue duration = 0;
            BMDTimeScale scale = 0;
            dm->GetFrameRate(&duration, &scale);
            const BMDFieldDominance field = dm->GetFieldDominance();
            const bool interlaced = field == bmdLowerFieldFirst || field == bmdUpperFieldFirst;
            // Same rate: scale/duration == num/den, compared exactly.
            if (static_cast<uint32_t>(dm->GetWidth()) == m.width && static_cast<uint32_t>(dm->GetHeight()) == m.height &&
                interlaced == m.interlaced && field != bmdProgressiveSegmentedFrame &&
                static_cast<int64_t>(scale) * m.rate_den == static_cast<int64_t>(duration) * m.rate_num)
                found = dm->GetDisplayMode();
            dm->Release();
        }
        it->Release();
        return found;
    }

    IDeckLink* deck_;
    IDeckLinkOutput* output_ = nullptr;
    IDeckLinkInput* input_ = nullptr;
    IDeckLinkKeyer* keyer_ = nullptr;
    IDeckLinkProfileAttributes* attributes_ = nullptr;
    Callbacks* callbacks_;
    SubDeviceInfo info_;

    std::mutex mu_;
    OutputCallback* out_cb_ = nullptr;
    InputCallback* in_cb_ = nullptr;
    std::map<IDeckLinkVideoFrame*, uint64_t> in_flight_;  // scheduled frames -> engine frame numbers
    std::atomic<bool> removed_{false};
    bool keying_ = false;
    bool audio_enabled_ = false;
    bool signal_lost_ = false;
    int64_t in_timescale_ = 60000;
};

HRESULT Callbacks::ScheduledFrameCompleted(IDeckLinkVideoFrame* frame, BMDOutputFrameCompletionResult result) {
    std::lock_guard lock(mu_);
    if (sub_) sub_->frame_completed(frame, result);
    return S_OK;
}

HRESULT Callbacks::VideoInputFrameArrived(IDeckLinkVideoInputFrame* frame, IDeckLinkAudioInputPacket*) {
    std::lock_guard lock(mu_);
    if (sub_ && frame) sub_->frame_arrived(frame);
    return S_OK;
}

// Discovery: cards arrive at install time and on hot-plug. A removed card's
// SdkSub stays alive (the engine may still hold its pointer) but leaves the list.
class SdkProvider final : public DeviceProvider, public IDeckLinkDeviceNotificationCallback {
public:
    explicit SdkProvider(const em_host_api* host) : host_(host) {
        discovery_ = CreateDeckLinkDiscoveryInstance();
        if (!discovery_) {
            log(EM_LOG_WARNING, "Desktop Video is not installed; no DeckLink devices");
            return;
        }
        // Arrivals for cards already present are delivered before this returns.
        if (discovery_->InstallDeviceNotifications(this) != S_OK) log(EM_LOG_ERROR, "DeckLink discovery failed");
    }

    ~SdkProvider() override {
        if (discovery_) {
            discovery_->UninstallDeviceNotifications();
            discovery_->Release();
        }
    }

    std::vector<SubDevice*> devices() override {
        std::lock_guard lock(mu_);
        std::vector<SubDevice*> out;
        for (auto& s : subs_)
            if (!s->removed()) out.push_back(s.get());
        return out;
    }

    HRESULT QueryInterface(REFIID iid, LPVOID* out) override {
        if (is_unknown(iid) || same_iid(iid, IID_IDeckLinkDeviceNotificationCallback)) {
            AddRef();
            *out = static_cast<IDeckLinkDeviceNotificationCallback*>(this);
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    // The module owns the provider; COM references don't.
    ULONG AddRef() override { return 2; }
    ULONG Release() override { return 1; }

    HRESULT DeckLinkDeviceArrived(IDeckLink* deck) override {
        auto sub = std::make_unique<SdkSub>(deck);
        log(EM_LOG_INFO, "found " + sub->info().display_name + " (" + sub->info().model + ")");
        std::lock_guard lock(mu_);
        subs_.push_back(std::move(sub));
        return S_OK;
    }

    HRESULT DeckLinkDeviceRemoved(IDeckLink* deck) override {
        SdkSub* gone = nullptr;
        {
            std::lock_guard lock(mu_);
            for (auto& s : subs_)
                if (s->deck() == deck && !s->removed()) gone = s.get();
        }
        if (gone) {
            log(EM_LOG_WARNING, "removed " + gone->info().display_name);
            gone->mark_removed();
        }
        return S_OK;
    }

private:
    void log(em_log_level level, const std::string& message) const {
        if (host_ && host_->log) host_->log(host_->host_ctx, level, "core.decklink", message.c_str());
    }

    const em_host_api* host_;
    IDeckLinkDiscovery* discovery_ = nullptr;
    std::mutex mu_;
    std::vector<std::unique_ptr<SdkSub>> subs_;
};

}  // namespace

std::unique_ptr<DeviceProvider> make_sdk_provider(const em_host_api* host) {
    return std::make_unique<SdkProvider>(host);
}

}  // namespace decklink
